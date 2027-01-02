#pragma once

// SenseCAP MeshPager X2

#define INPUTBROKER_KEYPAD_READ_CALLBACK readKeypadState
#ifdef __cplusplus
#include <stdint.h>
namespace meshpager_x2
{
constexpr uint8_t EXP_PIN_BUTTON_UP = 0;
constexpr uint8_t EXP_PIN_BUTTON_DOWN = 1;
constexpr uint8_t EXP_PIN_BUTTON_LEFT = 2;
constexpr uint8_t EXP_PIN_BUTTON_RIGHT = 3;
constexpr uint8_t EXP_PIN_BUTTON_CONFIRM = 4;
constexpr uint8_t EXP_PIN_BUTTON_RETURN = 5;
constexpr uint8_t EXP_PIN_CHARGER_STAT = 6;
constexpr uint8_t EXP_PIN_SD_DETECT = 7;
constexpr uint8_t EXP_PIN_GNSS_RTC_INT = 8;
constexpr uint8_t EXP_PIN_GNSS_SLEEP_INT = 9;
constexpr uint8_t EXP_PIN_IMU_INT1 = 10;
constexpr uint8_t EXP_PIN_SEN_EN = 12;
constexpr uint8_t EXP_PIN_SD_PWR_EN = 13;
constexpr uint8_t EXP_PIN_LCD_PWR_EN = 14;
constexpr uint8_t EXP_PIN_GNSS_VRTC_EN = 15;
constexpr uint8_t EXP_PIN_GNSS_PWR_EN = 16;
constexpr uint8_t EXP_PIN_BAT_ADC_EN = 17;
constexpr uint8_t EXP_PIN_PA_PWR_EN = 18;
constexpr uint8_t EXP_PIN_USB_IN = 19;
constexpr uint8_t EXP_PIN_PWR_HOLD = 20;
constexpr uint8_t EXP_PIN_LCD_RST = 21;
constexpr uint8_t EXP_PIN_LORA_RESET = 22;
constexpr uint8_t EXP_PIN_GNSS_RST = 23;
} // namespace meshpager_x2
bool readKeypadState(uint8_t &pressedKeys);
void x2AudioAmpSet(bool on);
int x2GetVolume();
bool x2SetVolume(int volume); // 0-100 (about 0.75 dB/step), applied immediately and persisted to /prefs
constexpr int X2_VOLUME_DEFAULT = 87;
// ES8311 DAC_VOLUME for a 0-100 volume: 0.5 dB/step, 191 = 0 dB. 100 is +12 dB, full scale for the RTTTL square wave.
constexpr uint8_t x2VolumeToDacReg(int volume)
{
    return volume <= 0 ? 0 : 215 - (3 * (100 - volume)) / 2;
}
static_assert(x2VolumeToDacReg(X2_VOLUME_DEFAULT) == 196, "the colour UI scales its tones to this level");
uint32_t x2TakeCodecLeadInMs();

void x2SetPlaybackPower(bool on);
bool x2AudioBusy();
bool x2FeedbackActive();
uint32_t x2CancelFeedback();
struct _InputEvent;
bool x2HandleFeedback(const _InputEvent *event);
class AudioOutputI2S;
int32_t x2ServiceFeedback(AudioOutputI2S &out);

#define BOARD_KEY_FEEDBACK(event) x2HandleFeedback(event)
#define BOARD_AUDIO_SERVICE(out) x2ServiceFeedback(out)

#ifdef X2_POWER_KEY_UI
bool x2ChargeModeRequested();
void x2RunChargeMode(bool (*readPort)(uint8_t, uint8_t &), bool (*drivePin)(uint8_t, bool));
bool x2IsUsbIn();
bool x2IsCharging();
#endif
#endif

// Buttons - via IO Expander (TCA6424)
#define BUTTON_UP GPIO_NUM_NC      // EXP pin 0, active low
#define BUTTON_DOWN GPIO_NUM_NC    // EXP pin 1, active low
#define BUTTON_LEFT GPIO_NUM_NC    // EXP pin 2, active low
#define BUTTON_RIGHT GPIO_NUM_NC   // EXP pin 3, active low
#define BUTTON_CONFIRM GPIO_NUM_NC // EXP pin 4, active low
#define BUTTON_RETURN GPIO_NUM_NC  // EXP pin 5 (or GPIO INPUTDRIVER_DIRECTIONALPAD_RETURN_GPIO), active low

#define BUTTON_PIN 9 // Power/wake button (GPIO 9), active high
#define BUTTON_ACTIVE_LOW false
#define BUTTON_ACTIVE_PULLUP false
#define BUTTON_WAKE_ACTIVE_HIGH
// The default ANY_LOW wakes instantly on the idle-low button, so shutdown turns into a reboot.
#define ESP32S3_WAKE_TYPE ESP_EXT1_WAKEUP_ANY_HIGH

// I2C Buses
#define I2C_SDA 17 // I2C0: SDA (IO Expander, RTC)
#define I2C_SCL 18 // I2C0: SCL

#define I2C_SDA1 47 // I2C1: SDA (Sensors, Audio codecs)
#define I2C_SCL1 48 // I2C1: SCL

// I2C0 devices: TCA6424 IO expander, YSN8900E RTC
// I2C1 devices: ES8311, ES7243E, SPA06, LSM6DSO, BMM350

// IO Expander (TCA6424)
#define HAS_IO_EXPANDER
#define IO_EXPANDER_I2C_PORT 0
#define IO_EXPANDER_I2C_ADDR 0x22
#define IO_EXPANDER_INT 2 // GPIO 2 interrupt from expander

// Battery & Power
#define BATTERY_PIN 1              // GPIO 1, ADC for VBAT with 2:1 divider
#define ADC_CHANNEL ADC_CHANNEL_0  // ADC1_GPIO1_CHANNEL
#define ADC_MULTIPLIER 2.0 * 1.045 // 2.0 divider + 4.5% correction
#ifdef X2_POWER_KEY_UI
// USB_IN and the charger's STAT output sit on the IO expander.
#define EXT_PWR_DETECT_FN x2IsUsbIn
#define EXT_CHRG_DETECT_FN x2IsCharging
#else
#define USB_HOST_PWR_DETECT
#endif

// The last point sets the low-battery threshold.
#define OCV_ARRAY 4308, 4141, 4026, 3916, 3821, 3751, 3703, 3672, 3629, 3548, 3300

#define USE_POWERSAVE
#define SLEEP_TIME 120

#define TFT_CS 10    // Chip select (GPIO 10, SPI2)
#define TFT_SDA 11   // MOSI (GPIO 11)
#define TFT_SCK 12   // Clock (GPIO 12)
#define TFT_MISO -1  // Not used for display
#define TFT_A0 13    // DC / Data-Command (GPIO 13)
#define TFT_BL 46    // Backlight PWM (GPIO 46, LEDC)
#define TFT_RESET -1 // Reset via expander (EXP pin 21), managed separately

// TFT uses SPI bus (SPI2_HOST on ESP32-S3)
#define HAS_SPI_TFT 1
#define USE_TFTDISPLAY 1 // Enable legacy BaseUI TFTDisplay.cpp build
#define ST7789P3_PANEL
#define ST7789_CS TFT_CS
#define ST7789_RS TFT_A0
#define ST7789_SDA TFT_SDA
#define ST7789_SCK TFT_SCK
#define ST7789_MISO TFT_MISO
#define ST7789_RESET TFT_RESET
#define ST7789_BUSY -1
#define ST7789_BL TFT_BL
#define ST7789_SPI_HOST SPI2_HOST

#define SPI_READ_FREQUENCY 16000000
#define TFT_WIDTH 240
#define TFT_HEIGHT 320
#define TFT_OFFSET_X 0
#define TFT_OFFSET_Y 0
#define TFT_OFFSET_ROTATION 1
#define SCREEN_ROTATE

#define BRIGHTNESS_DEFAULT 130 // Medium-low brightness (0-255)
#define SCREEN_TRANSITION_FRAMERATE 5

// LoRa Radio - Semtech LR2021 (Wio-LR2021 module)
#define USE_LR2021 // Wideband radio supporting sub-GHz and 2.4 GHz

// LoRa uses SPI1 bus
#define HW_SPI1_DEVICE

#define LORA_SCK 3  // GPIO 3
#define LORA_MOSI 4 // GPIO 4
#define LORA_MISO 5 // GPIO 5
#define LORA_CS 6   // GPIO 6

#define LORA_DIO0 RADIOLIB_NC // Not connected
#define LORA_DIO1 7           // GPIO 7 (IRQ)
#define LORA_DIO2 8           // GPIO 8 (BUSY)
#define LORA_DIO3 RADIOLIB_NC // Not connected (managed via IO expander pin 22 for reset)

#define LORA_RESET RADIOLIB_NC // Reset via IO Expander (TCA6424 pin 22)

#define LR2021_IRQ_PIN LORA_DIO1
#define LR2021_NRESET_PIN LORA_RESET
#define LR2021_BUSY_PIN LORA_DIO2
#define LR2021_SPI_NSS_PIN LORA_CS
#define LR2021_SPI_SCK_PIN LORA_SCK
#define LR2021_SPI_MOSI_PIN LORA_MOSI
#define LR2021_SPI_MISO_PIN LORA_MISO

// LR2021 IRQ is on chip DIO8 (not the default DIO5).
#define LR2021_IRQ_DIO_NUM 8

// LR2021 TCXO supply voltage on DIO3 (3.0 V).
#define LR2021_DIO3_TCXO_VOLTAGE 3.0
#define LR2021_DIO_AS_RF_SWITCH

// Only the Sub-G RF port is wired; 2.4 GHz is unconnected, so LR2021Interface::wideLora() reports false.
#define LR2021_NO_2G4

// GPS/GNSS - Airoha AG3335 (UART)
#define HAS_GPS 1
#define GPS_BAUDRATE 115200
#define GPS_TX_PIN 43          // UART1 TX
#define GPS_RX_PIN 44          // UART1 RX
#define GPS_THREAD_INTERVAL 50 // 50 ms update interval

// Audio - I2S with ES8311 DAC + ES7243E ADC
#define HAS_I2S
#define DAC_I2S_BCK 39  // SCLK (GPIO 39)
#define DAC_I2S_WS 40   // LRLK (GPIO 40)
#define DAC_I2S_DOUT 41 // SDOUT/Speaker (GPIO 41)
#define DAC_I2S_DIN -1  // Not used for DAC
#define DAC_I2S_MCLK 38 // MCLK (GPIO 38)

#define ADC_I2S_BCK 39  // SCLK (GPIO 39, shared with DAC)
#define ADC_I2S_WS 40   // LRLK (GPIO 40, shared with DAC)
#define ADC_I2S_DOUT -1 // Not used for ADC
#define ADC_I2S_DIN 42  // SDIN/Microphone (GPIO 42)
#define ADC_I2S_MCLK 38 // MCLK (GPIO 38, shared with DAC)

// Audio Codec Addresses
#define HAS_ES8311
#define ES8311_I2C_ADDR 0x18 // I2C address for ES8311

#define HAS_ES7243E
#define ES7243E_I2C_ADDR 0x14 // A BMM350 strapped to 0x14 would answer here too, see es7243ePowerDown()

// The codec volume carries the loudness range (see codecWriteVolume), so the software gain stays at unity.
#define AUDIO_OUTPUT_GAIN 1.0f

// NS4150B amp rail on the expander: powered per playback once the I2S clocks run, with a short off-grace; the codec idles down
// when unused.
#define AUDIO_AMP_ENABLE(on) x2AudioAmpSet(on)
#define AUDIO_TAKE_LEAD_IN_MS() x2TakeCodecLeadInMs()
#define AUDIO_GET_VOLUME() x2GetVolume()
#define AUDIO_SET_VOLUME(volume) x2SetVolume(volume)

// Sensors
#define HAS_BMM350  // Magnetometer on I2C
#define HAS_SPA06 1 // SPA06-003 barometer on Wire1
#define HAS_LSM6DSO // IMU (Accel/Gyro) on I2C

// The BMM350 positive Y axis points toward the bottom edge of the display.
#define BMM350_HEADING_INVERT_Y
// Tilt compensation as (top, left, up): mag reads (left, bottom, up), the LSM6DSO (right, bottom, into the back).
#define BMM350_FUSION_MAG(x, y, z) -(y), (x), (z)
#define BMM350_FUSION_ACCEL(x, y, z) -(y), -(x), -(z)

// RTC
#define YSN8900E_RTC 0x32
#define RTC_INT 45 // GPIO 45 (RTC interrupt input)

// Debug UART
#define SERIAL_TX_PIN 43 // Shared with GPS TX
#define SERIAL_RX_PIN 44 // Shared with GPS RX

// Display backlight control via LEDC
#define LEDC_TIMER LEDC_TIMER_0
#define LEDC_MODE LEDC_LOW_SPEED_MODE
#define LEDC_OUTPUT_IO TFT_BL
#define LEDC_CHANNEL LEDC_CHANNEL_0
#define LEDC_DUTY_RES LEDC_TIMER_13_BIT
#define LEDC_FREQUENCY 5000 // 5 kHz PWM
