#ifndef _VARIANT_PROMICRO_DIY_
#define _VARIANT_PROMICRO_DIY_

/** Master clock frequency */
#define VARIANT_MCK (64000000ul)

// #define USE_LFXO // Board uses 32khz crystal for LF
#define USE_LFRC // Board uses RC for LF

#define PROMICRO_DIY_TCXO

/*----------------------------------------------------------------------------
 *        Headers
 *----------------------------------------------------------------------------*/

#include "WVariant.h"

#ifdef __cplusplus
extern "C" {
#endif // __cplusplus

/*
NRF52 PRO MICRO PIN ASSIGNMENT

| Pin   | Function    |     | Pin      | Function     | RF95  |
| ----- | ----------- | --- | -------- | ------------ | ----- |
| Gnd   |             |     | vbat     |              |       |
| P0.06 | Serial2 RX  |     | vbat     |              |       |
| P0.08 | Serial2 TX  |     | Gnd      |              |       |
| Gnd   |             |     | reset    |              |       |
| Gnd   |             |     | ext_vcc  | *see 0.13    |       |
| P0.17 | RXEN        |     | P0.31    | BATTERY_PIN  |       |
| P0.20 | GPS_TX      |     | P0.29    | BUSY         | DIO0  |
| P0.22 | GPS_RX      |     | P0.02    | MISO         | MISO  |
| P0.24 | GPS_EN      |     | P1.15    | MOSI         | MOSI  |
| P1.00 | BUTTON_PIN  |     | P1.13    | CS           | CS    |
| P0.11 | SCL         |     | P1.11    | SCK          | SCK   |
| P1.04 | SDA         |     | P0.10    | DIO1/IRQ     | DIO1  |
| P1.06 | TXEN (opt)  |     | P0.09    | RESET        | RST   |
|       |             |     |          |              |       |
|       | Mid board   |     |          | Internal     |       |
| P1.01 | Free pin    |     | 0.15     | LED          |       |
| P1.02 | Free pin    |     | 0.13     | 3V3_EN       |       |
| P1.07 | Free pin    |     |          |              |       |
*/

/*
Two radios, with -D PROMICRO_DUAL_RADIO (env nrf52_promicro_diy-dual-radio). Radio 0 is wired as above. Radio 1 shares its SCK,
MOSI and MISO, and takes the pins of Serial2, the GPS enable and e-ink:

| Pin   | Edge pin | Radio 1                                               |
| ----- | -------- | ----------------------------------------------------- |
| P0.06 | 2        | CS                                                    |
| P0.08 | 3        | IRQ: DIO1, or DIO9 on LR1121 and LR2021               |
| P0.24 | 9        | BUSY                                                  |
| P1.06 | 13       | RESET, across from radio 0's                          |
| P1.07 | mid pad  | RXEN, only for modules with an external RF switch     |

P1.01 and P1.02 (mid pads) stay free. Connect a GPS straight to 3.3 V, as it has no enable pin.

There is no TXEN. SX126x modules link it to their own DIO2, and LR1121 and LR2021 switch themselves. An SX1280 can do neither, so
only SX1280 modules without a TXEN pin will work.
*/

/*
Alternative pin assignement for Easy E22 Promicro build
https://github.com/brad112358/easy_E22

| Pin   | Function    |     | Pin      | Function     |
| ----- | ----------- | --- | -------- | ------------ |
| Gnd   |             |     | vbat     |              |
| P0.06 | BUTTON_PIN  |     | vbat     |              |
| P0.08 | PIN_BUZZER  |     | Gnd      |              |
| Gnd   |             |     | reset    |              |
| Gnd   |             |     | ext_vcc  | *see 0.13    |
| P0.17 | Serial2 TX  |     | P0.31    | BATTERY_PIN  |
| P0.20 | Rotary B    |     | P0.29    | DIO1         |
| P0.22 | Rotary A    |     | P0.02    | BUSY         |
| P0.24 | Rotary press|     | P1.15    | NRST         |
| P1.00 | TXEN        |     | P1.13    | MISO         |
| P0.11 | RXEN        |     | P1.11    | MOSI         |
| P1.04 | SDA         |     | P0.10    | SCK          |
| P1.06 | SCL         |     | P0.09    | CS           |
|       |             |     |          |              |
|       | Mid board   |     |          | Internal     |
| P1.01 | Serial2 RX  |     | 0.15     | LED          |
| P1.02 | TX to GPS   |     | 0.13     | 3V3_EN       |
| P1.07 | RX from GPS |     |          |              |
*/

// Number of pins defined in PinDescription array
#define PINS_COUNT (48)
#define NUM_DIGITAL_PINS (48)
#define NUM_ANALOG_INPUTS (1)
#define NUM_ANALOG_OUTPUTS (0)

// Pin 13 enables 3.3V periphery. If the Lora module is on this pin, then it should stay enabled at all times.
#define PIN_3V3_EN (0 + 13) // P0.13

// Analog pins
#define BATTERY_PIN (0 + 31) // P0.31 Battery ADC
#define ADC_CHANNEL ADC1_GPIO4_CHANNEL
#define ADC_RESOLUTION 14
#define BATTERY_SENSE_RESOLUTION_BITS 12
#define BATTERY_SENSE_RESOLUTION 4096.0
// Definition of milliVolt per LSB => 3.0V ADC range and 12-bit ADC resolution = 3000mV/4096
#define VBAT_MV_PER_LSB (0.73242188F)
// Voltage divider value => 1.5M + 1M voltage divider on VBAT = (1.5M / (1M + 1.5M))
#define VBAT_DIVIDER (0.6F)
// Compensation factor for the VBAT divider
#define VBAT_DIVIDER_COMP (1.73)
// Fixed calculation of milliVolt from compensation value
#define REAL_VBAT_MV_PER_LSB (VBAT_DIVIDER_COMP * VBAT_MV_PER_LSB)
#undef AREF_VOLTAGE
#define AREF_VOLTAGE 3.0
#define VBAT_AR_INTERNAL AR_INTERNAL_3_0
#define ADC_MULTIPLIER VBAT_DIVIDER_COMP // REAL_VBAT_MV_PER_LSB
#define VBAT_RAW_TO_SCALED(x) (REAL_VBAT_MV_PER_LSB * x)

// WIRE IC AND IIC PINS
#define WIRE_INTERFACES_COUNT 1

#ifndef EASYPROMICRO
#define PIN_WIRE_SDA (32 + 4) // P1.04
#define PIN_WIRE_SCL (0 + 11) // P0.11
#else                         // Easy E22 Promicro arrangement
#define PIN_WIRE_SDA (32 + 4) // P1.04
#define PIN_WIRE_SCL (32 + 6) // P1.06
#endif

// LED
#define PIN_LED1 (0 + 15) // P0.15
// Actually red
#define LED_BLUE PIN_LED1
#define LED_STATE_ON 1 // State when LED is lit

// Button
#ifndef EASYPROMICRO
#define BUTTON_PIN (32 + 0) // P1.00
#else                       // Easy E22 Promicro arrangement
#define BUTTON_PIN (0 + 6)  // P0.06
#endif

// GPS
#ifndef EASYPROMICRO
#define GPS_TX_PIN (0 + 20) // P0.20 - This is data from the MCU
#define GPS_RX_PIN (0 + 22) // P0.22 - This is data from the GNSS
#ifndef PROMICRO_DUAL_RADIO
#define PIN_GPS_EN (0 + 24) // P0.24
#endif
#else                       // Easy E22 Promicro arrangement
#define GPS_TX_PIN (32 + 2) // P1.02 - This is data from the MCU
#define GPS_RX_PIN (32 + 7) // P1.07 - This is data from the GNSS
#define PIN_GPS_EN (0 + 13) // P0.13 - Use power control for GPS enable
#endif

#define GPS_UBLOX
// #define GPS_DEBUG 1

// UART interfaces
#define PIN_SERIAL1_TX GPS_TX_PIN
#define PIN_SERIAL1_RX GPS_RX_PIN

#if defined(PROMICRO_DUAL_RADIO)
// No Serial2: radio 1 has its pins
#elif !defined(EASYPROMICRO)
#define PIN_SERIAL2_RX (0 + 6)  // P0.06
#define PIN_SERIAL2_TX (0 + 8)  // P0.08
#else                           // Easy E22 Promicro arrangement
#define PIN_SERIAL2_RX (32 + 1) // P1.01
#define PIN_SERIAL2_TX (0 + 17) // P0.17
// Buzzer - PWM
#define PIN_BUZZER (0 + 8)      // p0.08
#endif

// Serial interfaces
#define SPI_INTERFACES_COUNT 1

#ifndef EASYPROMICRO
#define PIN_SPI_MISO (0 + 2)   // P0.02
#define PIN_SPI_MOSI (32 + 15) // P1.15
#define PIN_SPI_SCK (32 + 11)  // P1.11

#define LORA_MISO PIN_SPI_MISO
#define LORA_MOSI PIN_SPI_MOSI
#define LORA_SCK PIN_SPI_SCK
#define LORA_CS (32 + 13) // P1.13

// LORA MODULES
#define USE_LLCC68
#define USE_SX1262
#define USE_RF95
#define USE_SX1268
#define USE_LR1121
#define USE_LR2021

// RF95 CONFIG
#define LORA_DIO0 (0 + 29) // P0.29 BUSY
#define LORA_DIO1 (0 + 10) // P0.10 IRQ
#define LORA_RESET (0 + 9) // P0.09 NRST

// RX/TX for RFM95/SX127x
#define RF95_RXEN (0 + 17)    // P0.17
#define RF95_TXEN RADIOLIB_NC // Assuming that DIO2 is connected to TXEN pin. If not, TXEN must be connected.

#ifdef PROMICRO_DUAL_RADIO
#if defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS) || defined(USE_EINK) || defined(PROMICRO_SX126X_TXEN) || defined(EASYPROMICRO) || \
    (defined(MESHTASTIC_USE_EINK_UI) && MESHTASTIC_USE_EINK_UI)
#error "PROMICRO_DUAL_RADIO uses the e-ink panel's pins, P1.06, and pins EASYPROMICRO moves"
#endif
#define LORA1_CS (0 + 6)     // P0.06
#define LORA1_IRQ (0 + 8)    // P0.08
#define LORA1_BUSY (0 + 24)  // P0.24
#define LORA1_RESET (32 + 6) // P1.06
#define LORA1_RXEN (32 + 7)  // P1.07
#endif

// P1.06 is the only free pin left for a TXEN line, but it is also the e-ink panel's BUSY line.
// EasyProMicro, where it is SCL, takes the #else branch below and has its own TXEN on P1.00.
#if !defined(MESHTASTIC_INCLUDE_NICHE_GRAPHICS) && !defined(USE_EINK) &&                                                         \
    !(defined(MESHTASTIC_USE_EINK_UI) && MESHTASTIC_USE_EINK_UI)

#define PROMICRO_P106_FREE_FOR_TXEN
#endif

#if defined(PROMICRO_SX126X_TXEN) && defined(PROMICRO_SX1280)
#error "PROMICRO_SX126X_TXEN and PROMICRO_SX1280 both claim P1.06 as TXEN - pick one"
#endif

// SX126X CONFIG
#define SX126X_CS LORA_CS
#define SX126X_DIO1 (0 + 10)     // P0.10 IRQ
#define SX126X_DIO2_AS_RF_SWITCH // Note for E22 modules: DIO2 is not attached internally to TXEN for automatic TX/RX switching,
                                 // so it needs connecting externally if it is used in this way
#define SX126X_BUSY (0 + 29)     // P0.29
#define SX126X_RESET (0 + 9)     // P0.09
#define SX126X_RXEN (0 + 17)     // P0.17
// Opt in with -D PROMICRO_SX126X_TXEN when P1.06 is wired to an external PA's TXEN.
#if defined(PROMICRO_SX126X_TXEN) && defined(PROMICRO_P106_FREE_FOR_TXEN)
#define SX126X_TXEN (32 + 6) // P1.06
#else
#define SX126X_TXEN RADIOLIB_NC // Assuming that DIO2 is connected to TXEN pin. If not, TXEN must be connected.
#endif

// LR1121
#ifdef USE_LR1121
#define LR1121_IRQ_PIN (0 + 10)      // P0.10 IRQ
#define LR1121_NRESET_PIN LORA_RESET // P0.09 NRST
#define LR1121_BUSY_PIN (0 + 29)     // P0.29 BUSY
#define LR1121_SPI_NSS_PIN LORA_CS   // P1.13
#define LR1121_SPI_SCK_PIN LORA_SCK
#define LR1121_SPI_MOSI_PIN LORA_MOSI
#define LR1121_SPI_MISO_PIN LORA_MISO
#define LR11X0_DIO3_TCXO_VOLTAGE 1.8
#define LR11X0_DIO_AS_RF_SWITCH
#endif

// LR2021
#ifdef USE_LR2021
#define LR2021_IRQ_PIN (0 + 10)      // P0.10 IRQ
#define LR2021_NRESET_PIN LORA_RESET // P0.09 NRST
#define LR2021_BUSY_PIN (0 + 29)     // P0.29 BUSY
#define LR2021_SPI_NSS_PIN LORA_CS   // P1.13
#define LR2021_DIO3_TCXO_VOLTAGE 1.8
#define LR2021_DIO_AS_RF_SWITCH
#define LR2021_IRQ_DIO_NUM 9 // DIO9 → P0.10
// LF PA table from the LR20xx datasheet: see pa_table.h
#define LR2021_CUSTOM_PA_TABLE
#endif

// SX128X CONFIG - 2.4 GHz only, so off by default: it is a different module on the same footprint,
// and an E28 needs P1.06 for TXEN. Opt in with -D PROMICRO_SX1280 (env nrf52_promicro_diy-sx1280).
#if defined(PROMICRO_SX1280) && defined(PROMICRO_P106_FREE_FOR_TXEN)
#define USE_SX1280
#define SX128X_CS LORA_CS    // P1.13
#define SX128X_DIO1 (0 + 10) // P0.10 IRQ
#define SX128X_BUSY (0 + 29) // P0.29
#define SX128X_RESET (0 + 9) // P0.09
#define SX128X_RXEN (0 + 17) // P0.17
#ifdef PROMICRO_DUAL_RADIO
#define SX128X_TXEN RADIOLIB_NC
#else
#define SX128X_TXEN (32 + 6) // P1.06
#endif
// #define SX128X_MAX_POWER 3 // set this if the module has an external PA, e.g. E28-2G4M20S
#endif

#else // Easy E22 Promicro arrangement
#define USE_SSD1306
// #define USE_SH1106

#define USE_SX1262
#define PIN_SPI_MISO (32 + 13) // P1.13
#define PIN_SPI_MOSI (32 + 11) // P1.11
#define PIN_SPI_SCK (0 + 10)   // P0.10

#define LORA_MISO PIN_SPI_MISO
#define LORA_MOSI PIN_SPI_MOSI
#define LORA_SCK PIN_SPI_SCK
#define LORA_CS (0 + 9)      // P0.09 NSS
#define LORA_DIO0 (0 + 2)    // P0.02 BUSY
#define LORA_DIO1 (0 + 29)   // P0.29 IRQ
#define LORA_RESET (32 + 15) // P1.15 NRST

#define SX126X_CS LORA_CS
#define SX126X_DIO1 LORA_DIO1
#define SX126X_BUSY LORA_DIO0
#define SX126X_RESET LORA_RESET
#define SX126X_RXEN (0 + 11) // P0.11
#define SX126X_TXEN (32 + 0) // P1.00
#define SX126X_MAX_POWER 8   // Default to prevent damage to E22_900M33S; Comment out for others
#undef TX_GAIN_LORA
#define TX_GAIN_LORA 22 // 8 for E22 900M30S, 25 for 900M33S, 22 for 3.7V battery powered 900M33S,  0 for 900M22S
#endif

// #define SX126X_MAX_POWER 8 // set this if using a high-power board!

/*
On the SX1262, DIO3 sets the voltage for an external TCXO, if one is present. If one is not present, use TCXO_OPTIONAL to try both
settings.

| Mfr          | Module           | TCXO | RF Switch | Notes                                 |
| ------------ | ---------------- | ---- | --------- | ------------------------------------- |
| Ebyte        | E22-900M22S      | Yes  | Ext       |                                       |
| Ebyte        | E22-900MM22S     | No   | Ext       |                                       |
| Ebyte        | E22-900M30S      | Yes  | Ext       |                                       |
| Ebyte        | E22-900M33S      | Yes  | Ext       | MAX_POWER must be set to 8 for this   |
| Ebyte        | E220-900M22S     | No   | Ext       | LLCC68, looks like DIO3 not connected |
| AI-Thinker   | RA-01SH          | No   | Int       | SX1262                                |
| Heltec       | HT-RA62          | Yes  | Int       |                                       |
| NiceRF       | Lora1262         | yes  | Int       |                                       |
| Waveshare    | Core1262-HF      | yes  | Ext       |                                       |
| Waveshare    | LoRa Node Module | yes  | Int       |                                       |
| Seeed        | Wio-SX1262       | yes  | Ext       | Cute! DIO2/TXEN are not exposed       |
| Seeed        | Wio-LR1121       | yes  | Int       | LR1121, build -D LR1121_MODULE_WIO    |
| AI-Thinker   | RA-02            | No   | Int       | SX1278 **433mhz band only**           |
| RF Solutions | RFM95            | No   | Int       | Untested                              |
| Ebyte        | E80-900M2213S    | Yes  | Int       | LR1121 radio                          |

*/

#define SX126X_DIO3_TCXO_VOLTAGE 1.8
#define TCXO_OPTIONAL // make it so that the firmware can try both TCXO and XTAL

// E-Ink DIY
#define PIN_EINK_CS (32 + 7)
#define PIN_EINK_DC (32 + 2)
#define PIN_EINK_RES (32 + 1)
#define PIN_EINK_BUSY (32 + 6)

#ifdef __cplusplus
}
#endif

/*----------------------------------------------------------------------------
 *        Arduino objects - C++ only
 *----------------------------------------------------------------------------*/

#endif
