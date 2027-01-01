#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR || !MESHTASTIC_EXCLUDE_AIR_QUALITY_SENSOR

#include "TelemetrySensor.h"
#include "detect/ScanI2C.h"
#include "detect/ScanI2CTwoWire.h"
#include <Wire.h>
#include <forward_list>

static std::forward_list<TelemetrySensor *> sensors;

// True when a sensor of this type should be constructed: found on the bus and not already added (or not an I2C device)
static bool shouldAddSensor(const ScanI2C *i2cScanner, ScanI2C::DeviceType type, ScanI2C::FoundDevice &dev)
{
    dev = i2cScanner->find(type);
    if (dev.type != ScanI2C::DeviceType::NONE) {
        for (const TelemetrySensor *_sensor : sensors) {
            if ((_sensor->_address == dev.address.address) && (_sensor->_port == dev.address.port)) {
                return false;
            }
        }
    }
    return dev.type != ScanI2C::DeviceType::NONE || type == ScanI2C::DeviceType::NONE;
}

// Initialise a constructed sensor on its bus and keep it, or delete it. Shared by every sensor type
static void initAndAddSensor(TelemetrySensor *sensor, ScanI2C::FoundDevice &dev)
{
#if WIRE_INTERFACES_COUNT > 1
    TwoWire *bus = ScanI2CTwoWire::fetchI2CBus(dev.address);
    if (dev.address.port != ScanI2C::I2CPort::WIRE1 && sensor->onlyWire1()) {
        // This sensor only works on Wire (Wire1 is not supported)
        delete sensor;
        return;
    }
#else
    TwoWire *bus = &Wire;
#endif
    if (sensor->initDevice(bus, &dev)) {
        sensors.push_front(sensor);
        return;
    }
    // destroy sensor
    delete sensor;
}

template <typename T> void addSensor(const ScanI2C *i2cScanner, ScanI2C::DeviceType type)
{
    ScanI2C::FoundDevice dev;
    if (shouldAddSensor(i2cScanner, type, dev))
        initAndAddSensor(new T(), dev);
}
#endif