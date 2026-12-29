#include "configuration.h"

#include "MAX31865Sensor.h"

#ifdef HAS_MAX31865

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "TelemetrySensor.h"
#include <Adafruit_MAX31865.h>

#ifdef PORTDUINO_LINUX_HARDWARE
#include "PeripheralConfig.h"

MAX31865Sensor::MAX31865Sensor()
    : TelemetrySensor(meshtastic_TelemetrySensorType_MAX31865, "MAX31865"), spi(peripheralSpidev("MAX31865")), max31865(-1, &spi),
      wires(peripheralInt("MAX31865", "Wires", 4))
{
}

bool MAX31865Sensor::spiFailed()
{
    return spi.takeError();
}
#else
static_assert(MAX31865_WIRES >= 2 && MAX31865_WIRES <= 4, "MAX31865_WIRES must be 2, 3 or 4");

MAX31865Sensor::MAX31865Sensor()
    : TelemetrySensor(meshtastic_TelemetrySensorType_MAX31865, "MAX31865"), max31865(MAX31865_CS, &MAX31865_SPI),
      wires(MAX31865_WIRES)
{
}

bool MAX31865Sensor::spiFailed()
{
    return false;
}
#endif

// SPI has no address to scan, so write a pattern into the fault threshold registers and read it back.
// An empty bus reads back all zeros or all ones.
bool MAX31865Sensor::probe()
{
    max31865.setThresholds(0x1234, 0x5678);
    bool found = max31865.getLowerThreshold() == 0x1234 && max31865.getUpperThreshold() == 0x5678;
    max31865.setThresholds(0, 0xFFFF);
    return found;
}

bool MAX31865Sensor::initDevice(TwoWire *bus, ScanI2C::FoundDevice *dev)
{
    LOG_INFO("Init sensor: %s", sensorName);
    const max31865_numwires_t mode = wires == 2 ? MAX31865_2WIRE : wires == 3 ? MAX31865_3WIRE : MAX31865_4WIRE;
#ifdef PORTDUINO_LINUX_HARDWARE
    spi.begin();
    if (!spi.isOpen())
        return false;
#endif
    max31865.begin(mode); // always returns true
    status = probe() && !spiFailed();
    if (status) {
        LOG_INFO("Opened %s sensor on SPI, %d-wire", sensorName, wires);
    } else {
        LOG_DEBUG("%s not found on SPI", sensorName);
    }
    initialized = true;
    return status;
}

bool MAX31865Sensor::getMetrics(meshtastic_Telemetry *measurement)
{
    LOG_DEBUG("MAX31865 getMetrics");
    spiFailed();
    uint16_t rtd = max31865.readRTD();
    uint8_t fault = max31865.readFault(MAX31865_FAULT_AUTO);
    max31865.enableBias(false); // the fault detection cycle leaves the bias on
    if (spiFailed())
        return false;
    if (fault) {
        LOG_WARN("MAX31865 fault 0x%02x, check the RTD wiring", fault);
        max31865.clearFault();
        return false;
    }

    measurement->variant.environment_metrics.has_one_wire_temperature_ch0 = true;
    measurement->variant.environment_metrics.one_wire_temperature_ch0 =
        max31865.calculateTemperature(rtd, MAX31865_RNOMINAL, MAX31865_RREF);
    return true;
}

#endif
