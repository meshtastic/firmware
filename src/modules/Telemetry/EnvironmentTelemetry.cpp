#include "UptimeClock.h"
#include "configuration.h"

#if HAS_TELEMETRY && !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "Default.h"
#include "EnvironmentTelemetry.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "Power.h"
#include "PowerFSM.h"
#include "Router.h"
#include "TransmitHistory.h"
#include "UnitConversions.h"
#include "buzz.h"
#include "gps/RTC.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/images.h"
#include "main.h"
#include "modules/ExternalNotificationModule.h"
#include "sleep.h"
#include "target_specific.h"
#include <OLEDDisplay.h>

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR_EXTERNAL

// Sensors
#include "Sensor/CGRadSensSensor.h"
#include "Sensor/RCWL9620Sensor.h"
#include "Sensor/nullSensor.h"

namespace graphics
{
extern void drawCommonHeader(OLEDDisplay *display, int16_t x, int16_t y, const char *titleStr, bool force_no_invert,
                             bool show_date);
}
#if __has_include(<Adafruit_AHTX0.h>)
#include "Sensor/AHT10.h"
#endif

#if __has_include(<Adafruit_BME280.h>)
#include "Sensor/BME280Sensor.h"
#endif

#if __has_include(<Adafruit_BMP085.h>)
#include "Sensor/BMP085Sensor.h"
#endif

#if __has_include(<Adafruit_BMP280.h>)
#include "Sensor/BMP280Sensor.h"
#endif

#if __has_include(<Adafruit_LTR390.h>)
#include "Sensor/LTR390UVSensor.h"
#endif

#if __has_include(<Adafruit_BME680.h>)
#include "Sensor/BME680Sensor.h"
#endif

#if __has_include(<Adafruit_DPS310.h>)
#include "Sensor/DPS310Sensor.h"
#endif

#if __has_include(<Adafruit_MCP9808.h>)
#include "Sensor/MCP9808Sensor.h"
#endif

#if __has_include(<Adafruit_LPS2X.h>)
#include "Sensor/LPS22HBSensor.h"
#endif

#if __has_include("RAK12035_SoilMoisture.h") && defined(RAK_4631) && RAK_4631 == 1
#include "Sensor/RAK12035Sensor.h"
#endif

#if __has_include(<Adafruit_VEML7700.h>)
#include "Sensor/VEML7700Sensor.h"
#endif

#if __has_include(<Adafruit_TSL2591.h>)
#include "Sensor/TSL2591Sensor.h"
#endif

#if __has_include(<ClosedCube_OPT3001.h>)
#include "Sensor/OPT3001Sensor.h"
#endif

#if __has_include(<SHTSensor.h>)
#include "Sensor/SHTXXSensor.h"
#endif

#if __has_include(<SparkFun_MLX90632_Arduino_Library.h>)
#include "Sensor/MLX90632Sensor.h"
#endif

#if __has_include(<DFRobot_LarkWeatherStation.h>)
#include "Sensor/DFRobotLarkSensor.h"
#endif

#if __has_include(<DFRobot_RainfallSensor.h>)
#include "Sensor/DFRobotGravitySensor.h"
#endif

#if __has_include(<SparkFun_AS3935.h>)
#include "Sensor/AS3935Sensor.h"
#endif

#if __has_include(<SparkFun_Qwiic_Scale_NAU7802_Arduino_Library.h>)
#include "Sensor/NAU7802Sensor.h"
#endif

#if __has_include(<Adafruit_BMP3XX.h>)
#include "Sensor/BMP3XXSensor.h"
#endif

#if __has_include(<Adafruit_PCT2075.h>)
#include "Sensor/PCT2075Sensor.h"
#endif

#endif
#ifdef T1000X_SENSOR_EN
#include "Sensor/T1000xSensor.h"
#endif

#include "Sensor/MAX31865Sensor.h"

#if ARCH_PORTDUINO
#include "PeripheralConfig.h"
#include "Sensor/CommandSensor.h"
#endif

#if __has_include(<Adafruit_SPA06_003.h>)
#include "Sensor/SPA06Sensor.h"
#endif

#if __has_include(<Adafruit_TSL2561_U.h>)
#include "Sensor/TSL2561Sensor.h"
#endif

#if __has_include(<BH1750_WE.h>)
#include "Sensor/BH1750Sensor.h"
#endif

#if __has_include(<Adafruit_ADS1X15.h>)
#include "Sensor/ADS1X15Sensor.h"
#endif

#if __has_include(<Adafruit_DS248x.h>)
#include "Sensor/DS248XSensor.h"
#endif

#ifdef HAS_RAKHUB
#include "Sensor/RAKSensorHub.h" // env:rak_wismesh_sensorhub only
#endif

#define FAILED_STATE_SENSOR_READ_MULTIPLIER 10
#define DISPLAY_RECEIVEID_MEASUREMENTS_ON_SCREEN true

#include "AirQualityBands.h"
#include "Sensor/AddI2CSensorTemplate.h"
#include "graphics/ScreenFonts.h"
#include <Throttle.h>

EnvironmentTelemetryModule *environmentTelemetryModule = nullptr;

#if ARCH_PORTDUINO
// Also in `sensors`, but read last in getEnvironmentTelemetry() so a configured command wins a shared field.
static TelemetrySensor *commandSensor = nullptr;
#endif

namespace
{
EnvironmentTelemetryModule::DisplaySource gDisplaySource = EnvironmentTelemetryModule::DisplaySource::Mesh;
} // namespace

static constexpr uint16_t TX_HISTORY_KEY_ENVIRONMENT_TELEMETRY = 0x8002;
static constexpr uint32_t IMMEDIATE_SEND_MAX_STALENESS_MS = 5UL * 60UL * 1000; // 5 minutes
static constexpr uint32_t LOCAL_DISPLAY_REFRESH_INTERVAL_MS = 1000;

EnvironmentTelemetryModule::DisplaySource EnvironmentTelemetryModule::getDisplaySource()
{
    return gDisplaySource;
}

void EnvironmentTelemetryModule::setDisplaySource(DisplaySource source)
{
    gDisplaySource = source;
    if (environmentTelemetryModule != nullptr) {
        environmentTelemetryModule->lastLocalDisplayRefreshMs = 0;
        environmentTelemetryModule->refreshDisplayedMeasurement();
    }
}

void EnvironmentTelemetryModule::clearMeasurementPacket()
{
    if (lastMeasurementPacket != nullptr) {
        packetPool.release(lastMeasurementPacket);
        lastMeasurementPacket = nullptr;
    }
}

bool EnvironmentTelemetryModule::shouldDisplayRemoteNode(NodeNum nodeNum) const
{
    if (nodeNum == 0 || nodeNum == nodeDB->getNodeNum()) {
        return false;
    }

    switch (getDisplaySource()) {
    case DisplaySource::LocalSensor:
        return false;
    case DisplaySource::Mesh:
        return true;
    case DisplaySource::FavoriteNodesOnly:
        return nodeDB->isFavorite(nodeNum);
    }

    return false;
}

bool EnvironmentTelemetryModule::shouldKeepCurrentRemoteDisplay() const
{
    if (lastMeasurementPacket == nullptr) {
        return false;
    }

    return shouldDisplayRemoteNode(getFrom(lastMeasurementPacket));
}

bool EnvironmentTelemetryModule::shouldDisplayLocalMeasurement() const
{
    switch (getDisplaySource()) {
    case DisplaySource::LocalSensor:
        return true;
    case DisplaySource::Mesh:
        return !shouldKeepCurrentRemoteDisplay();
    case DisplaySource::FavoriteNodesOnly:
        return false;
    }

    return false;
}

bool EnvironmentTelemetryModule::refreshLocalMeasurementPacket()
{
    meshtastic_Telemetry local = meshtastic_Telemetry_init_zero;
    if (!getEnvironmentTelemetry(&local)) {
        return false;
    }

    meshtastic_MeshPacket *localPacket = allocDataProtobuf(local);
    if (localPacket == nullptr) {
        return false;
    }

    clearMeasurementPacket();
    lastMeasurementPacket = packetPool.allocCopy(*localPacket);
    packetPool.release(localPacket);
    return lastMeasurementPacket != nullptr;
}

void EnvironmentTelemetryModule::refreshDisplayedMeasurement()
{
    if (shouldDisplayLocalMeasurement()) {
        if (lastMeasurementPacket != nullptr &&
            Throttle::isWithinTimespanMs(lastLocalDisplayRefreshMs, LOCAL_DISPLAY_REFRESH_INTERVAL_MS)) {
            return;
        }
        lastLocalDisplayRefreshMs = millis();
        if (!refreshLocalMeasurementPacket()) {
            clearMeasurementPacket();
        }
        return;
    }

    if (!shouldKeepCurrentRemoteDisplay()) {
        clearMeasurementPacket();
    }
}

void EnvironmentTelemetryModule::i2cScanFinished(ScanI2C *i2cScanner)
{
    if (!moduleConfig.telemetry.environment_measurement_enabled && !ENVIRONMENTAL_TELEMETRY_MODULE_ENABLE) {
        return;
    }
    LOG_INFO("Environment Telemetry adding I2C devices");

    /*
        Uncomment the preferences below if you want to use the module
        without having to configure it from the PythonAPI or WebUI.
    */

    // moduleConfig.telemetry.environment_measurement_enabled = 1;
    // moduleConfig.telemetry.environment_screen_enabled = 1;
    // moduleConfig.telemetry.environment_update_interval = 15;

    // order by priority of metrics/values (low top, high bottom)

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR
#if ARCH_PORTDUINO
    // Not an I2C device.
    commandSensor = new CommandSensor(CommandSensorFields::Message::Environment);
    if (commandSensor->initDevice(nullptr, nullptr)) {
        sensors.push_front(commandSensor);
    } else {
        delete commandSensor;
        commandSensor = nullptr;
    }
#endif
#ifdef T1000X_SENSOR_EN
    // Not a real I2C device
    addSensor<T1000xSensor>(i2cScanner, ScanI2C::DeviceType::NONE);
#else
#if HAS_SPA06 && __has_include(<Adafruit_SPA06_003.h>)
    addSensor<SPA06Sensor>(i2cScanner, ScanI2C::DeviceType::SPA06);
#endif
#endif
#endif

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR_EXTERNAL
#if HAS_MAX31865
#ifdef PORTDUINO_LINUX_HARDWARE
    if (peripheralConfigured("MAX31865"))
#endif
        // SPI device, probed in initDevice()
        addSensor<MAX31865Sensor>(i2cScanner, ScanI2C::DeviceType::NONE);
#endif
    addSensor<RCWL9620Sensor>(i2cScanner, ScanI2C::DeviceType::RCWL9620);
    addSensor<CGRadSensSensor>(i2cScanner, ScanI2C::DeviceType::CGRADSENS);
#if __has_include(<DFRobot_LarkWeatherStation.h>)
    addSensor<DFRobotLarkSensor>(i2cScanner, ScanI2C::DeviceType::DFROBOT_LARK);
#endif
#if __has_include(<DFRobot_RainfallSensor.h>)
    addSensor<DFRobotGravitySensor>(i2cScanner, ScanI2C::DeviceType::DFROBOT_RAIN);
#endif
#if __has_include(<SparkFun_AS3935.h>)
    addSensor<AS3935Sensor>(i2cScanner, ScanI2C::DeviceType::AS3935);
#endif
#if __has_include(<Adafruit_AHTX0.h>)
    addSensor<AHT10Sensor>(i2cScanner, ScanI2C::DeviceType::AHT10);
#endif
#if __has_include(<Adafruit_BMP085.h>)
    addSensor<BMP085Sensor>(i2cScanner, ScanI2C::DeviceType::BMP_085);
#endif
#if __has_include(<Adafruit_BME280.h>)
    addSensor<BME280Sensor>(i2cScanner, ScanI2C::DeviceType::BME_280);
#endif
#if __has_include(<Adafruit_LTR390.h>)
    addSensor<LTR390UVSensor>(i2cScanner, ScanI2C::DeviceType::LTR390UV);
#endif
#if __has_include(<Adafruit_BME680.h>)
    addSensor<BME680Sensor>(i2cScanner, ScanI2C::DeviceType::BME_680);
#endif
#if __has_include(<Adafruit_BMP280.h>)
    addSensor<BMP280Sensor>(i2cScanner, ScanI2C::DeviceType::BMP_280);
#endif
#if __has_include(<Adafruit_DPS310.h>)
    addSensor<DPS310Sensor>(i2cScanner, ScanI2C::DeviceType::DPS310);
#endif
#if __has_include(<Adafruit_MCP9808.h>)
    addSensor<MCP9808Sensor>(i2cScanner, ScanI2C::DeviceType::MCP9808);
#endif
#if __has_include(<Adafruit_LPS2X.h>)
    addSensor<LPS22HBSensor>(i2cScanner, ScanI2C::DeviceType::LPS22HB);
#endif
#if __has_include("RAK12035_SoilMoisture.h") && defined(RAK_4631) && RAK_4631 == 1
    addSensor<RAK12035Sensor>(i2cScanner, ScanI2C::DeviceType::RAK12035);
#endif
#if __has_include(<Adafruit_VEML7700.h>)
    addSensor<VEML7700Sensor>(i2cScanner, ScanI2C::DeviceType::VEML7700);
#endif
#if __has_include(<Adafruit_TSL2591.h>)
    addSensor<TSL2591Sensor>(i2cScanner, ScanI2C::DeviceType::TSL2591);
#endif
#if __has_include(<ClosedCube_OPT3001.h>)
    addSensor<OPT3001Sensor>(i2cScanner, ScanI2C::DeviceType::OPT3001);
#endif
#if __has_include(<SparkFun_MLX90632_Arduino_Library.h>)
    addSensor<MLX90632Sensor>(i2cScanner, ScanI2C::DeviceType::MLX90632);
#endif
#if __has_include(<Adafruit_BMP3XX.h>)
    addSensor<BMP3XXSensor>(i2cScanner, ScanI2C::DeviceType::BMP_3XX);
#endif
#if __has_include(<Adafruit_PCT2075.h>)
    addSensor<PCT2075Sensor>(i2cScanner, ScanI2C::DeviceType::PCT2075);
#endif
#if __has_include(<Adafruit_TSL2561_U.h>)
    addSensor<TSL2561Sensor>(i2cScanner, ScanI2C::DeviceType::TSL2561);
#endif
#if __has_include(<SparkFun_Qwiic_Scale_NAU7802_Arduino_Library.h>)
    addSensor<NAU7802Sensor>(i2cScanner, ScanI2C::DeviceType::NAU7802);
#endif
#if __has_include(<BH1750_WE.h>)
    addSensor<BH1750Sensor>(i2cScanner, ScanI2C::DeviceType::BH1750);
#endif
#if __has_include(<Adafruit_ADS1X15.h>)
    addSensor<ADS1X15Sensor>(i2cScanner, ScanI2C::DeviceType::ADS1X15);
    addSensor<ADS1X15Sensor>(i2cScanner, ScanI2C::DeviceType::ADS1X15_ALT);
#endif
#if __has_include(<SHTSensor.h>)
    // TODO Can we scan for multiple sensors connected on the same bus?
    addSensor<SHTXXSensor>(i2cScanner, ScanI2C::DeviceType::SHTXX);
#endif
#if __has_include(<Adafruit_DS248x.h>)
    addSensor<DS248XSensor>(i2cScanner, ScanI2C::DeviceType::DS248X);
#endif

#endif
}

uint32_t EnvironmentTelemetryModule::msUntilNextSend()
{
    const uint32_t intervalMs = Default::getConfiguredOrDefaultMsScaled(moduleConfig.telemetry.environment_update_interval,
                                                                        default_telemetry_broadcast_interval_secs, numOnlineNodes,
                                                                        TrafficType::TELEMETRY);
    const uint32_t lastTelemetry =
        transmitHistory ? transmitHistory->getLastSentToMeshMillis(TX_HISTORY_KEY_ENVIRONMENT_TELEMETRY) : 0;
    return lastTelemetry ? Throttle::remainingMs(lastTelemetry, intervalMs) : 0;
}

int32_t EnvironmentTelemetryModule::runOnce()
{
    if (sleepOnNextExecution == true) {
        if (shouldDeferDeepSleep())
            return PREFLIGHT_SLEEP_RETRY_MS;
        uint32_t nightyNightMs = Default::getConfiguredOrDefaultMs(moduleConfig.telemetry.environment_update_interval,
                                                                   default_telemetry_broadcast_interval_secs);
        if (!readyForSharedSleep(nightyNightMs, nightyNightMs))
            return PREFLIGHT_SLEEP_RETRY_MS;
        sleepOnNextExecution = false;
        LOG_DEBUG("Sleep %ims until next send", nightyNightMs);
        doDeepSleep(nightyNightMs, true, false);
    }

    uint32_t result = UINT32_MAX;

    if (!(moduleConfig.telemetry.environment_measurement_enabled || moduleConfig.telemetry.environment_screen_enabled ||
          ENVIRONMENTAL_TELEMETRY_MODULE_ENABLE)) {
        // If this module is not enabled, and the user doesn't want the display screen don't waste any OSThread time on it
        return disable();
    }

    if (firstTime) {
        // This is the first time the OSThread library has called this function, so do some setup
        firstTime = 0;

        if (moduleConfig.telemetry.environment_measurement_enabled || ENVIRONMENTAL_TELEMETRY_MODULE_ENABLE) {
            LOG_INFO("Environment Telemetry: init");

            // check if we have at least one sensor
            if (!sensors.empty()) {
                result = DEFAULT_SENSOR_MINIMUM_WAIT_TIME_BETWEEN_READS;
            }

#ifdef T1000X_SENSOR_EN
#elif !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR_EXTERNAL
            if (ina219Sensor.hasSensor())
                result = ina219Sensor.runOnce();
            if (ina260Sensor.hasSensor())
                result = ina260Sensor.runOnce();
            if (ina3221Sensor.hasSensor())
                result = ina3221Sensor.runOnce();
            if (max17048Sensor.hasSensor())
                result = max17048Sensor.runOnce();
            // this only works on the wismesh hub with the solar option. This is not an I2C sensor, so we don't need the
            // sensormap here.
#ifdef HAS_RAKPROT
            if (rak9154Sensor.hasSensor())
                result = rak9154Sensor.runOnce();
#endif
#ifdef HAS_RAKHUB
            // 1-Wire SensorHub poll (not I2C); same UART as legacy RAK9154 but different env macro
            if (rakSensorHub.hasSensor())
                result = rakSensorHub.runOnce();
#endif
#endif
            refreshDisplayedMeasurement();
        }
        // it's possible to have this module enabled, only for displaying values on the screen.
        // therefore, we should only enable the sensor loop if measurement is also enabled
        if (result != UINT32_MAX && isPowerSavingSensor())
            registerForSharedSleep();
        return result == UINT32_MAX ? disable() : setStartDelay();
    } else {
        // if we somehow got to a second run of this module with measurement disabled, then just wait forever
        if (!moduleConfig.telemetry.environment_measurement_enabled && !ENVIRONMENTAL_TELEMETRY_MODULE_ENABLE) {
            return disable();
        }

        for (TelemetrySensor *sensor : sensors) {
            uint32_t delay = sensor->runOnce();
            if (delay < result) {
                result = delay;
            }
        }
        refreshDisplayedMeasurement();

        // Give up on a stale immediate-send request rather than fire an arbitrarily late broadcast.
        if (immediateSendRequested &&
            !Throttle::isWithinTimespanMs(immediateSendRequestedAtMs, IMMEDIATE_SEND_MAX_STALENESS_MS)) {
            immediateSendRequested = false;
        }

        uint32_t lastTelemetry =
            transmitHistory ? transmitHistory->getLastSentToMeshMillis(TX_HISTORY_KEY_ENVIRONMENT_TELEMETRY) : 0;
        if (((lastTelemetry == 0) || immediateSendRequested ||
             !Throttle::isWithinTimespanMs(
                 lastTelemetry, Default::getConfiguredOrDefaultMsScaled(moduleConfig.telemetry.environment_update_interval,
                                                                        default_telemetry_broadcast_interval_secs, numOnlineNodes,
                                                                        TrafficType::TELEMETRY))) &&
            airTime->isTxAllowedChannelUtil(config.device.role != meshtastic_Config_DeviceConfig_Role_SENSOR) &&
            airTime->isTxAllowedAirUtil()) {
            sendTelemetry();
            immediateSendRequested = false;
            if (transmitHistory)
                transmitHistory->setLastSentToMesh(TX_HISTORY_KEY_ENVIRONMENT_TELEMETRY);
        } else if (((lastSentToPhone == 0) || !Throttle::isWithinTimespanMs(lastSentToPhone, sendToPhoneIntervalMs)) &&
                   (service->hasToPhoneRoomForTelemetry())) {
            // Just send to phone when it's not our time to send to mesh yet
            // Only while the to-phone queue has room (a client is draining it)
            sendTelemetry(NODENUM_BROADCAST, true);
            lastSentToPhone = Time::skipZero(Time::getMillis());
        }
    }
    if (sleepOnNextExecution) {
        // Honor the pre-sleep grace period armed in sendTelemetry(): OSThread reschedules with
        // this return value, which would otherwise override setIntervalFromNow() with the sensor
        // polling interval (sub-second while a BME680 reading is in flight) and trigger deep sleep
        // while the TX is still on air
        return FIVE_SECONDS_MS;
    }
    return min(sendToPhoneIntervalMs, result);
}

bool EnvironmentTelemetryModule::wantUIFrame()
{
    return moduleConfig.telemetry.environment_screen_enabled;
}

#if HAS_SCREEN
void EnvironmentTelemetryModule::drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    // === Setup display ===
    display->clear();
    display->setFont(FONT_SMALL);
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    int line = 1;

    // === Set Title
    const char *titleStr = (graphics::currentResolution == graphics::ScreenResolution::High) ? "Environment" : "Env.";

    // === Header ===
    graphics::drawCommonHeader(display, x, y, titleStr);

    // === Row spacing setup ===
    const int rowHeight = FONT_HEIGHT_SMALL - 4;
    int currentY = graphics::getTextPositions(display)[line++];

    // === Show "No Telemetry" if no data available ===
    if (!lastMeasurementPacket) {
        display->drawString(x, currentY, "No Telemetry");
        return;
    }

    // Decode the telemetry message from the latest received packet
    const meshtastic_Data &p = lastMeasurementPacket->decoded;
    meshtastic_Telemetry telemetry;
    if (!pb_decode_from_bytes(p.payload.bytes, p.payload.size, &meshtastic_Telemetry_msg, &telemetry)) {
        display->drawString(x, currentY, "No Telemetry");
        return;
    }

    // Bound the float metrics before String(float) renders them (see UnitConversions::displaySafeFloat);
    // the stored packet is always the environment variant.
    {
        auto &e = telemetry.variant.environment_metrics;
        e.temperature = UnitConversions::displaySafeFloat(e.temperature);
        e.relative_humidity = UnitConversions::displaySafeFloat(e.relative_humidity);
        e.barometric_pressure = UnitConversions::displaySafeFloat(e.barometric_pressure);
        e.voltage = UnitConversions::displaySafeFloat(e.voltage);
        e.current = UnitConversions::displaySafeFloat(e.current);
        e.lux = UnitConversions::displaySafeFloat(e.lux);
        e.white_lux = UnitConversions::displaySafeFloat(e.white_lux);
        e.weight = UnitConversions::displaySafeFloat(e.weight);
        e.distance = UnitConversions::displaySafeFloat(e.distance);
        e.radiation = UnitConversions::displaySafeFloat(e.radiation);
    }

    const auto &m = telemetry.variant.environment_metrics;

    // One-wire probes, one per channel (DS248X, MAX31865)
    const struct {
        bool present;
        float celsius;
    } probes[] = {
        {m.has_one_wire_temperature_ch0, m.one_wire_temperature_ch0},
        {m.has_one_wire_temperature_ch1, m.one_wire_temperature_ch1},
        {m.has_one_wire_temperature_ch2, m.one_wire_temperature_ch2},
        {m.has_one_wire_temperature_ch3, m.one_wire_temperature_ch3},
        {m.has_one_wire_temperature_ch4, m.one_wire_temperature_ch4},
        {m.has_one_wire_temperature_ch5, m.one_wire_temperature_ch5},
        {m.has_one_wire_temperature_ch6, m.one_wire_temperature_ch6},
        {m.has_one_wire_temperature_ch7, m.one_wire_temperature_ch7},
    };
    bool hasProbe = false;
    for (const auto &probe : probes)
        hasProbe |= probe.present;

    // Check if any telemetry field has valid data
    bool hasAny = hasProbe || m.has_temperature || m.has_relative_humidity || m.barometric_pressure != 0 || m.has_iaq ||
                  m.voltage != 0 || m.current != 0 || m.lux != 0 || m.white_lux != 0 || m.weight != 0 || m.distance != 0 ||
                  m.radiation != 0;

    if (!hasAny) {
        display->drawString(x, currentY, "No Telemetry");
        return;
    }

    // === First line: Show sender name + time since received (left), and first metric (right) ===
    const bool isLocalTelemetry = (getFrom(lastMeasurementPacket) == nodeDB->getNodeNum());
    const char *sender = isLocalTelemetry ? "Local Sensor" : getSenderShortName(*lastMeasurementPacket);
    String leftStr = String(sender);
    if (!isLocalTelemetry) {
        uint32_t agoSecs = service->GetTimeSinceMeshPacket(lastMeasurementPacket);
        String agoStr = (agoSecs > 864000) ? "?"
                        : (agoSecs > 3600) ? String(agoSecs / 3600) + "h"
                        : (agoSecs > 60)   ? String(agoSecs / 60) + "m"
                                           : String(agoSecs) + "s";
        leftStr += " (" + agoStr + ")";
    }
    display->drawString(x, currentY, leftStr); // Left side: who and when

    // === Collect sensor readings as label strings (no icons) ===
    std::vector<String> entries;

    const auto tempString = [](float celsius) {
        return moduleConfig.telemetry.environment_display_fahrenheit
                   ? String(UnitConversions::CelsiusToFahrenheit(celsius), 1) + "°F"
                   : String(celsius, 1) + "°C";
    };
    if (m.has_temperature)
        entries.push_back("Tmp: " + tempString(m.temperature));
    if (m.has_relative_humidity)
        entries.push_back("Hum: " + String(m.relative_humidity, 0) + "%");
    if (m.barometric_pressure != 0)
        entries.push_back("Prss: " + String(m.barometric_pressure, 0) + " hPa");
    if (m.has_iaq) {
        // UBA/BSEC wording, matching Meshtastic-Apple's Iaq enum: this is a VOC proxy, not a
        // particulate AQI, so EPA's health words belong to the index that actually is one.
        const airquality::IaqBand band = airquality::iaqBand(m.iaq);
        const bool wide = graphics::currentResolution == graphics::ScreenResolution::High;
        String aqi = "IAQ: " + String(m.iaq) + " (" +
                     String(wide ? airquality::iaqBandLabel(band) : airquality::iaqBandLabelShort(band)) + ")";

        // Thresholds are unchanged: banner above 150, buzzer above 200. Both land exactly on a
        // band start under the new cuts, so the relabel moves no behaviour.
        String bannerMsg;
        uint8_t alertBand = 0; // 0 = below the banner threshold
        if (m.iaq > 150) {
            bannerMsg = String(airquality::iaqBandLabel(band)) + " IAQ";
            alertBand = (uint8_t)band - (uint8_t)airquality::IaqBand::LightlyPolluted;
        }

        entries.push_back(aqi);

        // === IAQ alert logic ===
        // Only our own reading may touch the alert state. In Mesh display mode this frame also
        // draws remote nodes, and letting a remote one re-arm the ladder would replay the banner
        // and buzzer for local air that has not recovered.
        if (isLocalTelemetry) {
            if (!alertBand) {
                lastAlertBand = 0; // back under the threshold: re-arm escalation
            } else {
                // A step up in band bypasses the cooldown: a fast climb through two bands would
                // otherwise show only the first banner and never reach the buzzer.
                const bool cooledDown = lastAlertMs == 0 || Throttle::hasElapsed(lastAlertMs, IAQ_ALERT_COOLDOWN_MS);
                if (alertBand > lastAlertBand || cooledDown) {
                    LOG_INFO("drawFrame: IAQ %d (own) - showing banner: %s", m.iaq, bannerMsg.c_str());
                    screen->showSimpleBanner(bannerMsg.c_str(), 3000);

                    // Only buzz if IAQ is over 200
                    if (m.iaq > 200 && moduleConfig.external_notification.enabled && !externalNotificationModule->getMute()) {
                        playLongBeep();
                    }

                    lastAlertMs = Time::skipZero(Time::getMillis());
                    lastAlertBand = alertBand;
                }
            }
        }
    }
    if (m.voltage != 0 || m.current != 0)
        entries.push_back(String(m.voltage, 1) + "V / " + String(m.current, 0) + "mA");
    if (m.lux != 0)
        entries.push_back("Light: " + String(m.lux, 0) + "lx");
    if (m.white_lux != 0)
        entries.push_back("White: " + String(m.white_lux, 0) + "lx");
    if (m.weight != 0)
        entries.push_back("Weight: " + String(m.weight, 0) + "kg");
    if (m.distance != 0)
        entries.push_back("Level: " + String(m.distance, 0) + "mm");
    if (m.radiation != 0)
        entries.push_back("Rad: " + String(m.radiation, 2) + " µR/h");
    // Last, so up to eight probes never push another metric off a small screen
    for (size_t ch = 0; ch < sizeof(probes) / sizeof(probes[0]); ch++) {
        if (probes[ch].present)
            entries.push_back("T" + String((int)ch) + ": " + tempString(UnitConversions::displaySafeFloat(probes[ch].celsius)));
    }

    // === Show first available metric on top-right of first line ===
    if (!entries.empty()) {
        String valueStr = entries.front();
        int rightX = SCREEN_WIDTH - display->getStringWidth(valueStr);
        display->drawString(rightX, currentY, valueStr);
        entries.erase(entries.begin()); // Remove from queue
    }

    // === Advance to next line for remaining telemetry entries ===
    currentY += rowHeight;

    // === Draw remaining entries in 2-column format (left and right) ===
    const int rightX = SCREEN_WIDTH / 2;
    for (size_t i = 0; i < entries.size(); i++) {
        // Left column
        display->drawString(x, currentY, entries[i]);

        // Right column if it exists and the left entry leaves it free
        if (i + 1 < entries.size() && display->getStringWidth(entries[i]) < rightX)
            display->drawString(rightX, currentY, entries[++i]);

        currentY += rowHeight;
    }
    graphics::drawCommonFooter(display, x, y);
}
#endif

bool EnvironmentTelemetryModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Telemetry *t)
{
    if (t->which_variant == meshtastic_Telemetry_environment_metrics_tag) {
        // A request sets the variant with no fields: it is not a reading, so it must not replace the sender's metrics.
        // ProtobufModule zeroes the struct before decoding, so an empty one compares equal to init_zero.
        static const meshtastic_EnvironmentMetrics empty = meshtastic_EnvironmentMetrics_init_zero;
        if (memcmp(&t->variant.environment_metrics, &empty, sizeof(empty)) == 0)
            return false;
#if defined(DEBUG_PORT) && !defined(DEBUG_MUTE)
        const char *sender = getSenderShortName(mp);

        LOG_INFO("(Received from %s): barometric_pressure=%f, current=%f, gas_resistance=%f, relative_humidity=%f, "
                 "temperature=%f",
                 sender, t->variant.environment_metrics.barometric_pressure, t->variant.environment_metrics.current,
                 t->variant.environment_metrics.gas_resistance, t->variant.environment_metrics.relative_humidity,
                 t->variant.environment_metrics.temperature);
        LOG_INFO("(Received from %s): voltage=%f, IAQ=%d, distance=%f, lux=%f, white_lux=%f", sender,
                 t->variant.environment_metrics.voltage, t->variant.environment_metrics.iaq,
                 t->variant.environment_metrics.distance, t->variant.environment_metrics.lux,
                 t->variant.environment_metrics.white_lux);

        LOG_INFO("(Received from %s): wind speed=%fm/s, direction=%d degrees, weight=%fkg", sender,
                 t->variant.environment_metrics.wind_speed, t->variant.environment_metrics.wind_direction,
                 t->variant.environment_metrics.weight);

        LOG_INFO("(Received from %s): radiation=%fµR/h", sender, t->variant.environment_metrics.radiation);

#endif
        // Cache the latest env metrics per node on NodeDB so the phone can
        // pull last-known values across reboots and replays.
        nodeDB->updateTelemetry(getFrom(&mp), *t, RX_SRC_RADIO);

        const NodeNum senderNode = getFrom(&mp);
        if (shouldDisplayRemoteNode(senderNode)) {
            clearMeasurementPacket();
            lastMeasurementPacket = packetPool.allocCopy(mp);
        } else if (!shouldKeepCurrentRemoteDisplay()) {
            refreshDisplayedMeasurement();
        }
    }

    return false; // Let others look at this message also if they want
}

bool EnvironmentTelemetryModule::getEnvironmentTelemetry(meshtastic_Telemetry *m)
{
    bool valid = false;
    bool hasSensor = false;
    // getMetrics() doesn't always get evaluated because of
    // short-circuit evaluation rules in c++
    bool get_metrics;
    m->time = getTime();
    m->which_variant = meshtastic_Telemetry_environment_metrics_tag;
    m->variant.environment_metrics = meshtastic_EnvironmentMetrics_init_zero;

    for (TelemetrySensor *sensor : sensors) {
#if ARCH_PORTDUINO
        if (sensor == commandSensor)
            continue;
#endif
        get_metrics = sensor->getMetrics(m); // avoid short-circuit evaluation rules
        valid = valid || get_metrics;
        hasSensor = true;
    }

#ifndef T1000X_SENSOR_EN
    if (ina219Sensor.hasSensor()) {
        get_metrics = ina219Sensor.getMetrics(m);
        valid = valid || get_metrics;
        hasSensor = true;
    }
    if (ina260Sensor.hasSensor()) {
        get_metrics = ina260Sensor.getMetrics(m);
        valid = valid || get_metrics;
        hasSensor = true;
    }
    if (ina3221Sensor.hasSensor()) {
        get_metrics = ina3221Sensor.getMetrics(m);
        valid = valid || get_metrics;
        hasSensor = true;
    }
    if (max17048Sensor.hasSensor()) {
        get_metrics = max17048Sensor.getMetrics(m);
        valid = valid || get_metrics;
        hasSensor = true;
    }
#endif
#ifdef HAS_RAKPROT
    if (rak9154Sensor.hasSensor()) {
        get_metrics = rak9154Sensor.getMetrics(m);
        valid = valid || get_metrics;
        hasSensor = true;
    }
#endif
#ifdef HAS_RAKHUB
    // IPSO cache -> EnvironmentMetrics; chemistry off unless RAK_SENSORHUB_EXTENDED_ENV_METRICS.
    if (rakSensorHub.hasSensor()) {
        get_metrics = rakSensorHub.getMetrics(m);
        valid = valid || get_metrics;
        hasSensor = true;
    }
#endif
#if ARCH_PORTDUINO
    if (commandSensor) {
        get_metrics = commandSensor->getMetrics(m);
        valid = valid || get_metrics;
        hasSensor = true;
    }
#endif
    return valid && hasSensor;
}

meshtastic_MeshPacket *EnvironmentTelemetryModule::allocReply()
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
            LOG_ERROR("Error decoding EnvironmentTelemetry module");
            return NULL;
        }
        // Check for a request for environment metrics
        if (decoded->which_variant == meshtastic_Telemetry_environment_metrics_tag) {
            meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
            if (getEnvironmentTelemetry(&m)) {
                LOG_INFO("Environment telemetry reply to request");
                return allocDataProtobuf(m);
            } else {
                return NULL;
            }
        }
    }
    return NULL;
}

bool EnvironmentTelemetryModule::sendTelemetry(NodeNum dest, bool phoneOnly)
{
    meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
    m.which_variant = meshtastic_Telemetry_environment_metrics_tag;
    m.time = getTime();

    bool validTelemetry = getEnvironmentTelemetry(&m);

    if (validTelemetry) {
        if (m.variant.environment_metrics.has_temperature || m.variant.environment_metrics.has_relative_humidity ||
            m.variant.environment_metrics.has_barometric_pressure)
            LOG_INFO("Send: barometric_pressure=%fkPa, relative_humidity=%f%RH, temperature=%fdegC",
                     m.variant.environment_metrics.barometric_pressure, m.variant.environment_metrics.relative_humidity,
                     m.variant.environment_metrics.temperature);

        if (m.variant.environment_metrics.has_voltage || m.variant.environment_metrics.has_current ||
            m.variant.environment_metrics.has_iaq || m.variant.environment_metrics.has_gas_resistance)
            LOG_INFO("Send: voltage=%f, current=%f, IAQ=%d, gas_resistance=%f", m.variant.environment_metrics.voltage,
                     m.variant.environment_metrics.current, m.variant.environment_metrics.iaq,
                     m.variant.environment_metrics.gas_resistance);

        if (m.variant.environment_metrics.has_distance || m.variant.environment_metrics.has_lux)
            LOG_INFO("Send: distance=%f, lux=%f", m.variant.environment_metrics.distance, m.variant.environment_metrics.lux);

        if (m.variant.environment_metrics.has_wind_speed || m.variant.environment_metrics.has_wind_direction)
            LOG_INFO("Send: wind speed=%fm/s, direction=%d degrees", m.variant.environment_metrics.wind_speed,
                     m.variant.environment_metrics.wind_direction);

        if (m.variant.environment_metrics.has_weight)
            LOG_INFO("Send: weight=%fkg", m.variant.environment_metrics.weight);

        if (m.variant.environment_metrics.has_radiation)
            LOG_INFO("Send: radiation=%fµR/h", m.variant.environment_metrics.radiation);

        if (m.variant.environment_metrics.has_soil_temperature || m.variant.environment_metrics.has_soil_moisture)
            LOG_INFO("Send: soil_temperature=%f, soil_moisture=%u", m.variant.environment_metrics.soil_temperature,
                     m.variant.environment_metrics.soil_moisture);

        if (m.variant.environment_metrics.has_adc_voltage_ch0 || m.variant.environment_metrics.has_adc_voltage_ch1 ||
            m.variant.environment_metrics.has_adc_voltage_ch2 || m.variant.environment_metrics.has_adc_voltage_ch3)
            LOG_INFO("Send: adc_ch0=%f, adc_ch1=%f, adc_ch2=%f, adc_ch3=%f", m.variant.environment_metrics.adc_voltage_ch0,
                     m.variant.environment_metrics.adc_voltage_ch1, m.variant.environment_metrics.adc_voltage_ch2,
                     m.variant.environment_metrics.adc_voltage_ch3);

        if (m.variant.environment_metrics.has_adc_voltage_ch4 || m.variant.environment_metrics.has_adc_voltage_ch5 ||
            m.variant.environment_metrics.has_adc_voltage_ch6 || m.variant.environment_metrics.has_adc_voltage_ch7)
            LOG_INFO("Send: adc_ch4=%f, adc_ch5=%f, adc_ch6=%f, adc_ch7=%f", m.variant.environment_metrics.adc_voltage_ch4,
                     m.variant.environment_metrics.adc_voltage_ch5, m.variant.environment_metrics.adc_voltage_ch6,
                     m.variant.environment_metrics.adc_voltage_ch7);

        if (m.variant.environment_metrics.has_lightning_strike_count_1h)
            LOG_INFO("Send: lightning=%u, distance=%fkm", m.variant.environment_metrics.lightning_strike_count_1h,
                     m.variant.environment_metrics.lightning_distance_km);

        meshtastic_MeshPacket *p = allocDataProtobuf(m);
        if (!p) {
            validTelemetry = false;
        } else {
            p->to = dest;
            p->decoded.want_response = false;
            if (config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR)
                p->priority = meshtastic_MeshPacket_Priority_RELIABLE;
            else
                p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
            if (phoneOnly) {
                LOG_INFO("Send packet to phone");
                service->sendToPhone(p);
            } else {
                LOG_INFO("Send packet to mesh");
                service->sendToMesh(p, RX_SRC_LOCAL, true);

                if (isPowerSavingSensor()) {
                    meshtastic_ClientNotification *notification = clientNotificationPool.allocZeroed();
                    if (notification) {
                        notification->level = meshtastic_LogRecord_Level_INFO;
                        notification->type = meshtastic_ClientNotification_NotificationType_TELEMETRY_SENT_SLEEPING;
                        notification->time = getValidTime(RTCQualityFromNet);
                        sprintf(notification->message, "Sending telemetry and sleeping for %us interval in a moment",
                                Default::getConfiguredOrDefaultMs(moduleConfig.telemetry.environment_update_interval,
                                                                  default_telemetry_broadcast_interval_secs) /
                                    1000U);
                        service->sendClientNotification(notification);
                    }
                }
            }
        }
    }

    // Arm the pre-sleep sequence even when no valid reading was available this cycle (e.g. a
    // failed sensor read): a power-saving SENSOR node must still return to deep sleep,
    // otherwise it stays awake until the next telemetry interval and drains its battery
    if (!phoneOnly && isPowerSavingSensor()) {
        if (!validTelemetry)
            LOG_WARN("Env telemetry unavailable, sleep without send");
        sleepOnNextExecution = true;
        preflightSleepDeferrals = 0;
        LOG_DEBUG("Start next execution in 5s, then sleep");
        setIntervalFromNow(FIVE_SECONDS_MS);
    }
    return validTelemetry;
}

AdminMessageHandleResult EnvironmentTelemetryModule::handleAdminMessageForModule(const meshtastic_MeshPacket &mp,
                                                                                 meshtastic_AdminMessage *request,
                                                                                 meshtastic_AdminMessage *response)
{
    AdminMessageHandleResult result = AdminMessageHandleResult::NOT_HANDLED;
#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR_EXTERNAL

    for (TelemetrySensor *sensor : sensors) {
        result = sensor->handleAdminMessage(mp, request, response);
        if (result != AdminMessageHandleResult::NOT_HANDLED)
            return result;
    }

    if (ina219Sensor.hasSensor()) {
        result = ina219Sensor.handleAdminMessage(mp, request, response);
        if (result != AdminMessageHandleResult::NOT_HANDLED)
            return result;
    }
    if (ina260Sensor.hasSensor()) {
        result = ina260Sensor.handleAdminMessage(mp, request, response);
        if (result != AdminMessageHandleResult::NOT_HANDLED)
            return result;
    }
    if (ina3221Sensor.hasSensor()) {
        result = ina3221Sensor.handleAdminMessage(mp, request, response);
        if (result != AdminMessageHandleResult::NOT_HANDLED)
            return result;
    }
    if (max17048Sensor.hasSensor()) {
        result = max17048Sensor.handleAdminMessage(mp, request, response);
        if (result != AdminMessageHandleResult::NOT_HANDLED)
            return result;
    }
#endif
    return result;
}

#endif
