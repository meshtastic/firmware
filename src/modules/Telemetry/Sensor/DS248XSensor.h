#include "configuration.h"

#include <stdint.h>

// Adafruit_DS248x keeps one search state for the whole chip, so every new channel or retry must start it cleanly.
template <typename OneWireDriver> bool resetAndSearchOneWire(OneWireDriver &driver, uint8_t *rom)
{
    if (!driver.OneWireSearchReset()) {
        return false;
    }
    return driver.OneWireSearch(rom);
}

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && __has_include(<Adafruit_DS248x.h>)

#include "../detect/ReClockI2C.h"
#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "TelemetrySensor.h"
#include <Adafruit_DS248x.h>

#ifndef DS248X_I2C_CLOCK_SPEED
// Max speed 400kHz, but on a bus shared with 100kHz sensors the chip and its probes are often not found after the change
#define DS248X_I2C_CLOCK_SPEED 100000
#endif

#ifndef DS18B20_CMD_SKIP_ROM
#define DS18B20_CMD_SKIP_ROM 0xCC
#endif

#ifndef DS18B20_CMD_CONVERT_T
#define DS18B20_CMD_CONVERT_T 0x44
#endif

#ifndef DS18B20_CMD_READ_SCRATCHPAD
#define DS18B20_CMD_READ_SCRATCHPAD 0xBE
#endif

#ifndef DS18B20_FAMILY_CODE
#define DS18B20_FAMILY_CODE 0x28
#endif

#ifndef DS18B20_CMD_MATCH_ROM
#define DS18B20_CMD_MATCH_ROM 0x55
#endif

#ifndef DS248X_CMD_CHANNEL_SELECT
#define DS248X_CMD_CHANNEL_SELECT 0xC3
#endif

#ifndef DS248X_REG_CHANNEL
#define DS248X_REG_CHANNEL 0xD2
#endif

#ifndef DS248X_CH0
#define DS248X_CH0 0xF0
#endif

// Returned by readTemperatureROM when the transaction fails or the scratchpad CRC mismatches
#ifndef DS248X_INVALID_TEMPERATURE
#define DS248X_INVALID_TEMPERATURE -1000.0f
#endif

typedef enum { DS248X_UNKNOWN = 0, DS248X_DS2484, DS248X_DS2482_800 } ds248x_variant_t;

struct _DS248XData {
    uint8_t rom[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    float temperature;
};

struct _DS2482800Data {
    _DS248XData ds248xData[8];
};

class DS248XSensor : public TelemetrySensor
{
  private:
    Adafruit_DS248x ds248x;
    ds248x_variant_t _variant = DS248X_UNKNOWN;
    _DS248XData ds248xData{};
    _DS2482800Data ds2482800Data{};
    uint8_t mainTemperatureChannel = 0;
#ifdef DS248X_I2C_CLOCK_SPEED
    ReClockI2C reClockI2C;
#endif
    void printROM(const uint8_t *rom);
    bool searchROM(uint8_t *rom);
    bool isValidROM(const uint8_t *rom);
    float readTemperatureROM(const uint8_t *rom);
    bool readTemperatureChannel(uint8_t channel);
    void setMainTemperature(uint8_t channel);

  public:
    DS248XSensor();
    ds248x_variant_t detectVariant();
    virtual bool getMetrics(meshtastic_Telemetry *measurement) override;
    virtual bool initDevice(TwoWire *bus, ScanI2C::FoundDevice *dev) override;

    AdminMessageHandleResult handleAdminMessage(const meshtastic_MeshPacket &mp, meshtastic_AdminMessage *request,
                                                meshtastic_AdminMessage *response) override;
};

#endif