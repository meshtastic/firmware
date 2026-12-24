#include "variant.h"
#include "Arduino.h"
#include "Wire.h"
#include <driver/i2c_master.h>
#include <esp32-hal-periman.h>

#ifdef HAS_STC8_BATTERY
namespace
{
i2c_master_bus_handle_t stc8BusHandle = nullptr;
i2c_master_dev_handle_t stc8DevHandle = nullptr;

bool ensureStc8I2c()
{
    if (stc8DevHandle != nullptr) {
        return true;
    }

    if (i2c_master_get_bus_handle(I2C_NUM_0, &stc8BusHandle) != ESP_OK) {
        i2c_master_bus_config_t busConfig = {};
        busConfig.i2c_port = I2C_NUM_0;
        busConfig.sda_io_num = static_cast<gpio_num_t>(I2C_SDA);
        busConfig.scl_io_num = static_cast<gpio_num_t>(I2C_SCL);
        busConfig.clk_source = I2C_CLK_SRC_DEFAULT;
        busConfig.glitch_ignore_cnt = 7;
        busConfig.flags.enable_internal_pullup = true;
        if (i2c_new_master_bus(&busConfig, &stc8BusHandle) != ESP_OK) {
            stc8BusHandle = nullptr;
            return false;
        }
    }

    i2c_device_config_t devConfig = {};
    devConfig.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    devConfig.device_address = STC8_I2C_SLAVE_DEV_ADDR;
    devConfig.scl_speed_hz = 400000;
    if (i2c_master_bus_add_device(stc8BusHandle, &devConfig, &stc8DevHandle) != ESP_OK) {
        stc8DevHandle = nullptr;
        return false;
    }
    return true;
}

bool stc8ReadWrite(const uint8_t *writeData, size_t writeSize, uint8_t *readData, size_t readSize)
{
    if (!ensureStc8I2c()) {
        return false;
    }

    esp_err_t err = i2c_master_transmit_receive(stc8DevHandle, writeData, writeSize, readData, readSize, 100);
    if (err == ESP_OK) {
        return true;
    }

    i2c_master_bus_reset(stc8BusHandle);
    err = i2c_master_transmit_receive(stc8DevHandle, writeData, writeSize, readData, readSize, 100);
    return err == ESP_OK;
}
} // namespace
#endif

#ifdef CROWPANEL_ADV_P4_50
void stc8_gpio_set_level(int gpio, unsigned char level)
{
    if (!ensureStc8I2c()) {
        return;
    }
    uint8_t payload[2] = {static_cast<uint8_t>(STC8_REG_ADDR_SET_GPIO + gpio), level};
    i2c_master_transmit(stc8DevHandle, payload, sizeof(payload), 100);
}
#endif

#ifdef HAS_STC8_BATTERY
bool stc8_battery_info_get(Stc8BatteryInfo *info)
{
    if (!info)
        return false;

    uint8_t raw[11];
    for (size_t i = 0; i < 11; i++) {
        uint8_t reg = STC8_REG_ADDR_BATTERY + i;
        if (!stc8ReadWrite(&reg, 1, &raw[i], 1)) {
            return false;
        }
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

void variant_shutdown()
{
    pinMode(PIN_GPS_EN, OUTPUT);
    digitalWrite(PIN_GPS_EN, !GPS_EN_ACTIVE);
}