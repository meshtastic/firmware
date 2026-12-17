#include "variant.h"
#include "Arduino.h"
#include "Wire.h"
#include <esp32-hal-periman.h>

#ifdef CROWPANEL_ADV_P4_50
void stc8_gpio_set_level(int gpio, unsigned char level)
{
    Wire.beginTransmission(STC8_I2C_SLAVE_DEV_ADDR);
    Wire.write(STC8_REG_ADDR_SET_GPIO + gpio);
    Wire.write(level);
    Wire.endTransmission();
}
#endif

#ifdef HAS_STC8_BATTERY
bool stc8_battery_info_get(Stc8BatteryInfo *info)
{
    if (!info)
        return false;

    // Probe presence with a standard STOP transaction before using repeated-start
    Wire.beginTransmission(STC8_I2C_SLAVE_DEV_ADDR);
    if (Wire.endTransmission(true) != 0) {
        return false;
    }

    uint8_t raw[11];
    for (size_t i = 0; i < 11; i++) {
        Wire.beginTransmission(STC8_I2C_SLAVE_DEV_ADDR);
        Wire.write(STC8_REG_ADDR_BATTERY + i);
        if (Wire.endTransmission(false) != 0 || Wire.requestFrom((int)STC8_I2C_SLAVE_DEV_ADDR, 1) != 1) {
            // Reset nonStop/bus state if repeated-start fails mid-transfer
            Wire.beginTransmission(STC8_I2C_SLAVE_DEV_ADDR);
            Wire.endTransmission(true);
            return false;
        }
        raw[i] = Wire.read();
    }
    info->adc_voltage = (uint32_t)raw[0] | ((uint32_t)raw[1] << 8) | ((uint32_t)raw[2] << 16) | ((uint32_t)raw[3] << 24);
    info->bat_voltage = (uint32_t)raw[4] | ((uint32_t)raw[5] << 8) | ((uint32_t)raw[6] << 16) | ((uint32_t)raw[7] << 24);
    info->bat_level = raw[8];
    info->bat_state = raw[9];
    info->led_state = raw[10];
    return true;
}
#endif

void earlyInitVariant()
{
#if defined(CONFIG_IDF_TARGET_ESP32P4)
#if defined(CROWPANEL_ADV_P4_50) || defined(CROWPANEL_ADV_P4_V1_0)
    // Short-circuit setLDOPower() only on P4-50 and V1.0 where VDD_IO_5 is hardwired to 3V3
    if (perimanPinIsValid(BOARD_SDMMC_POWER_PIN)) {
        pinMode(BOARD_SDMMC_POWER_PIN, OUTPUT);
        digitalWrite(BOARD_SDMMC_POWER_PIN, BOARD_SDMMC_POWER_ON_LEVEL);

        if (perimanGetPinBusType(BOARD_SDMMC_POWER_PIN) != ESP32_BUS_TYPE_MAX &&
            perimanGetPinBusExtraType(BOARD_SDMMC_POWER_PIN) == nullptr) {
            perimanSetPinBusExtraType(BOARD_SDMMC_POWER_PIN, "");
        }
        perimanSetPinBusExtraType(BOARD_SDMMC_POWER_PIN, "SDMMC POWER");
    }
#else
    // V1.1 / V1.2 / V1.3: VDD_IO_5 (GPIO 39-48) is powered by internal LDO_VO4 (channel 4).
    // Power it at 3.3 V before Wire.begin(45, 46) probes the STC8 (0x2F) and GT911 (0x5D).
    static esp_ldo_channel_handle_t ldo_vo4_handle = nullptr;
    if (!ldo_vo4_handle) {
        esp_ldo_channel_config_t ldo_cfg = {
            .chan_id = BOARD_SDMMC_POWER_CHANNEL, // 4 -> LDO_VO4
            .voltage_mv = 3300,
        };
        esp_ldo_acquire_channel(&ldo_cfg, &ldo_vo4_handle);
    }
    delay(50); // wait until STC8 IO expander is up
#endif
#endif
#ifdef AUDIO_AMP_CTRL
    pinMode(AUDIO_AMP_CTRL, OUTPUT);
    digitalWrite(AUDIO_AMP_CTRL, AUDIO_POWER_DISABLE);
#endif
}
