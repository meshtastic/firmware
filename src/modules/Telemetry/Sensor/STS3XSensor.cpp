#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "STS3XSensor.h"
#include "TelemetrySensor.h"
#include "detect/STS3XDetection.h"
#include <Wire.h>

STS3XSensor::STS3XSensor() : TelemetrySensor(meshtastic_TelemetrySensorType_STS3X, "STS3X") {}

bool STS3XSensor::initDevice(TwoWire *bus, ScanI2C::FoundDevice *dev)
{
    LOG_INFO("Init sensor: %s", sensorName);
    _bus = bus;
    _address = dev->address.address;
    status = 1; // the scan only reports an STS3x whose status reply carried a valid CRC

    initI2CSensor();
    return status;
}

// Single shot, high repeatability, without clock stretching (datasheet 4.3): 0x2400, done within 15.5 ms
bool STS3XSensor::getMetrics(meshtastic_Telemetry *measurement)
{
    _bus->beginTransmission(_address);
    _bus->write((uint8_t)0x24);
    _bus->write((uint8_t)0x00);
    if (_bus->endTransmission() != 0) {
        LOG_ERROR("%s: measurement command not acknowledged", sensorName);
        return false;
    }
    delay(16);
    if (_bus->requestFrom((uint8_t)_address, (uint8_t)3) != 3) {
        LOG_ERROR("%s: short read", sensorName);
        return false;
    }
    const uint8_t msb = _bus->read();
    const uint8_t lsb = _bus->read();
    const uint8_t crc = _bus->read();
    if (sensirionCrc8(msb, lsb) != crc) {
        LOG_ERROR("%s: CRC mismatch", sensorName);
        return false;
    }

    measurement->variant.environment_metrics.has_temperature = true;
    measurement->variant.environment_metrics.temperature = sts3xTemperatureC(((uint16_t)msb << 8) | lsb);
    LOG_INFO("%s: Got: temp:%fdegC", sensorName, measurement->variant.environment_metrics.temperature);
    return true;
}

#endif
