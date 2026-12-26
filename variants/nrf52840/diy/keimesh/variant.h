#ifndef _VARIANT_KEIMESH_
#define _VARIANT_KEIMESH_

/** Master clock frequency */
#define VARIANT_MCK (64000000ul)

#define USE_LFRC // Board uses RC for LF

// Pro Micro VBUS sensing (Power.cpp) is shared with the DIY Pro Micro board
#define PROMICRO_DIY_TCXO

#include "WVariant.h"

#ifdef __cplusplus
extern "C" {
#endif // __cplusplus

/*
KEIMESH PIN ASSIGNMENT (Pro Micro nRF52840)

| Pin   | Function       |     | Pin   | Function      |
| ----- | -------------- | --- | ----- | ------------- |
| P0.06 | Serial2 RX     |     | P0.31 | BATTERY_PIN   |
| P0.08 | Serial2 TX     |     |       |               |
| P0.20 | Serial1 TX     |     |       |               |
| P0.22 | Serial1 RX     |     |       |               |
| P0.17 | LoRa RXEN      |     |       |               |
| P1.00 | Buzzer         |     | P0.29 | LoRa BUSY     |
| P0.11 | SCL            |     | P0.02 | LoRa MISO     |
| P1.04 | SDA            |     | P1.15 | LoRa MOSI     |
| P1.06 | PROG (JP1)     |     | P1.13 | LoRa NSS      |
| P1.07 | Encoder CW     |     | P1.11 | LoRa SCK      |
| P1.02 | Encoder push   |     | P0.10 | LoRa DIO1     |
| P1.01 | Encoder CCW    |     | P0.09 | LoRa RESET    |
| P0.15 | LED (internal) |     | P0.13 | 3V3_EN        |

P1.06 reaches the keypad's CH32V003 SWIO through JP1 and is left untouched.
*/

#define PINS_COUNT (48)
#define NUM_DIGITAL_PINS (48)
#define NUM_ANALOG_INPUTS (1)
#define NUM_ANALOG_OUTPUTS (0)

// Switched 3.3 V output that feeds the radio, display and keypad
#define PIN_3V3_EN (0 + 13) // P0.13

// Battery: 1M / 1.5M divider into P0.31
#define BATTERY_PIN (0 + 31)
#define ADC_CHANNEL ADC1_GPIO4_CHANNEL
#define ADC_RESOLUTION 14
#define BATTERY_SENSE_RESOLUTION_BITS 12
#define BATTERY_SENSE_RESOLUTION 4096.0
#define VBAT_MV_PER_LSB (0.73242188F)
#define VBAT_DIVIDER (0.6F)
#define VBAT_DIVIDER_COMP (1.73) // same divider and calibration as the DIY Pro Micro
#define REAL_VBAT_MV_PER_LSB (VBAT_DIVIDER_COMP * VBAT_MV_PER_LSB)
#undef AREF_VOLTAGE
#define AREF_VOLTAGE 3.0
#define VBAT_AR_INTERNAL AR_INTERNAL_3_0
#define ADC_MULTIPLIER VBAT_DIVIDER_COMP
#define VBAT_RAW_TO_SCALED(x) (REAL_VBAT_MV_PER_LSB * x)

// I2C: 128x64 OLED and the KeiMesh keypad (0x5E)
#define WIRE_INTERFACES_COUNT 1
#define PIN_WIRE_SDA (32 + 4) // P1.04
#define PIN_WIRE_SCL (0 + 11) // P0.11
#define HAS_KEIMESH_KEYPAD    // CH32V003 multi-tap keypad at KEIMESH_KB_ADDR
// SH1106 OLED. Not probed: this panel's status byte sometimes reads like an SSD1306's,
// and the SSD1306 driver then leaves most of the screen unwritten.
#define USE_SH1106

// LED
#define PIN_LED1 (0 + 15) // P0.15
#define LED_BLUE PIN_LED1
#define LED_STATE_ON 1

// UARTs on otherwise unused pads; Serial1 matches the DIY Pro Micro GPS pins
#define PIN_SERIAL1_TX (0 + 20) // P0.20
#define PIN_SERIAL1_RX (0 + 22) // P0.22
#define PIN_SERIAL2_RX (0 + 6)  // P0.06
#define PIN_SERIAL2_TX (0 + 8)  // P0.08

// Buzzer - PWM
#define PIN_BUZZER (32 + 0) // P1.00

// WS-003CB scroll wheel: separate CW and CCW contacts that each close once per click (not
// quadrature), push to GND, all active low. Driven as a two-way rocker (UpDownInterruptImpl1).
#define INPUTDRIVER_ENCODER_TYPE 2
#define INPUTDRIVER_TWO_WAY_ROCKER
#define INPUTDRIVER_TWO_WAY_ROCKER_LEFT (32 + 1)  // P1.01 CCW, up
#define INPUTDRIVER_TWO_WAY_ROCKER_RIGHT (32 + 7) // P1.07 CW, down
#define INPUTDRIVER_TWO_WAY_ROCKER_BTN (32 + 2)   // P1.02 PUSH

// SPI / Elecrow LR1262 (SX1262)
#define SPI_INTERFACES_COUNT 1
#define PIN_SPI_MISO (0 + 2)   // P0.02
#define PIN_SPI_MOSI (32 + 15) // P1.15
#define PIN_SPI_SCK (32 + 11)  // P1.11

#define LORA_MISO PIN_SPI_MISO
#define LORA_MOSI PIN_SPI_MOSI
#define LORA_SCK PIN_SPI_SCK
#define LORA_CS (32 + 13) // P1.13
#define LORA_DIO0 RADIOLIB_NC
#define LORA_DIO1 (0 + 10) // P0.10
#define LORA_RESET (0 + 9) // P0.09

#define USE_SX1262
#define SX126X_CS LORA_CS
#define SX126X_DIO1 LORA_DIO1
#define SX126X_BUSY (0 + 29) // P0.29
#define SX126X_RESET LORA_RESET
#define SX126X_RXEN (0 + 17) // P0.17
#define SX126X_TXEN RADIOLIB_NC
// LR1262 wires DIO2 to its antenna switch and powers the TCXO from DIO3
#define SX126X_DIO2_AS_RF_SWITCH
#define SX126X_DIO3_TCXO_VOLTAGE 1.8

#ifdef __cplusplus
}
#endif

#endif
