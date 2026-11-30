#pragma once

// Meshnology W16: LR2021 module (schematic W16-LR2021-MOD-V0.1) on the W11 ESP32-S3R8 mini module
// (16 MB flash, 8 MB PSRAM), joined by the DF40 board-to-board connector.

#define BUTTON_PIN 0 // BOOT

#define HAS_NEOPIXEL
#define NEOPIXEL_COUNT 1
#define NEOPIXEL_DATA 48
#define NEOPIXEL_TYPE (NEO_GRB + NEO_KHZ800)

// Sensirion STS3x temperature sensor (0x4A) and QMI8658 IMU (0x6B)
#define I2C_SDA 5
#define I2C_SCL 4

// Reads 2.01 V on USB power with no cell attached, i.e. a 1:1 divider on the charger output
#define BATTERY_PIN 2
#define ADC_CHANNEL ADC_CHANNEL_1
#define ADC_MULTIPLIER 2.0f

#define USE_LR2021
#define LORA_SCK 12
#define LORA_MISO 11
#define LORA_MOSI 10
#define LORA_CS 47
#define LORA_DIO1 42 // radio DIO7

#define LR2021_SPI_NSS_PIN LORA_CS
#define LR2021_IRQ_PIN LORA_DIO1
#define LR2021_NRESET_PIN 39
#define LR2021_BUSY_PIN 21
#define LR2021_IRQ_DIO_NUM 7 // DIO8 -> GPIO40 and DIO9 -> GPIO41 are also bonded out; DIO5/6/10/11 are not
// 32 MHz TCXO fed from the radio's VTCXO pin; with it unpowered the chip reports HF_XOSC_START_ERR
#define LR2021_DIO3_TCXO_VOLTAGE 1.8
// No RF switch or external PA: both bands are matched straight to their own antenna connector.
