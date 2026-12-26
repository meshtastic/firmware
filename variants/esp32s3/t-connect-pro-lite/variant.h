#pragma once

// QWIIC2 avoids QWIIC1's shared wiring with buttons A/B on GPIO39/40.
#define I2C_SDA 2
#define I2C_SCL 1

#define BUTTON_PIN 0 // BOOT remains available for deep-sleep wake.
#define BUTTON_NEED_PULLUP
#define ALT_BUTTON_PIN 39    // A
#define CANCEL_BUTTON_PIN 40 // B
#define CANCEL_BUTTON_ACTIVE_LOW true
#define CANCEL_BUTTON_ACTIVE_PULLUP true

#define EXT_NOTIFY_OUT 8 // Active-low relay: external_notification.active must be false.
#define GPS_DEFAULT_NOT_PRESENT 1

// HPD16A (SX1262) and W5500 share the same SPI bus as the display-equipped Pro.
#define USE_SX1262
#define LORA_SCK 12
#define LORA_MISO 13
#define LORA_MOSI 11
#define LORA_CS 14
#define LORA_RESET 42
#define LORA_DIO1 45

#define SX126X_CS LORA_CS
#define SX126X_DIO1 LORA_DIO1
#define SX126X_BUSY 38
#define SX126X_RESET LORA_RESET
#define SX126X_DIO2_AS_RF_SWITCH
#define SX126X_DIO3_TCXO_VOLTAGE 1.8

#define HAS_ETHERNET 1
#define USE_WS5500 1
#define ETH_SHARED_SPI SPI
#define ETH_CS_PIN 10
#define ETH_INT_PIN 9
#define ETH_RST_PIN 48

// The four independent WS2812 data pins (46, 3, 21, 41) are not display pins on the Lite.
// RS232 TX/RX: 4/5; RS485 TX/RX: 17/18; CAN TX/RX: 6/7.
