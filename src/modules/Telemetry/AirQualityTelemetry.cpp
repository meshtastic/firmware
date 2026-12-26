#include "DebugConfiguration.h"
#include "UptimeClock.h"
#include "configuration.h"

#if HAS_TELEMETRY && !MESHTASTIC_EXCLUDE_AIR_QUALITY_SENSOR

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "AirQualityTelemetry.h"
#include "Default.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "PowerFSM.h"
#include "Router.h"
#include "TransmitHistory.h"
#include "UnitConversions.h"
#include "detect/ScanI2CTwoWire.h"
#include "gps/RTC.h"
#include "graphics/ScreenFonts.h"
#include "graphics/SharedUIDisplay.h"
#include "graphics/images.h"
#include "main.h"
#include "sleep.h"
#include <Throttle.h>

static constexpr uint16_t TX_HISTORY_KEY_AIR_QUALITY_TELEMETRY = 0x8004;

// Sensors
#include "AirQualityBands.h"
#include "Sensor/AddI2CSensorTemplate.h"
#include "Sensor/PMSA003ISensor.h"
#include "Sensor/SEN5XSensor.h"
#include "Sensor/SEN6XSensor.h"
#if __has_include(<SensirionI2cScd4x.h>)
#include "Sensor/SCD4XSensor.h"
#endif
#if __has_include(<SensirionI2cSfa3x.h>)
#include "Sensor/SFA30Sensor.h"
#endif
#if __has_include(<SensirionI2cScd30.h>)
#include "Sensor/SCD30Sensor.h"
#endif
#if __has_include(<Seeed_HM330X.h>)
#include "Sensor/HM330XSensor.h"
#endif
#if __has_include(<SensirionI2CSgp40.h>)
#include "Sensor/SGP40Sensor.h"
#endif
#if ARCH_PORTDUINO
#include "Sensor/CommandSensor.h"
#endif

void AirQualityTelemetryModule::i2cScanFinished(ScanI2C *i2cScanner)
{
    if (!moduleConfig.telemetry.air_quality_enabled && !AIR_QUALITY_TELEMETRY_MODULE_ENABLE) {
        return;
    }

    LOG_INFO("Air Quality Telemetry adding I2C devices");

    /*
        Uncomment the preferences below if you want to use the module
        without having to configure it from the PythonAPI or WebUI.
        Note: this was previously on runOnce, which didn't take effect
        as other modules already had already been initialized (screen)
    */

    // moduleConfig.telemetry.air_quality_enabled = 1;
    // moduleConfig.telemetry.air_quality_screen_enabled = 1;
    // moduleConfig.telemetry.air_quality_interval = 15;

    // Add here supported sensors in the Air Quality module
    // These sensors will be scanned twice, once in the first scan,
    // and secondly in the first run of the module
    if (!supportedSensors.count(PMSA003I_ADDR))
        supportedSensors[PMSA003I_ADDR] = ScanI2C::DeviceType::PMSA003I;
    if (!supportedSensors.count(SEN5X_ADDR))
        supportedSensors[SEN5X_ADDR] = ScanI2C::DeviceType::SEN5X;
    if (!supportedSensors.count(SEN6X_ADDR))
        supportedSensors[SEN6X_ADDR] = ScanI2C::DeviceType::SEN6X;
#if __has_include(<SensirionI2cScd4x.h>)
    if (!supportedSensors.count(SCD4X_ADDR))
        supportedSensors[SCD4X_ADDR] = ScanI2C::DeviceType::SCD4X;
#endif
#if __has_include(<SensirionI2cSfa3x.h>)
    if (!supportedSensors.count(SFA30_ADDR))
        supportedSensors[SFA30_ADDR] = ScanI2C::DeviceType::SFA30;
#endif
#if __has_include(<SensirionI2cScd30.h>)
    if (!supportedSensors.count(SCD30_ADDR))
        supportedSensors[SCD30_ADDR] = ScanI2C::DeviceType::SCD30;
#endif
#if __has_include(<SensirionI2CSgp40.h>)
    if (!supportedSensors.count(SGP40_ADDR))
        supportedSensors[SGP40_ADDR] = ScanI2C::DeviceType::SGP40;
#endif

    if (!firstTime) {
        // Re-scan for late comming sensors
        LOG_INFO("Re-scanning supported sensors");

        for (const auto &[address, type] : supportedSensors) {

            if (!i2cScanner->exists(type)) {
                LOG_INFO("Re-scanning on address 0x%x", address);
                uint8_t array_address[1] = {address};
#if defined(I2C_SDA1) || (defined(NRF52840_XXAA) && (WIRE_INTERFACES_COUNT == 2))
                i2cScanner->scanPort(ScanI2C::I2CPort::WIRE1, array_address, sizeof(array_address));
#endif

#if defined(I2C_SDA)
                i2cScanner->scanPort(ScanI2C::I2CPort::WIRE, array_address, sizeof(array_address));
#elif defined(ARCH_PORTDUINO)
                if (portduino_config.i2cdev != "") {
                    i2cScanner->scanPort(ScanI2C::I2CPort::WIRE, array_address, sizeof(array_address));
                }
#elif HAS_WIRE
                i2cScanner->scanPort(ScanI2C::I2CPort::WIRE, array_address, sizeof(array_address));
#endif
            }
        }
    }

    // order by priority of metrics/values (low top, high bottom)
#if ARCH_PORTDUINO
    // Not an I2C device. Only added on the first scan; added first so it is read last and wins a shared field.
    if (firstTime) {
        auto *commandSensor = new CommandSensor(CommandSensorFields::Message::AirQuality);
        if (commandSensor->initDevice(nullptr, nullptr))
            sensors.push_front(commandSensor);
        else
            delete commandSensor;
    }
#endif
    addSensor<PMSA003ISensor>(i2cScanner, ScanI2C::DeviceType::PMSA003I);
    addSensor<SEN5XSensor>(i2cScanner, ScanI2C::DeviceType::SEN5X);
    addSensor<SEN6XSensor>(i2cScanner, ScanI2C::DeviceType::SEN6X);
#if __has_include(<SensirionI2cScd4x.h>)
    addSensor<SCD4XSensor>(i2cScanner, ScanI2C::DeviceType::SCD4X);
#endif
#if __has_include(<SensirionI2cSfa3x.h>)
    addSensor<SFA30Sensor>(i2cScanner, ScanI2C::DeviceType::SFA30);
#endif
#if __has_include(<SensirionI2cScd30.h>)
    addSensor<SCD30Sensor>(i2cScanner, ScanI2C::DeviceType::SCD30);
#endif
#if __has_include(<Seeed_HM330X.h>)
    addSensor<HM330XSensor>(i2cScanner, ScanI2C::DeviceType::HM330X);
#endif
    // Added last so it is read first and a co-present SEN5x, whose VOC engine has real on-chip
    // RH/T compensation, overwrites pm_voc_idx.
#if __has_include(<SensirionI2CSgp40.h>)
    addSensor<SGP40Sensor>(i2cScanner, ScanI2C::DeviceType::SGP40);
#endif
}

uint32_t AirQualityTelemetryModule::msUntilNextSend()
{
    const uint32_t intervalMs = Default::getConfiguredOrDefaultMsScaled(
        moduleConfig.telemetry.air_quality_interval, default_telemetry_broadcast_interval_secs, numOnlineNodes);
    const uint32_t lastTelemetry =
        transmitHistory ? transmitHistory->getLastSentToMeshMillis(TX_HISTORY_KEY_AIR_QUALITY_TELEMETRY) : 0;
    return lastTelemetry ? Throttle::remainingMs(lastTelemetry, intervalMs) : 0;
}

int32_t AirQualityTelemetryModule::runOnce()
{
    if (sleepOnNextExecution == true) {
        if (shouldDeferDeepSleep())
            return PREFLIGHT_SLEEP_RETRY_MS;
        uint32_t nightyNightMs = Default::getConfiguredOrDefaultMs(moduleConfig.telemetry.air_quality_interval,
                                                                   default_telemetry_broadcast_interval_secs);
        if (!readyForSharedSleep(nightyNightMs, nightyNightMs))
            return PREFLIGHT_SLEEP_RETRY_MS;
        sleepOnNextExecution = false;
        LOG_DEBUG("Sleep %ims until next send", nightyNightMs);
        doDeepSleep(nightyNightMs, true, false);
    }

    uint32_t result = UINT32_MAX;

    if (!(moduleConfig.telemetry.air_quality_enabled || moduleConfig.telemetry.air_quality_screen_enabled ||
          AIR_QUALITY_TELEMETRY_MODULE_ENABLE)) {
        // If this module is not enabled, and the user doesn't want the display screen don't waste any OSThread time on it
        return disable();
    }

    if (firstTime) {
        // This is the first time the OSThread library has called this function, so
        // do some setup
        firstTime = false;

        if (moduleConfig.telemetry.air_quality_enabled) {
            LOG_INFO("Air quality Telemetry: init");

#if !MESHTASTIC_EXCLUDE_I2C
            // Re-scan I2C bus
            auto i2cScanner = std::unique_ptr<ScanI2CTwoWire>(new ScanI2CTwoWire());
            i2cScanFinished(i2cScanner.get());
#endif

            // check if we have at least one sensor
            if (!sensors.empty()) {
                result = DEFAULT_SENSOR_MINIMUM_WAIT_TIME_BETWEEN_READS;
            }
        }

        // it's possible to have this module enabled, only for displaying values on the screen.
        // therefore, we should only enable the sensor loop if measurement is also enabled
        if (result != UINT32_MAX && isPowerSavingSensor())
            registerForSharedSleep();
        return result == UINT32_MAX ? disable() : setStartDelay();
    } else {
        // if we somehow got to a second run of this module with measurement disabled, then just wait forever
        if (!moduleConfig.telemetry.air_quality_enabled && !AIR_QUALITY_TELEMETRY_MODULE_ENABLE) {
            return disable();
        }

        // Tick sensors that run their own sampling cadence, as EnvironmentTelemetry does. A
        // sensor that does not override runOnce() returns INT32_MAX, so this is a no-op for all
        // the others.
        for (TelemetrySensor *sensor : sensors) {
            uint32_t sensorDelay = (uint32_t)sensor->runOnce();
            if (sensorDelay < result)
                result = sensorDelay;
        }

        uint32_t telemetryIntervalMs = Default::getConfiguredOrDefaultMsScaled(
            moduleConfig.telemetry.air_quality_interval, default_telemetry_broadcast_interval_secs, numOnlineNodes);

        uint32_t lastTelemetry =
            transmitHistory ? transmitHistory->getLastSentToMeshMillis(TX_HISTORY_KEY_AIR_QUALITY_TELEMETRY) : 0;

        bool telemetryAllowed =
            airTime->isTxAllowedChannelUtil(config.device.role != meshtastic_Config_DeviceConfig_Role_SENSOR) &&
            airTime->isTxAllowedAirUtil();

        bool phoneAllowed = service->hasToPhoneRoomForTelemetry();

        // Wake up the sensor in either one of these conditions:
        // - We can publish the data on the mesh shortly
        // - Or we can send it to the phone
        // TODO: This will need to be refurbished once we implement separate intervals
        LOG_INFO("Waking sensors");
        for (TelemetrySensor *sensor : sensors) {
            if (!sensor->canSleep()) {
                LOG_DEBUG("%s: no sleep support, skip", sensor->sensorName);
                continue;
            }

            bool telemetryDue = (lastTelemetry == 0) ||
                                !Throttle::isWithinTimespanMs(lastTelemetry - sensor->wakeUpTimeMs(), telemetryIntervalMs);

            bool phoneDue = (lastSentToPhone == 0) ||
                            !Throttle::isWithinTimespanMs(lastSentToPhone - sensor->wakeUpTimeMs(), sendToPhoneIntervalMs);

            bool shouldWake = (telemetryDue && telemetryAllowed) || (phoneDue && phoneAllowed);

            if (!shouldWake) {
                continue;
            }

            if (!sensor->isActive()) {
                LOG_DEBUG("Waking %s", sensor->sensorName);
                if (awakeAheadOfTimeMs == 0)
                    startAirQualityTelemetryCycle = millis();
                awakeAheadOfTimeMs = max(awakeAheadOfTimeMs, sensor->wakeUpTimeMs());
                // TODO multiple sensors with different wake up times collide
                return sensor->wakeUp();
            }

            int32_t pending = sensor->pendingForReadyMs();
            if (pending) {
                LOG_DEBUG("%s pending %dms", sensor->sensorName, pending);
                return pending;
            }
        }

        bool telemetryDue = (lastTelemetry == 0) || !Throttle::isWithinTimespanMs(lastTelemetry, telemetryIntervalMs);
        bool phoneDue = (lastSentToPhone == 0) || !Throttle::isWithinTimespanMs(lastSentToPhone, sendToPhoneIntervalMs);

        if (telemetryDue && telemetryAllowed) {
            if (sendTelemetry()) {
                if (transmitHistory) {
                    transmitHistory->setLastSentToMesh(TX_HISTORY_KEY_AIR_QUALITY_TELEMETRY);
                }
                // Correct the awake time, trimming to 0
                const unsigned long elapsed = millis() - startAirQualityTelemetryCycle;
                awakeAheadOfTimeMs = elapsed >= awakeAheadOfTimeMs ? 0 : awakeAheadOfTimeMs - elapsed;
                // LOG_DEBUG("Time to publish. Correcting ahead of time by: %d", awakeAheadOfTimeMs);
            } else {
                awakeAheadOfTimeMs = 0;
            }
        } else if (phoneDue && phoneAllowed) {
            // Mesh transmission isn't due yet, but we can still update the phone.
            if (sendTelemetry(NODENUM_BROADCAST, true)) {
                lastSentToPhone = Time::skipZero(Time::getMillis());
                // Correct the awake time, trimming to 0
                const unsigned long elapsed = millis() - startAirQualityTelemetryCycle;
                awakeAheadOfTimeMs = elapsed >= awakeAheadOfTimeMs ? 0 : awakeAheadOfTimeMs - elapsed;
                // LOG_DEBUG("Time to publish. Correcting ahead of time by: %d", awakeAheadOfTimeMs);
            } else {
                awakeAheadOfTimeMs = 0;
            }
        } else {
            // if for some reason we end up here after waking up, but not able to send, then reset
            // the counter
            awakeAheadOfTimeMs = 0;
        }

        // Send to sleep sensors that can be to save power
        for (TelemetrySensor *sensor : sensors) {
            LOG_DEBUG("Checking if %s can be sent to sleep", sensor->sensorName);
            if (sensor->isActive() && sensor->canSleep()) {
                if (sensor->wakeUpTimeMs() < (int32_t)telemetryIntervalMs) {
                    LOG_DEBUG("Disabling %s until next period", sensor->sensorName);
                    sensor->sleep();
                } else {
                    LOG_DEBUG("Sensor stays enabled due to warm up period");
                }
            }
        }
    }
    if (sleepOnNextExecution) {
        // Honor the pre-sleep grace period armed in sendTelemetry(): OSThread reschedules with
        // this return value, which would otherwise override setIntervalFromNow() and delay or
        // mistime the pending deep sleep
        return FIVE_SECONDS_MS;
    }

    // Update next interval if we were ahead
    uint32_t correctedIntervalMs = sendToPhoneIntervalMs + awakeAheadOfTimeMs;
    awakeAheadOfTimeMs = 0;
    startAirQualityTelemetryCycle = 0;
    LOG_DEBUG("Corrected interval in ms: %u", correctedIntervalMs);
    return min(correctedIntervalMs, result);
}

bool AirQualityTelemetryModule::wantUIFrame()
{
    return moduleConfig.telemetry.air_quality_screen_enabled;
}

#if HAS_SCREEN
void AirQualityTelemetryModule::drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y)
{
    // === Setup display ===
    display->clear();
    display->setFont(FONT_SMALL);
    display->setTextAlignment(TEXT_ALIGN_LEFT);
    int line = 1;

    // === Set Title
    const char *titleStr = (graphics::currentResolution == graphics::ScreenResolution::High) ? "Air Quality" : "AQ.";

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

    // Same String(float) stack-overflow guard as EnvironmentTelemetry: these are the floats
    // rendered here, and their raw bytes are unvalidated on decode.
    telemetry.variant.air_quality_metrics.form_formaldehyde =
        UnitConversions::displaySafeFloat(telemetry.variant.air_quality_metrics.form_formaldehyde);
    telemetry.variant.air_quality_metrics.pm_voc_idx =
        UnitConversions::displaySafeFloat(telemetry.variant.air_quality_metrics.pm_voc_idx);
    telemetry.variant.air_quality_metrics.pm_nox_idx =
        UnitConversions::displaySafeFloat(telemetry.variant.air_quality_metrics.pm_nox_idx);

    const auto &m = telemetry.variant.air_quality_metrics;

    // === Collect sensor readings as label strings (no icons) ===
    std::vector<String> entries;

    // Units only where there is room: on a 128px screen "PM2.5: 27ug/m3" is wider than a column.
    const bool roomy = graphics::currentResolution == graphics::ScreenResolution::High;
    const String ug = roomy ? "ug/m3" : "";

    if (m.has_pm10_standard)
        entries.push_back("PM1: " + String(m.pm10_standard) + ug);
    if (m.has_pm25_standard)
        entries.push_back("PM2.5: " + String(m.pm25_standard) + ug);
    if (m.has_pm100_standard)
        entries.push_back("PM10: " + String(m.pm100_standard) + ug);
    if (m.has_co2)
        entries.push_back("CO2: " + String(m.co2) + (roomy ? "ppm" : ""));
    if (m.has_form_formaldehyde)
        entries.push_back("HCHO: " + String(m.form_formaldehyde) + (roomy ? "ppb" : ""));
    if (m.has_pm_voc_idx) {
        const uint16_t voc = airquality::indexFromFloat(m.pm_voc_idx);
        String vocStr = "VOC: " + String(voc);
        // Band word only where there is room; 100 is the device's own baseline and is left bare.
        if (graphics::currentResolution == graphics::ScreenResolution::High) {
            if (const char *band = airquality::vocBandLabel(airquality::vocBand(voc))) {
                String withBand = vocStr + " (" + String(band) + ")";
                if (display->getStringWidth(withBand) < SCREEN_WIDTH / 2) // must fit one column
                    vocStr = withBand;
            }
        }
        entries.push_back(vocStr);
    }
    // No band for NOx: its baseline is 1, not 100, and Sensirion publishes nothing to band it with.
    if (m.has_pm_nox_idx)
        entries.push_back("NOx: " + String(airquality::indexFromFloat(m.pm_nox_idx)));

    // Any node that reports often enough earns an AQI, our own included: the NowCast's own
    // data-sufficiency gate decides that. Appended last so existing slots do not reshuffle.
    const int16_t aqi = airquality::aqiFromPm25(pm25History.concentration(getFrom(lastMeasurementPacket), Time::getUptimeSecs()));
    if (aqi != airquality::kAqiUnavailable) {
        String aqiStr = "AQI: " + String(aqi);
        if (graphics::currentResolution == graphics::ScreenResolution::High) {
            String withBand = aqiStr + " (" + String(airquality::aqiBandLabelShort(airquality::aqiBand(aqi))) + ")";
            if (display->getStringWidth(withBand) < SCREEN_WIDTH / 2)
                aqiStr = withBand;
        }
        entries.push_back(aqiStr);
    }

    // The render list is the gate: a field that draws can never report "No Telemetry".
    if (entries.empty()) {
        display->drawString(x, currentY, "No Telemetry");
        return;
    }

    // === First line: Show sender name + time since received (left), and first metric (right) ===
    const char *sender = getSenderShortName(*lastMeasurementPacket);
    uint32_t agoSecs = service->GetTimeSinceMeshPacket(lastMeasurementPacket);
    String agoStr = (agoSecs > 864000) ? "?"
                    : (agoSecs > 3600) ? String(agoSecs / 3600) + "h"
                    : (agoSecs > 60)   ? String(agoSecs / 60) + "m"
                                       : String(agoSecs) + "s";

    String leftStr = String(sender) + " (" + agoStr + ")";
    display->drawString(x, currentY, leftStr); // Left side: who and when

    // === Show first available metric on top-right of first line, if it clears the sender ===
    const int gap = 4;
    if (!entries.empty() && display->getStringWidth(leftStr) + gap + display->getStringWidth(entries.front()) <= SCREEN_WIDTH) {
        String valueStr = entries.front();
        int rightX = SCREEN_WIDTH - display->getStringWidth(valueStr);
        display->drawString(rightX, currentY, valueStr);
        entries.erase(entries.begin()); // Remove from queue
    }

    // === Advance to next line for remaining telemetry entries ===
    currentY += rowHeight;

    // === Draw remaining entries two to a row, or one to a row when a pair would overlap ===
    for (size_t i = 0; i < entries.size();) {
        display->drawString(x, currentY, entries[i]);
        const int rightX = SCREEN_WIDTH / 2;
        if (i + 1 < entries.size() && display->getStringWidth(entries[i]) + gap <= rightX &&
            rightX + display->getStringWidth(entries[i + 1]) <= SCREEN_WIDTH) {
            display->drawString(rightX, currentY, entries[i + 1]);
            i += 2;
        } else {
            i += 1;
        }
        currentY += rowHeight;
    }
    graphics::drawCommonFooter(display, x, y);
}
#endif

bool AirQualityTelemetryModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Telemetry *t)
{
    if (t->which_variant == meshtastic_Telemetry_air_quality_metrics_tag) {
        // A request sets the variant with no fields: it is not a reading, so it must not replace the stored measurement.
        // ProtobufModule zeroes the struct before decoding, so an empty one compares equal to init_zero.
        static const meshtastic_AirQualityMetrics empty = meshtastic_AirQualityMetrics_init_zero;
        if (memcmp(&t->variant.air_quality_metrics, &empty, sizeof(empty)) == 0)
            return false;
#if defined(DEBUG_PORT) && !defined(DEBUG_MUTE)
        const char *sender = getSenderShortName(mp);

        if (t->variant.air_quality_metrics.has_pm10_standard)
            LOG_INFO("(Received from %s): pm10_standard=%i, pm25_standard=%i, "
                     "pm100_standard=%i",
                     sender, t->variant.air_quality_metrics.pm10_standard, t->variant.air_quality_metrics.pm25_standard,
                     t->variant.air_quality_metrics.pm100_standard);

        if (t->variant.air_quality_metrics.has_co2)
            LOG_INFO("CO2=%i, CO2_T=%.2f, CO2_H=%.2f", t->variant.air_quality_metrics.co2,
                     t->variant.air_quality_metrics.co2_temperature, t->variant.air_quality_metrics.co2_humidity);

        if (t->variant.air_quality_metrics.has_form_formaldehyde)
            LOG_INFO("HCHO=%.2f, HCHO_T=%.2f, HCHO_H=%.2f", t->variant.air_quality_metrics.form_formaldehyde,
                     t->variant.air_quality_metrics.form_temperature, t->variant.air_quality_metrics.form_humidity);

        if (t->variant.air_quality_metrics.has_pm_voc_idx || t->variant.air_quality_metrics.has_pm_nox_idx)
            LOG_INFO("VOC=%.0f, NOx=%.0f", t->variant.air_quality_metrics.pm_voc_idx, t->variant.air_quality_metrics.pm_nox_idx);
#endif
        // Bucket by our own uptime, not the sender's clock: concentration() is asked with it, a peer
        // with a bad RTC would otherwise drop its samples into the wrong hours, and a node without a
        // clock (no GPS fix, no phone) still gets an AQI.
        if (t->variant.air_quality_metrics.has_pm25_standard)
            pm25History.add(getFrom(&mp), Time::getUptimeSecs(), (float)t->variant.air_quality_metrics.pm25_standard);

        // release previous packet before occupying a new spot
        if (lastMeasurementPacket != nullptr)
            packetPool.release(lastMeasurementPacket);

        lastMeasurementPacket = packetPool.allocCopy(mp);
    }

    return false; // Let others look at this message also if they want
}

bool AirQualityTelemetryModule::getAirQualityTelemetry(meshtastic_Telemetry *m)
{
    // Note: this is different to the case in EnvironmentTelemetryModule
    // There, if any sensor fails to read - valid = false.
    bool valid = false;
    bool hasSensor = false;
    m->time = getTime();
    m->which_variant = meshtastic_Telemetry_air_quality_metrics_tag;
    m->variant.air_quality_metrics = meshtastic_AirQualityMetrics_init_zero;

    bool sensor_get = false;
    for (TelemetrySensor *sensor : sensors) {
        LOG_DEBUG("Reading %s", sensor->sensorName);
        // Note - this function doesn't get properly called if within a conditional
        sensor_get = sensor->getMetrics(m);
        valid = valid || sensor_get;
        hasSensor = true;
    }

    // Feed the NowCast so the screen can show an AQI. EPA's index is defined on a 24-hour
    // average, and NowCast is its sanctioned real-time surrogate; a single reading is neither.
    if (valid && hasSensor && m->variant.air_quality_metrics.has_pm25_standard)
        pm25History.add(nodeDB->getNodeNum(), Time::getUptimeSecs(), (float)m->variant.air_quality_metrics.pm25_standard);

    return valid && hasSensor;
}

meshtastic_MeshPacket *AirQualityTelemetryModule::allocReply()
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
            LOG_ERROR("Error decoding AirQualityTelemetry module");
            return NULL;
        }
        // Check for a request for air quality metrics
        if (decoded->which_variant == meshtastic_Telemetry_air_quality_metrics_tag) {
            meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
            if (getAirQualityTelemetry(&m)) {
                LOG_INFO("Air quality telemetry reply to request");
                return allocDataProtobuf(m);
            } else {
                return NULL;
            }
        }
    }
    return NULL;
}

bool AirQualityTelemetryModule::sendTelemetry(NodeNum dest, bool phoneOnly)
{
    meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
    m.which_variant = meshtastic_Telemetry_air_quality_metrics_tag;
    m.time = getTime();

    bool validTelemetry = getAirQualityTelemetry(&m);
    if (validTelemetry) {

        bool hasAnyPM =
            m.variant.air_quality_metrics.has_pm10_standard || m.variant.air_quality_metrics.has_pm25_standard ||
            m.variant.air_quality_metrics.has_pm100_standard || m.variant.air_quality_metrics.has_pm10_environmental ||
            m.variant.air_quality_metrics.has_pm25_environmental || m.variant.air_quality_metrics.has_pm100_environmental;

        if (hasAnyPM) {
            LOG_INFO("Send: pm10_standard=%u, pm25_standard=%u, pm100_standard=%u", m.variant.air_quality_metrics.pm10_standard,
                     m.variant.air_quality_metrics.pm25_standard, m.variant.air_quality_metrics.pm100_standard);
            if (m.variant.air_quality_metrics.has_pm10_environmental)
                LOG_INFO("pm10_environmental=%u, pm25_environmental=%u, pm100_environmental=%u",
                         m.variant.air_quality_metrics.pm10_environmental, m.variant.air_quality_metrics.pm25_environmental,
                         m.variant.air_quality_metrics.pm100_environmental);
        }

        bool hasAnyCO2 = m.variant.air_quality_metrics.has_co2 || m.variant.air_quality_metrics.has_co2_temperature ||
                         m.variant.air_quality_metrics.has_co2_humidity;

        if (hasAnyCO2) {
            LOG_INFO("Send: co2=%i, co2_t=%.2f, co2_rh=%.2f", m.variant.air_quality_metrics.co2,
                     m.variant.air_quality_metrics.co2_temperature, m.variant.air_quality_metrics.co2_humidity);
        }

        bool hasAnyHCHO = m.variant.air_quality_metrics.has_form_formaldehyde ||
                          m.variant.air_quality_metrics.has_form_temperature || m.variant.air_quality_metrics.has_form_humidity;

        if (hasAnyHCHO) {
            LOG_INFO("Send: hcho=%.2f, hcho_t=%.2f, hcho_rh=%.2f", m.variant.air_quality_metrics.form_formaldehyde,
                     m.variant.air_quality_metrics.form_temperature, m.variant.air_quality_metrics.form_humidity);
        }

        bool hasAnyGasIdx = m.variant.air_quality_metrics.has_pm_voc_idx || m.variant.air_quality_metrics.has_pm_nox_idx;

        if (hasAnyGasIdx) {
            LOG_INFO("Send: voc_idx=%.0f, nox_idx=%.0f", m.variant.air_quality_metrics.pm_voc_idx,
                     m.variant.air_quality_metrics.pm_nox_idx);
        }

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

            // release previous packet before occupying a new spot
            if (lastMeasurementPacket != nullptr)
                packetPool.release(lastMeasurementPacket);

            lastMeasurementPacket = packetPool.allocCopy(*p);
            if (phoneOnly) {
                LOG_INFO("Sending packet to phone");
                service->sendToPhone(p);
            } else {
                LOG_INFO("Sending packet to mesh");
                service->sendToMesh(p, RX_SRC_LOCAL, true);

                if (isPowerSavingSensor()) {
                    meshtastic_ClientNotification *notification = clientNotificationPool.allocZeroed();
                    if (notification) {
                        notification->level = meshtastic_LogRecord_Level_INFO;
                        notification->type = meshtastic_ClientNotification_NotificationType_TELEMETRY_SENT_SLEEPING;
                        notification->time = getValidTime(RTCQualityFromNet);
                        sprintf(notification->message, "Sending telemetry and sleeping for %us interval in a moment",
                                Default::getConfiguredOrDefaultMs(moduleConfig.telemetry.air_quality_interval,
                                                                  default_telemetry_broadcast_interval_secs) /
                                    1000U);
                        service->sendClientNotification(notification);
                    }
                }
            }
        }
    }

    // Arm the pre-sleep sequence even when no valid reading was available this cycle: a
    // power-saving SENSOR node must still return to deep sleep, otherwise it stays awake
    // until the next telemetry interval and drains its battery
    if (!phoneOnly && isPowerSavingSensor()) {
        if (!validTelemetry)
            LOG_WARN("AQ telemetry unavailable, sleep without send");
        sleepOnNextExecution = true;
        preflightSleepDeferrals = 0;
        LOG_DEBUG("Start next execution in 5s, then sleep");
        setIntervalFromNow(FIVE_SECONDS_MS);
    }
    return validTelemetry;
}

AdminMessageHandleResult AirQualityTelemetryModule::handleAdminMessageForModule(const meshtastic_MeshPacket &mp,
                                                                                meshtastic_AdminMessage *request,
                                                                                meshtastic_AdminMessage *response)
{
    AdminMessageHandleResult result = AdminMessageHandleResult::NOT_HANDLED;

    for (TelemetrySensor *sensor : sensors) {
        result = sensor->handleAdminMessage(mp, request, response);
        if (result != AdminMessageHandleResult::NOT_HANDLED)
            return result;
    }

    return result;
}

#endif
