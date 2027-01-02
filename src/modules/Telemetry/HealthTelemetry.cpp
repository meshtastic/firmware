#include "UptimeClock.h"
#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && !MESHTASTIC_EXCLUDE_HEALTH_TELEMETRY && !defined(ARCH_PORTDUINO)

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "Default.h"
#include "HealthTelemetry.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "Power.h"
#include "PowerFSM.h"
#include "Router.h"
#include "TransmitHistory.h"
#include "UnitConversions.h"
#include "gps/RTC.h"
#include "main.h"
#include "sleep.h"
#include "target_specific.h"
#include <OLEDDisplay.h>
#include <OLEDDisplayUi.h>

// Sensors
#include "Sensor/MAX30102Sensor.h"
#include "Sensor/MLX90614Sensor.h"

MAX30102Sensor max30102Sensor;
MLX90614Sensor mlx90614Sensor;

#define FAILED_STATE_SENSOR_READ_MULTIPLIER 10
#define DISPLAY_RECEIVEID_MEASUREMENTS_ON_SCREEN true

#if (HAS_SCREEN)
#include "graphics/ScreenFonts.h"
#endif
#include <Throttle.h>

#include "FSCommon.h"

// SENSOR role keeps its readings in a file, so a batch survives reboot and deep sleep. Not on STM32 (tiny flash)
// nor without batching.
#if !defined(HEALTH_TELEMETRY_HISTORY_PATH) && defined(FSCom) && !defined(ARCH_STM32)
#define HEALTH_TELEMETRY_HISTORY_PATH "/prefs/health_history.bin"
#endif
#if MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
#undef HEALTH_TELEMETRY_HISTORY_PATH
#endif
#ifdef HEALTH_TELEMETRY_HISTORY_PATH
#include "FileTelemetryStore.h"
#endif

TelemetryStore<meshtastic_HealthMetrics> *HealthTelemetryModule::makePersistentStore()
{
#ifdef HEALTH_TELEMETRY_HISTORY_PATH
    auto *persistent = makeFileTelemetryStore<meshtastic_HealthMetrics>(
        HEALTH_TELEMETRY_HISTORY_PATH, HEALTH_TELEMETRY_HISTORY_SIZE, HEALTH_TELEMETRY_HISTORY_FS);
    if (persistent && persistent->isUsable())
        return persistent;
    // No card, full filesystem, whatever: measuring into RAM beats not measuring
    delete persistent;
    LOG_WARN("%s history: %s unusable, keeping readings in RAM", TAG, HEALTH_TELEMETRY_HISTORY_PATH);
#endif
    return nullptr;
}

// Health reads fixed MAX30102/MLX90614 instances, none of which sleeps between reads
static std::forward_list<TelemetrySensor *> noSleepingSensors;

std::forward_list<TelemetrySensor *> &HealthTelemetryModule::sensorList()
{
    return noSleepingSensors;
}

void HealthTelemetryModule::onNewLatest(const meshtastic_Telemetry &m, bool)
{
    meshtastic_MeshPacket *p = allocLatestPacket(m);
    if (!p)
        return;
    if (lastMeasurementPacket != nullptr)
        packetPool.release(lastMeasurementPacket);
    lastMeasurementPacket = p;
}

void HealthTelemetryModule::logTelemetry(const meshtastic_Telemetry &m)
{
    LOG_INFO("Send: temperature=%f, heart_bpm=%d, spO2=%d", m.variant.health_metrics.temperature,
             m.variant.health_metrics.heart_bpm, m.variant.health_metrics.spO2);
}

int32_t HealthTelemetryModule::runOnce()
{
    if (sleepOnNextExecution == true) {
        if (shouldDeferDeepSleep())
            return PREFLIGHT_SLEEP_RETRY_MS;
        sleepOnNextExecution = false;
        enterSharedDeepSleep(); // returns only when a read or publish is too close to be worth sleeping
    }

    if (!moduleConfig.telemetry.health_measurement_enabled || !history)
        return disableTelemetry();

    if (firstTime) {
        // This is the first time the OSThread library has called this function, so do some setup
        firstTime = false;
        uint32_t result = UINT32_MAX;
        LOG_INFO("Health Telemetry: init");
        if (mlx90614Sensor.hasSensor())
            result = mlx90614Sensor.runOnce();
        if (max30102Sensor.hasSensor())
            result = max30102Sensor.runOnce();

        restoreSchedule();

        if (!startMeasuring(result))
            return disableTelemetry();
        // A power-saving SENSOR woke up for this read, so it does not wait out the broadcast spacing
        return isPowerSavingSensor() ? max(result, (uint32_t)DEFAULT_SENSOR_MINIMUM_WAIT_TIME_BETWEEN_READS) : setStartDelay();
    }

    return runSchedule(UINT32_MAX);
}

bool HealthTelemetryModule::wantUIFrame()
{
    return moduleConfig.telemetry.health_screen_enabled;
}

void HealthTelemetryModule::drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);

    if (lastMeasurementPacket == nullptr) {
        // If there's no valid packet, display "Health"
        display->drawString(x, y, "Health");
        display->drawString(x, y += _fontHeight(FONT_SMALL), "No measurement");
        return;
    }

    // Decode the last measurement packet
    meshtastic_Telemetry lastMeasurement;
    uint32_t agoSecs = service->GetTimeSinceMeshPacket(lastMeasurementPacket);
    const char *lastSender = getSenderShortName(*lastMeasurementPacket);

    const meshtastic_Data &p = lastMeasurementPacket->decoded;
    if (!pb_decode_from_bytes(p.payload.bytes, p.payload.size, &meshtastic_Telemetry_msg, &lastMeasurement)) {
        display->drawString(x, y, "Measurement Error");
        LOG_ERROR("Can't decode last packet");
        return;
    }

    // Display "Health From: ..." on its own
    char agoStr[16];
    if (agoSecs == SINCE_UNKNOWN)
        snprintf(agoStr, sizeof(agoStr), "?"); // no trustworthy arrival time to age against
    else
        snprintf(agoStr, sizeof(agoStr), "%us", (unsigned)agoSecs);
    char headerStr[64];
    snprintf(headerStr, sizeof(headerStr), "Health From: %s(%s)", lastSender, agoStr);
    display->drawString(x, y, headerStr);

    char last_temp[16];
    if (moduleConfig.telemetry.environment_display_fahrenheit) {
        snprintf(last_temp, sizeof(last_temp), "%.0f°F",
                 UnitConversions::CelsiusToFahrenheit(lastMeasurement.variant.health_metrics.temperature));
    } else {
        snprintf(last_temp, sizeof(last_temp), "%.0f°C", lastMeasurement.variant.health_metrics.temperature);
    }

    // Continue with the remaining details
    char tempStr[32];
    snprintf(tempStr, sizeof(tempStr), "Temp: %s", last_temp);
    display->drawString(x, y += _fontHeight(FONT_SMALL), tempStr);
    if (lastMeasurement.variant.health_metrics.has_heart_bpm) {
        char heartStr[32];
        snprintf(heartStr, sizeof(heartStr), "Heart Rate: %u bpm", lastMeasurement.variant.health_metrics.heart_bpm);
        display->drawString(x, y += _fontHeight(FONT_SMALL), heartStr);
    }
    if (lastMeasurement.variant.health_metrics.has_spO2) {
        char spo2Str[32];
        snprintf(spo2Str, sizeof(spo2Str), "spO2: %u %%", lastMeasurement.variant.health_metrics.spO2);
        display->drawString(x, y += _fontHeight(FONT_SMALL), spo2Str);
    }
}

bool HealthTelemetryModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Telemetry *t)
{
    if (t->which_variant == meshtastic_Telemetry_health_metrics_tag) {
        // A request sets the variant with no fields: it is not a reading, so it must not replace the stored measurement.
        // ProtobufModule zeroes the struct before decoding, so an empty one compares equal to init_zero.
        static const meshtastic_HealthMetrics empty = meshtastic_HealthMetrics_init_zero;
        if (memcmp(&t->variant.health_metrics, &empty, sizeof(empty)) == 0)
            return false;
#if defined(DEBUG_PORT) && !defined(DEBUG_MUTE)
        const char *sender = getSenderShortName(mp);

        LOG_INFO("(Received from %s): temperature=%f, heart_bpm=%d, spO2=%d,", sender, t->variant.health_metrics.temperature,
                 t->variant.health_metrics.heart_bpm, t->variant.health_metrics.spO2);

#endif
        // release previous packet before occupying a new spot
        if (lastMeasurementPacket != nullptr)
            packetPool.release(lastMeasurementPacket);

        lastMeasurementPacket = packetPool.allocCopy(mp);
    }

    return false; // Let others look at this message also if they want
}

bool HealthTelemetryModule::getHealthTelemetry(meshtastic_Telemetry *m)
{
    bool valid = false;
    bool hasSensor = false;
    bool get_metrics;
    // getTime() falls back to uptime-as-epoch when unset; 0 lets the receiver use its rx time
    m->time = getValidTime(RTCQualityDevice);
    m->which_variant = meshtastic_Telemetry_health_metrics_tag;
    m->variant.health_metrics = meshtastic_HealthMetrics_init_zero;

    if (max30102Sensor.hasSensor()) {
        get_metrics = max30102Sensor.getMetrics(m);
        valid = valid || get_metrics; // avoid short-circuit evaluation rules
        hasSensor = true;
    }
    if (mlx90614Sensor.hasSensor()) {
        get_metrics = mlx90614Sensor.getMetrics(m);
        valid = valid || get_metrics;
        hasSensor = true;
    }

    return valid && hasSensor;
}

meshtastic_MeshPacket *HealthTelemetryModule::allocReply()
{
    if (currentRequest) {
        if (isMultiHopBroadcastRequest() && !isSensorOrRouterRole()) {
            ignoreRequest = true;
            return NULL;
        }
        auto req = *currentRequest;
        const auto &p = req.decoded;
        meshtastic_Telemetry scratch;
        meshtastic_Telemetry *decoded = NULL;
        memset(&scratch, 0, sizeof(scratch));
        if (pb_decode_from_bytes(p.payload.bytes, p.payload.size, &meshtastic_Telemetry_msg, &scratch)) {
            decoded = &scratch;
        } else {
            LOG_ERROR("Error decoding HealthTelemetry module");
            return NULL;
        }
        // Check for a request for health metrics
        if (decoded->which_variant == meshtastic_Telemetry_health_metrics_tag) {
            meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
            if (getHealthTelemetry(&m)) {
                LOG_INFO("Health telemetry reply to request");
                return allocDataProtobuf(m);
            } else {
                return NULL;
            }
        }
    }
    return NULL;
}

#endif