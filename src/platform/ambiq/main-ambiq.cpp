#include "configuration.h"

#include "am_mcu_apollo.h"
#include "main.h"
#include "soc/soc.h"
#include <Arduino.h>
#include <unistd.h> // getentropy()

// The chip ID, laid out as the BLE address that the core's HCI transport sets: CHIPID1 as the low four bytes, bits 8
// to 23 of CHIPID0 above. The node number is then CHIPID1.
void getMacAddr(uint8_t *dmac)
{
    uint32_t id[2];
    soc_chip_id(id);
    dmac[0] = id[0] >> 16;
    dmac[1] = id[0] >> 8;
    dmac[2] = id[1] >> 24;
    dmac[3] = id[1] >> 16;
    dmac[4] = id[1] >> 8;
    dmac[5] = id[1];
}

bool getBluetoothAddr(uint8_t *addr)
{
#if HAS_BLUETOOTH && !MESHTASTIC_EXCLUDE_BLUETOOTH
    getMacAddr(addr);
    return true;
#else
    return false;
#endif
}

bool getDeviceId(uint8_t *deviceId)
{
    uint32_t id[2];
    soc_chip_id(id);
    memcpy(deviceId, id, sizeof(id));
    return true;
}

#if MESHTASTIC_EXCLUDE_BLUETOOTH
void setBluetoothEnable(bool enable) {}
void updateBatteryLevel(uint8_t level) {}
void clearBonds() {}
#endif

// No sound yet: a buzzer GPIO in the config stays silent until the core has tone()
void tone(uint8_t pin, unsigned int frequency, unsigned long duration) {}
void noTone(uint8_t pin) {}

void ambiqSetup()
{
    uint32_t seed;
    if (getentropy(&seed, sizeof(seed)) == 0)
        randomSeed(seed);
}

// RAK's bootloader waits for an upload, as after AT+BOOT
void enterDfuMode()
{
    Serial.flush();
    soc_enter_bootloader();
}

// All peripherals off, then a restart after the time, like the wake from System OFF on nRF52. portMAX_DELAY sleeps
// until a reset; there is no wake by button yet (the RAK19003 has none).
void cpuDeepSleep(uint32_t msecToWake)
{
    Serial.flush();
    soc_power_off(msecToWake);
}
