#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_AIR_QUALITY_SENSOR && __has_include(<SensirionI2CSgp40.h>)

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "FSCommon.h"
#include "SGP40Sensor.h"
#include "SafeFile.h"
#include "UptimeClock.h"
#include "mesh/Throttle.h"
#include "sleep.h"
#ifdef ARCH_ESP32
#include <esp_system.h>
#endif

// Drop the published index if sampling stalls, rather than freezing a stale baseline on the wire.
#define SGP40_SAMPLE_FRESH_MS (6 * Sgp40VocEstimator::SAMPLE_INTERVAL_MS)

SGP40Sensor::SGP40Sensor() : TelemetrySensor(meshtastic_TelemetrySensorType_SGP40, "SGP40") {}

bool SGP40Sensor::initDevice(TwoWire *bus, ScanI2C::FoundDevice *dev)
{
    LOG_INFO("Init sensor: %s", sensorName);

    // A deep-sleeping node wakes further apart than Sensirion's 600s resume window, so the
    // baseline can never condition - it would burn the hotplate all year to report nothing.
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR && config.power.is_power_saving) {
        LOG_WARN("%s: VOC Index needs continuous sampling, unsupported on a power-saving SENSOR node", sensorName);
        return false;
    }

    _bus = bus;
    _address = dev->address.address;
    _port = dev->address.port;

    sgp40.begin(*_bus);

    // An SGP41 answers at the same address; a serial-number read tells them apart cheaply.
    uint16_t serial[3] = {0};
    if (sgp40.getSerialNumber(serial, 3) != SGP40_NO_ERROR) {
        LOG_ERROR("%s: serial number read failed", sensorName);
        return false;
    }

    status = 1;
    LOG_INFO("%s Enabled", sensorName);
    loadState();
    rebootObserver.observe(&notifyReboot);

    initI2CSensor();
    return true;
}

int32_t SGP40Sensor::runOnce()
{
    if (!status)
        return INT32_MAX; // never initialised: stop the module polling us

    const uint32_t now = Time::skipZero(Time::getMillis());
    const uint32_t elapsed = lastSampleMs ? now - lastSampleMs : 0;
    // The module also wakes for other sensors; only sample on our own cadence.
    if (lastSampleMs && Throttle::isWithinTimespanMs(lastSampleMs, Sgp40VocEstimator::SAMPLE_INTERVAL_MS))
        return Sgp40VocEstimator::SAMPLE_INTERVAL_MS - elapsed;

    uint16_t sraw = 0;
    if (sgp40.measureRawSignal(compensationRh, compensationT, sraw) != SGP40_NO_ERROR) {
        LOG_WARN("%s: raw measurement failed", sensorName);
        return Sgp40VocEstimator::SAMPLE_INTERVAL_MS;
    }
    lastSampleMs = now;

    uint16_t index = 0;
    if (estimator.update(sraw, elapsed, &index)) {
        lastVocIndex = index;
        lastIndexMs = now;
    }

    return Sgp40VocEstimator::SAMPLE_INTERVAL_MS;
}

bool SGP40Sensor::getMetrics(meshtastic_Telemetry *measurement)
{
    if (!lastIndexMs || !Throttle::isWithinTimespanMs(lastIndexMs, SGP40_SAMPLE_FRESH_MS))
        return false;

    measurement->variant.air_quality_metrics.has_pm_voc_idx = true;
    measurement->variant.air_quality_metrics.pm_voc_idx = (float)lastVocIndex;

    LOG_DEBUG("Got %s reading: voc_idx=%u", sensorName, lastVocIndex);
    return true;
}

namespace
{
// Only a software reset (our own controlled reboot) is short enough to resume across; after a
// power-on or anything we can't identify, the time off is unknown, so start fresh.
bool bootWasSoftwareReset()
{
#if defined(ARCH_NRF52)
    return readResetReason() & POWER_RESETREAS_SREQ_Msk;
#elif defined(ARCH_ESP32)
    return esp_reset_reason() == ESP_RST_SW;
#else
    return false;
#endif
}

struct Sgp40State {
    uint32_t magic;
    float mean;
    float stdDev;
};
constexpr uint32_t SGP40_STATE_MAGIC = 0x53475034; // "SGP4"
} // namespace

void SGP40Sensor::loadState()
{
#ifdef FSCom
    Sgp40State state = {};
    bool haveBlob = false;
    spiLock->lock();
    auto file = FSCom.open(stateFileName, FILE_O_READ);
    if (file) {
        haveBlob = file.read((uint8_t *)&state, sizeof(state)) == sizeof(state);
        file.close();
        FSCom.remove(stateFileName); // one use only: a later power cut must not resume it
    }
    spiLock->unlock();

    if (haveBlob && state.magic == SGP40_STATE_MAGIC && bootWasSoftwareReset() && estimator.resume(state.mean, state.stdDev))
        LOG_INFO("%s VOC baseline resumed from before the reboot", sensorName);
#endif
}

int SGP40Sensor::beforeReboot(void *)
{
#ifdef FSCom
    Sgp40State state = {SGP40_STATE_MAGIC, 0, 0};
    // A baseline last fed outside Sensirion's resume window is already stale.
    if (!lastSampleMs || !Throttle::isWithinTimespanMs(lastSampleMs, Sgp40VocEstimator::MAX_GAP_MS))
        return 0;
    if (!estimator.getState(&state.mean, &state.stdDev))
        return 0;
    auto file = SafeFile(stateFileName, true);
    file.write((uint8_t *)&state, sizeof(state));
    if (!file.close())
        LOG_WARN("Can't write %s state (File: %s)", sensorName, stateFileName);
#endif
    return 0;
}

#endif
