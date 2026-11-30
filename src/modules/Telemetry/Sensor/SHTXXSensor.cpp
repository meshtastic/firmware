#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && __has_include(<SHTSensor.h>)

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "SHTXXSensor.h"
#include "TelemetrySensor.h"
#include "detect/STS3XDetection.h"
#include <SHTSensor.h>

SHTXXSensor::SHTXXSensor() : TelemetrySensor(meshtastic_TelemetrySensorType_SHTXX, "SHTXX") {}

void SHTXXSensor::getSensorVariant(SHTSensor::SHTSensorType sensorType)
{
    switch (sensorType) {
    case SHTSensor::SHTSensorType::SHT2X:
        sensorVariant = "SHT2x";
        break;

    case SHTSensor::SHTSensorType::SHT3X:
    case SHTSensor::SHTSensorType::SHT85:
        sensorVariant = "SHT3x/SHT85";
        break;

    case SHTSensor::SHTSensorType::SHT3X_ALT:
        sensorVariant = "SHT3x";
        break;

    case SHTSensor::SHTSensorType::SHTW1:
    case SHTSensor::SHTSensorType::SHTW2:
    case SHTSensor::SHTSensorType::SHTC1:
    case SHTSensor::SHTSensorType::SHTC3:
        sensorVariant = "SHTC1/SHTC3/SHTW1/SHTW2";
        break;

    case SHTSensor::SHTSensorType::SHT4X:
        sensorVariant = "SHT4x";
        break;

    default:
        sensorVariant = "Unknown";
        break;
    }
}

/**
 * Initialise the SHTxx sensor found by the I2C scan. A SHTC3 at 0x70 is sent the wakeup command first,
 * since it may have been left asleep by older firmware.
 * @return true if the sensor was initialised
 */
bool SHTXXSensor::initDevice(TwoWire *bus, ScanI2C::FoundDevice *dev)
{
    LOG_INFO("Init sensor: %s", sensorName);

    _bus = bus;
    _address = dev->address.address;

    // SHTC3 may be asleep (left so by older firmware) and arduino-sht never wakes it; send wakeup 0x3517 before init
    if (_address == SHTC3_ADDR) {
        _bus->beginTransmission(_address);
        _bus->write((uint8_t)0x35);
        _bus->write((uint8_t)0x17);
        _bus->endTransmission();
        delay(1);
    }

    if (_address == STS3X_ADDR || _address == STS3X_ADDR_ALT) {
        sts3x = true;
        sensorVariant = "STS3x";
        status = 1;
        LOG_INFO("%s Sensor detected: %s on 0x%x", sensorName, sensorVariant, _address);
    } else if (sht.init(*_bus)) {
        LOG_INFO("%s init success", sensorName);
        getSensorVariant(sht.mSensorType);
        LOG_INFO("%s Sensor detected: %s on 0x%x", sensorName, sensorVariant, _address);
        status = 1;
    } else {
        LOG_ERROR("%s init failed", sensorName);
    }

    initI2CSensor();
    return status;
}

/**
 * Accuracy setting of measurement.
 * Not all sensors support changing the sampling accuracy (only SHT3X and SHT4X)
 * SHTAccuracy:
 * - SHT_ACCURACY_HIGH: Highest repeatability at the cost of slower measurement
 * - SHT_ACCURACY_MEDIUM: Balanced repeatability and speed of measurement
 * - SHT_ACCURACY_LOW: Fastest measurement but lowest repeatability
 */
bool SHTXXSensor::setAccuracy(SHTSensor::SHTAccuracy newAccuracy)
{
    if (sts3x) {
        accuracy = newAccuracy;
        return true;
    }
    // Only SHT3X-family (including alternates) and SHT4X support changing accuracy
    if (sht.mSensorType != SHTSensor::SHTSensorType::SHT3X && sht.mSensorType != SHTSensor::SHTSensorType::SHT3X_ALT &&
        sht.mSensorType != SHTSensor::SHTSensorType::SHT85 && sht.mSensorType != SHTSensor::SHTSensorType::SHT4X) {
        LOG_WARN("%s doesn't support accuracy setting", sensorVariant);
        return false;
    }
    LOG_INFO("%s: setting new accuracy setting", sensorVariant);
    accuracy = newAccuracy;
    return sht.setAccuracy(accuracy);
}

// Single shot without clock stretching (datasheet 4.3); the longest, high repeatability, takes up to 15.5 ms
bool SHTXXSensor::readSts3x(float &temperature)
{
    const uint8_t repeatability = accuracy == SHTSensor::SHT_ACCURACY_LOW      ? 0x16
                                  : accuracy == SHTSensor::SHT_ACCURACY_MEDIUM ? 0x0B
                                                                               : 0x00;
    _bus->beginTransmission(_address);
    _bus->write((uint8_t)0x24);
    _bus->write(repeatability);
    if (_bus->endTransmission() != 0)
        return false;
    delay(16);
    if (_bus->requestFrom((uint8_t)_address, (uint8_t)3) != 3)
        return false;
    const uint8_t msb = _bus->read();
    const uint8_t lsb = _bus->read();
    const uint8_t crc = _bus->read();
    if (sensirionCrc8(msb, lsb) != crc)
        return false;
    temperature = sts3xTemperatureC(((uint16_t)msb << 8) | lsb);
    return true;
}

bool SHTXXSensor::getMetrics(meshtastic_Telemetry *measurement)
{
    if (sts3x) {
        float temperature;
        if (!readSts3x(temperature)) {
            LOG_ERROR("%s (%s): read sample failed", sensorName, sensorVariant);
            return false;
        }
        measurement->variant.environment_metrics.has_temperature = true;
        measurement->variant.environment_metrics.temperature = temperature;
        LOG_INFO("%s (%s): Got: temp:%fdegC", sensorName, sensorVariant, temperature);
        return true;
    }
    if (sht.readSample()) {
        measurement->variant.environment_metrics.has_temperature = true;
        measurement->variant.environment_metrics.has_relative_humidity = true;
        measurement->variant.environment_metrics.temperature = sht.getTemperature();
        measurement->variant.environment_metrics.relative_humidity = sht.getHumidity();

        LOG_INFO("%s (%s): Got: temp:%fdegC, hum:%f%%rh", sensorName, sensorVariant,
                 measurement->variant.environment_metrics.temperature,
                 measurement->variant.environment_metrics.relative_humidity);

        return true;
    } else {
        LOG_ERROR("%s (%s): read sample failed", sensorName, sensorVariant);
        return false;
    }
}

AdminMessageHandleResult SHTXXSensor::handleAdminMessage(const meshtastic_MeshPacket &mp, meshtastic_AdminMessage *request,
                                                         meshtastic_AdminMessage *response)
{
    AdminMessageHandleResult result;
    result = AdminMessageHandleResult::NOT_HANDLED;

    switch (request->which_payload_variant) {
    case meshtastic_AdminMessage_sensor_config_tag:
        if (!request->sensor_config.has_shtxx_config) {
            result = AdminMessageHandleResult::NOT_HANDLED;
            break;
        }

        // Check for sensor accuracy setting
        if (request->sensor_config.shtxx_config.has_set_accuracy) {
            SHTSensor::SHTAccuracy newAccuracy;
            if (request->sensor_config.shtxx_config.set_accuracy == 0) {
                newAccuracy = SHTSensor::SHT_ACCURACY_LOW;
            } else if (request->sensor_config.shtxx_config.set_accuracy == 1) {
                newAccuracy = SHTSensor::SHT_ACCURACY_MEDIUM;
            } else if (request->sensor_config.shtxx_config.set_accuracy == 2) {
                newAccuracy = SHTSensor::SHT_ACCURACY_HIGH;
            } else {
                LOG_ERROR("%s: incorrect accuracy setting", sensorName);
                result = AdminMessageHandleResult::HANDLED;
                break;
            }
            this->setAccuracy(newAccuracy);
        }

        // The sensor loop stops at the first handler, so an STS3x passes it on to an SHTxx behind it on the bus
        result = sts3x ? AdminMessageHandleResult::NOT_HANDLED : AdminMessageHandleResult::HANDLED;
        break;

    default:
        result = AdminMessageHandleResult::NOT_HANDLED;
    }

    return result;
}

#endif