// RAK11720 (Ambiq Apollo3 Blue with SX1262) on a WisBlock base board, as the RAK11722 core module. The GP numbers
// are the Apollo3 pad numbers. This file replaces the variant of the Ambiq Arduino core (board_build.variants_dir).
#pragma once

// Arduino pins of the core
#define PIN_LED1 44 // green
#define PIN_LED2 45 // blue
#define LED_BUILTIN PIN_LED1
#define LED_STATE_ON 1

#define PIN_SERIAL_TX 39 // UART0, CH340 of the RAK11722
#define PIN_SERIAL_RX 40
#define PIN_SERIAL1_TX 42 // UART1, WisBlock connector
#define PIN_SERIAL1_RX 43

#define SPI_INTERFACES_COUNT 2
#define PIN_SPI_MISO 9 // IO master 1, the SX1262 inside the module
#define PIN_SPI_SCK 8
#define PIN_SPI_MOSI 10
#define PIN_SPI1_MISO 6 // IO master 0, WisBlock connector
#define PIN_SPI1_SCK 5
#define PIN_SPI1_MOSI 7

#define WIRE_INTERFACES_COUNT 1
#define PIN_WIRE_SDA 25 // IO master 2, pull-ups on the base board
#define PIN_WIRE_SCL 27

#define PIN_A0 13 // AIN0, battery behind 300 kOhm / 1 MOhm
#define PIN_A1 33

// Meshtastic
#define LED_GREEN PIN_LED1
#define LED_BLUE PIN_LED2

#define USE_SX1262
#define SX126X_CS 11
#define SX126X_DIO1 15
#define SX126X_BUSY 16
#define SX126X_RESET 17
#define SX126X_POWER_EN 18 // antenna switch supply, active high: low costs 9 dB on receive (measured)
#define SX126X_DIO2_AS_RF_SWITCH
#define SX126X_DIO3_TCXO_VOLTAGE 1.7

#define BATTERY_PIN PIN_A0
#define AREF_VOLTAGE 2.0 // the default internal reference of the core
#define BATTERY_SENSE_RESOLUTION_BITS 14
#define ADC_MULTIPLIER 3.17f // calculated for the dividers of module and base board, not measured; RUI3 uses about 4.6
