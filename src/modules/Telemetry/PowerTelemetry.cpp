#include "UptimeClock.h"
#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "Default.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "Power.h"
#include "PowerFSM.h"
#include "PowerTelemetry.h"
#include "Router.h"
#include "TransmitHistory.h"
#include "gps/RTC.h"
#include "graphics/SharedUIDisplay.h"
#include "main.h"
#include "sleep.h"
#include "target_specific.h"

#define FAILED_STATE_SENSOR_READ_MULTIPLIER 10
#define DISPLAY_RECEIVEID_MEASUREMENTS_ON_SCREEN true

#include "graphics/ScreenFonts.h"
#include <Throttle.h>

#include "FSCommon.h"

// SENSOR role keeps its readings in a file, so a batch survives reboot and deep sleep. Not on STM32 (tiny flash)
// nor without batching.
#if !defined(POWER_TELEMETRY_HISTORY_PATH) && defined(FSCom) && !defined(ARCH_STM32)
#define POWER_TELEMETRY_HISTORY_PATH "/prefs/power_history.bin"
#endif
#if MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
#undef POWER_TELEMETRY_HISTORY_PATH
#endif
#ifdef POWER_TELEMETRY_HISTORY_PATH
#include "FileTelemetryStore.h"
#endif

// Power reads fixed INA/MAX17048 instances, none of which sleeps between reads
static std::forward_list<TelemetrySensor *> noSleepingSensors;

std::forward_list<TelemetrySensor *> &PowerTelemetryModule::sensorList()
{
    return noSleepingSensors;
}

TelemetryStore<meshtastic_PowerMetrics> *PowerTelemetryModule::makePersistentStore()
{
#ifdef POWER_TELEMETRY_HISTORY_PATH
    auto *persistent = makeFileTelemetryStore<meshtastic_PowerMetrics>(POWER_TELEMETRY_HISTORY_PATH, POWER_TELEMETRY_HISTORY_SIZE,
                                                                       POWER_TELEMETRY_HISTORY_FS);
    if (persistent && persistent->isUsable())
        return persistent;
    // No card, full filesystem, whatever: measuring into RAM beats not measuring
    delete persistent;
    LOG_WARN("%s history: %s unusable, keeping readings in RAM", TAG, POWER_TELEMETRY_HISTORY_PATH);
#endif
    return nullptr;
}

void PowerTelemetryModule::onNewLatest(const meshtastic_Telemetry &m, bool)
{
    meshtastic_MeshPacket *p = allocLatestPacket(m);
    if (!p)
        return;
    if (lastMeasurementPacket != nullptr)
        packetPool.release(lastMeasurementPacket);
    lastMeasurementPacket = p;
}

void PowerTelemetryModule::logTelemetry(const meshtastic_Telemetry &m)
{
    const meshtastic_PowerMetrics &p = m.variant.power_metrics;
    LOG_INFO("Send: ch1_voltage=%f, ch2_voltage=%f, ch3_voltage=%f", p.ch1_voltage, p.ch2_voltage, p.ch3_voltage);
    if (p.has_ch1_current || p.has_ch2_current || p.has_ch3_current)
        LOG_INFO("Send: ch1_current=%f, ch2_current=%f, ch3_current=%f", p.ch1_current, p.ch2_current, p.ch3_current);
}

int32_t PowerTelemetryModule::runOnce()
{
    if (sleepOnNextExecution == true) {
        if (shouldDeferDeepSleep())
            return PREFLIGHT_SLEEP_RETRY_MS;
        sleepOnNextExecution = false;
        enterSharedDeepSleep(); // returns only when a read or publish is too close to be worth sleeping
    }

    if (!moduleConfig.telemetry.power_measurement_enabled || !history)
        return disableTelemetry();

    if (firstTime) {
        // This is the first time the OSThread library has called this function, so do some setup
        firstTime = false;
        uint32_t result = UINT32_MAX;

#if HAS_TELEMETRY
        LOG_INFO("Power Telemetry: init");
        // If sensor is already initialized by EnvironmentTelemetryModule, then we don't need to initialize it again,
        // but we need to set the result to != UINT32_MAX to avoid it being disabled
        if (ina219Sensor.hasSensor())
            result = ina219Sensor.isInitialized() ? 0 : ina219Sensor.runOnce();
        if (ina226Sensor.hasSensor())
            result = ina226Sensor.isInitialized() ? 0 : ina226Sensor.runOnce();
        if (ina260Sensor.hasSensor())
            result = ina260Sensor.isInitialized() ? 0 : ina260Sensor.runOnce();
        if (ina3221Sensor.hasSensor())
            result = ina3221Sensor.isInitialized() ? 0 : ina3221Sensor.runOnce();
        if (max17048Sensor.hasSensor())
            result = max17048Sensor.isInitialized() ? 0 : max17048Sensor.runOnce();
#endif

        restoreSchedule();

        if (!startMeasuring(result))
            return disableTelemetry();
        // A power-saving SENSOR woke up for this read, so it does not wait out the broadcast spacing
        return isPowerSavingSensor() ? max(result, (uint32_t)DEFAULT_SENSOR_MINIMUM_WAIT_TIME_BETWEEN_READS) : setStartDelay();
    }

    return runSchedule(UINT32_MAX);
}

namespace graphics
{
extern void drawCommonHeader(OLEDDisplay *display, int16_t x, int16_t y, const char *titleStr, bool force_no_invert,
                             bool show_date);
}

bool PowerTelemetryModule::wantUIFrame()
{
    return moduleConfig.telemetry.power_screen_enabled;
}

#if HAS_SCREEN
void PowerTelemetryModule::drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    display->clear();
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    display->setFont(FONT_SMALL);
    int line = 1;

    // === Set Title
    const char *titleStr = (graphics::currentResolution == graphics::ScreenResolution::High) ? "Power Telem." : "Power";

    // === Header ===
    graphics::drawCommonHeader(display, x, y, titleStr);

    if (lastMeasurementPacket == nullptr) {
        // In case of no valid packet, display "Power Telemetry", "No measurement"
        display->drawString(x, graphics::getTextPositions(display)[line++], "No measurement");
        return;
    }

    // Decode the last power packet
    meshtastic_Telemetry lastMeasurement;
    uint32_t agoSecs = service->GetTimeSinceMeshPacket(lastMeasurementPacket);
    const char *lastSender = getSenderShortName(*lastMeasurementPacket);

    const meshtastic_Data &p = lastMeasurementPacket->decoded;
    if (!pb_decode_from_bytes(p.payload.bytes, p.payload.size, &meshtastic_Telemetry_msg, &lastMeasurement)) {
        display->drawString(x, graphics::getTextPositions(display)[line++], "Measurement Error");
        LOG_ERROR("Can't decode last packet");
        return;
    }

    // Display "Pow. From: ..."
    char agoStr[16];
    if (agoSecs == SINCE_UNKNOWN)
        snprintf(agoStr, sizeof(agoStr), "?"); // no trustworthy arrival time to age against
    else
        snprintf(agoStr, sizeof(agoStr), "%us", (unsigned)agoSecs);
    char fromStr[64];
    snprintf(fromStr, sizeof(fromStr), "Pow. From: %s (%s)", lastSender, agoStr);
    display->drawString(x, graphics::getTextPositions(display)[line++], fromStr);

    // Display current and voltage based on ...power_metrics.has_[channel/voltage/current]... flags
    const auto &m = lastMeasurement.variant.power_metrics;
    int lineY = graphics::getTextPositions(display)[line];

    auto drawLine = [&](const char *label, float voltage, float current) {
        char lineStr[64];
        snprintf(lineStr, sizeof(lineStr), "%s: %.2fV %.0fmA", label, voltage, current);
        display->drawString(x, lineY, lineStr);
        lineY += _fontHeight(FONT_SMALL);
    };

    if (m.has_ch1_voltage || m.has_ch1_current) {
        drawLine("Ch1", m.ch1_voltage, m.ch1_current);
    }
    if (m.has_ch2_voltage || m.has_ch2_current) {
        drawLine("Ch2", m.ch2_voltage, m.ch2_current);
    }
    if (m.has_ch3_voltage || m.has_ch3_current) {
        drawLine("Ch3", m.ch3_voltage, m.ch3_current);
    }
    graphics::drawCommonFooter(display, x, y);
}
#endif

bool PowerTelemetryModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Telemetry *t)
{
    if (t->which_variant == meshtastic_Telemetry_power_metrics_tag) {
        // A request sets the variant with no fields: it is not a reading, so it must not replace the stored measurement.
        // ProtobufModule zeroes the struct before decoding, so an empty one compares equal to init_zero.
        static const meshtastic_PowerMetrics empty = meshtastic_PowerMetrics_init_zero;
        if (memcmp(&t->variant.power_metrics, &empty, sizeof(empty)) == 0)
            return false;
#if defined(DEBUG_PORT) && !defined(DEBUG_MUTE)
        const char *sender = getSenderShortName(mp);

        LOG_INFO("(Received from %s): ch1_voltage=%.1f, ch1_current=%.1f, ch2_voltage=%.1f, ch2_current=%.1f, "
                 "ch3_voltage=%.1f, ch3_current=%.1f",
                 sender, t->variant.power_metrics.ch1_voltage, t->variant.power_metrics.ch1_current,
                 t->variant.power_metrics.ch2_voltage, t->variant.power_metrics.ch2_current, t->variant.power_metrics.ch3_voltage,
                 t->variant.power_metrics.ch3_current);
#endif
        // release previous packet before occupying a new spot
        if (lastMeasurementPacket != nullptr)
            packetPool.release(lastMeasurementPacket);

        lastMeasurementPacket = packetPool.allocCopy(mp);
    }

    return false; // Let others look at this message also if they want
}

bool PowerTelemetryModule::getPowerTelemetry(meshtastic_Telemetry *m)
{
    bool valid = false;
    // getTime() falls back to uptime-as-epoch when unset; 0 lets the receiver use its rx time
    m->time = getValidTime(RTCQualityDevice);
    m->which_variant = meshtastic_Telemetry_power_metrics_tag;

    m->variant.power_metrics = meshtastic_PowerMetrics_init_zero;
#if HAS_TELEMETRY
    if (ina219Sensor.hasSensor())
        valid = ina219Sensor.getMetrics(m);
    if (ina226Sensor.hasSensor())
        valid = ina226Sensor.getMetrics(m);
    if (ina260Sensor.hasSensor())
        valid = ina260Sensor.getMetrics(m);
    if (ina3221Sensor.hasSensor())
        valid = ina3221Sensor.getMetrics(m);
    if (max17048Sensor.hasSensor())
        valid = max17048Sensor.getMetrics(m);
#endif

    return valid;
}

meshtastic_MeshPacket *PowerTelemetryModule::allocReply()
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
            LOG_ERROR("Error decoding PowerTelemetry module");
            return NULL;
        }
        // Check for a request for power metrics
        if (decoded->which_variant == meshtastic_Telemetry_power_metrics_tag) {
            meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
            if (getPowerTelemetry(&m)) {
                LOG_INFO("Power telemetry reply to request");
                return allocDataProtobuf(m);
            } else {
                return NULL;
            }
        }
    }

    return NULL;
}

#endif