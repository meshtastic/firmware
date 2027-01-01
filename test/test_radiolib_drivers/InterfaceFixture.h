#pragma once

// What the tests that run a whole radio interface (not just its RadioLib driver) share: a HAL the interface accepts, and
// a LoRa config init() can use.
//
// The transmit power tests in *_interface_tests.h use it. config.lora.tx_power has no lower bound and limitPower() leaves
// the minimum to the driver, but RadioLib refuses a power below the chip's minimum (-13, INVALID_OUTPUT_POWER). That
// failed init(), so the node had no radio until tx_power was changed over BLE or serial. Each driver must raise the
// request on both paths to the chip: begin() in init(), and setOutputPower() in reconfigure(). limitPower() recomputes
// the power on each, and reconfigure() falls back to begin() when a setter fails, so its tests also check that no
// begin() ran.

#include "RecordingHal.h"
#include "mesh/MeshRadio.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioLibInterface.h"
#include "platform/portduino/PortduinoGlue.h"
#include "support/MockMeshService.h"

// A LockingArduinoHal, as the interface requires, that forwards everything to the suite's RecordingHal.
// spiBeginTransaction() skips the base class, which takes spiLock: nothing here shares the bus.
class RecordingLockingHal : public LockingArduinoHal
{
  public:
    explicit RecordingLockingHal(RecordingHal &rec) : LockingArduinoHal(SPI, SPISettings()), rec(rec) {}

    void init() override {}
    void term() override {}
    void pinMode(uint32_t pin, uint32_t mode) override { rec.pinMode(pin, mode); }
    void digitalWrite(uint32_t pin, uint32_t value) override { rec.digitalWrite(pin, value); }
    uint32_t digitalRead(uint32_t pin) override { return rec.digitalRead(pin); }
    void attachInterrupt(uint32_t num, void (*cb)(void), uint32_t mode) override { rec.attachInterrupt(num, cb, mode); }
    void detachInterrupt(uint32_t num) override { rec.detachInterrupt(num); }
    void delay(RadioLibTime_t ms) override { rec.delay(ms); }
    void delayMicroseconds(RadioLibTime_t us) override { rec.delayMicroseconds(us); }
    RadioLibTime_t millis() override { return rec.millis(); }
    RadioLibTime_t micros() override { return rec.micros(); }
    long pulseIn(uint32_t pin, uint32_t state, RadioLibTime_t timeout) override { return rec.pulseIn(pin, state, timeout); }
    void spiBegin() override {}
    void spiBeginTransaction() override {}
    void spiTransfer(uint8_t *out, size_t len, uint8_t *in) override { rec.spiTransfer(out, len, in); }
    void spiEndTransaction() override {}
    void spiEnd() override {}
    void yield() override {}
    uint32_t pinToInterrupt(uint32_t pin) override { return pin; }

  private:
    RecordingHal &rec;
};

// A preset config, since a zeroed one has spreading factor 0 and fails init() whatever the power. Sets everything the power
// depends on, as a failed assertion skips any restore. The service outlives the interfaces, whose init() observes it.
static void useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode region, int8_t txPower)
{
    static MockMeshService mockService;
    service = &mockService;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = region;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.tx_power = txPower;
    devicestate.owner.is_licensed = false;
    portduino_config.num_pa_points = 1;
    memset(portduino_config.tx_gain_lora, 0, sizeof(portduino_config.tx_gain_lora));
    initRegion();
}
