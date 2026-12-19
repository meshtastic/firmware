#include <cstdint>

#define HAS_WIRE 1
#define I2C_SDA SDA
#define I2C_SCL SCL

#define HAS_I2S
#define DAC_I2S_BCK 22
#define DAC_I2S_WS 21
#define DAC_I2S_DOUT 23
#define DAC_I2S_MCLK 0

#define USE_POWERSAVE
#define WAKE_ON_TOUCH
#define SCREEN_TOUCH_INT 42
#define SLEEP_TIME 180

// The STC8H1Kxx MCU on the I2C bus (Wire1, SDA=45/SCL=46, slave addr 0x2F)
// doubles as the battery monitor on every CrowPanel Advanced P4 board: the
// 5" board and the 7"/9"/10.1" boards (STC8H1K08-36I, U14 on the schematic,
// ADC_VBAT/POWER_CHRG nets). It serves 11 bytes of battery info at sequential
// registers starting at STC8_REG_ADDR_BATTERY (mirrors the Waveshare
// bsp_stc8h1kxx.h Battery_info_t). Confirmed for the larger boards by their
// factory firmware ("stc8 i2c register fail" / "stc8 read battery info fail"
// strings, same bsp_i2c stack).
//
// I2C (not UART) holds on every hardware revision of the 7"/9"/10.1" boards:
// the STC8's TXD/RXD (P3.1/P3.0) only reach factory-programming test pads
// P75/P76 (via R118/R119), never the P4. On V1.0/V1.1 the STC8 hangs on the
// 5V-side I2C1_SDA/I2C1_SCL segment; on V1.2+ its MISO/SCLK pins connect to
// the 3.3V-side I2C1_SDA_3V3/I2C1_SCL_3V3 segment behind the BSS138 level
// shifters (Q8/Q9). Either way the P4 sees it at 0x2F on Wire1.
#define HAS_STC8_BATTERY
#define STC8_I2C_SLAVE_DEV_ADDR 0x2F
#define STC8_REG_ADDR_BATTERY 0x00

typedef struct {
    uint32_t adc_voltage; // Raw collected voltage (mV) before divider conversion
    uint32_t bat_voltage; // Battery voltage after divider conversion (mV)
    uint8_t bat_level;    // Battery percentage charge (%)
    uint8_t bat_state;    // Stc8BatChargeState
    uint8_t led_state;    // STC8 charge LED state (not used by firmware)
} Stc8BatteryInfo;

enum Stc8BatChargeState {
    STC8_BAT_CHARGE_IDLE = 0,
    STC8_BAT_CHARGE_CHARGING,      // Charging
    STC8_BAT_CHARGE_FULLY_CHARGED, // Already full
    STC8_BAT_CHARGE_NO_CHARGE,     // Not charging
    STC8_BAT_CHARGE_ERROR,         // Error condition
};

extern bool stc8_battery_info_get(Stc8BatteryInfo *info);

#if defined(CROWPANEL_ADV_P4_50)

// Only the audio-amp SD pin path is needed here; the STC8 I2C port/pins,
// backlight PWM register and touch/CSI reset outputs are handled inside
// device-ui (LGFX_ELECROW_P4_50.h), which carries its own copies.
extern void stc8_gpio_set_level(int gpio, unsigned char level);
#define STC8_REG_ADDR_SET_GPIO 0x18
#define STC8_GPIO_OUT_AUDIO_SD 2

// NS4168 amp
#define AUDIO_POWER_ENABLE LOW
#define AUDIO_POWER_DISABLE HIGH
#define AUDIO_AMP_ENABLE(on) stc8_gpio_set_level(STC8_GPIO_OUT_AUDIO_SD, (on) ? AUDIO_POWER_ENABLE : AUDIO_POWER_DISABLE)
#define AUDIO_AMP_SETTLE_MS 0

// use UART3-IN for GPS (UART1 can not work with lora)
#define GPS_DEFAULT_NOT_PRESENT 1
#define GPS_RX_PIN 28
#define GPS_TX_PIN 27

// LoRa
#define USE_SX1262
#define LORA_SCK 26
#define LORA_MISO 47
#define LORA_MOSI 48
#define LORA_CS 30
#define LORA_RESET 32

#define SX126X_CS LORA_CS
#define SX126X_DIO1 31
#define SX126X_BUSY 29
#define SX126X_RESET LORA_RESET
#define SX126X_DIO2_AS_RF_SWITCH
#define SX126X_DIO3_TCXO_VOLTAGE 3.3

#elif defined(CROWPANEL_ADV_P4_70_90_101_V2_0)
// TODO
#elif defined(CROWPANEL_ADV_P4_70_90_101_V1_2)
// CrowPanel Advanced P4 70/90/101 wireless module socket signal pins changed
// since v1.2 the original IO53 and IO54 were adjusted to IO27 and IO28,
// and IO27 and IO28 were adjusted to IO53 and IO54, respectively.

#define GPS_DEFAULT_NOT_PRESENT 1
#define GPS_RX_PIN 48
#define GPS_TX_PIN 47

// NS4168 amp
#define AUDIO_POWER_ENABLE LOW
#define AUDIO_POWER_DISABLE HIGH
#define AUDIO_AMP_CTRL 30
#define AUDIO_AMP_ENABLE(on) digitalWrite(AUDIO_AMP_CTRL, (on) ? AUDIO_POWER_ENABLE : AUDIO_POWER_DISABLE)
#define AUDIO_AMP_SETTLE_MS 0

// LoRa
#define USE_SX1262
#define LORA_SCK 8
#define LORA_MISO 7
#define LORA_MOSI 6
#define LORA_CS 10
#define LORA_RESET 28

#define SX126X_CS LORA_CS
#define SX126X_DIO1 27
#define SX126X_BUSY 9
#define SX126X_RESET LORA_RESET
#define SX126X_DIO2_AS_RF_SWITCH
#define SX126X_DIO3_TCXO_VOLTAGE 3.3

#else // Crowpanel Advanced P4 70/90/101" V1.0
#define GPS_DEFAULT_NOT_PRESENT 1
#define GPS_RX_PIN 48
#define GPS_TX_PIN 47

// NS4168 amp
#define AUDIO_POWER_ENABLE LOW
#define AUDIO_POWER_DISABLE HIGH
#define AUDIO_AMP_CTRL 30
#define AUDIO_AMP_ENABLE(on) digitalWrite(AUDIO_AMP_CTRL, (on) ? AUDIO_POWER_ENABLE : AUDIO_POWER_DISABLE)
#define AUDIO_AMP_SETTLE_MS 0

// LoRa
#define USE_SX1262
#define LORA_SCK 8
#define LORA_MISO 7
#define LORA_MOSI 6
#define LORA_CS 10
#define LORA_RESET 54

#define SX126X_CS LORA_CS
#define SX126X_DIO1 53
#define SX126X_BUSY 9
#define SX126X_RESET LORA_RESET
#define SX126X_DIO2_AS_RF_SWITCH
#define SX126X_DIO3_TCXO_VOLTAGE 3.3

#endif
