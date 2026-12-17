// M5Stack Fire v2.7 + Module LoRa868 v1.2 (E22-900M22S / SX1262)
// GPIOs confirmed against the module DIP switches:
//   NSS=G5, BUSY=G2, RST=G13, IRQ/DIO1=G35
//   SPI: MOSI=G23, MISO=G19, SCK=G18

#define I2C_SDA 21
#define I2C_SCL 22

#define BUTTON_NEED_PULLUP
#define BUTTON_PIN 38 // Button B (middle): next frame / select

#define ALT_BUTTON_PIN 39   // Button A (left): previous frame
#define ALT_BUTTON_ACTIVE_LOW true
#define ALT_BUTTON_ACTIVE_PULLUP true
#define CANCEL_BUTTON_PIN 37 // Button C (right): cancel / screen off
#define CANCEL_BUTTON_ACTIVE_LOW true
#define CANCEL_BUTTON_ACTIVE_PULLUP true

#define PIN_BUZZER 25

#undef LORA_SCK
#undef LORA_MISO
#undef LORA_MOSI
#undef LORA_CS

#define LORA_SCK 18
#define LORA_MISO 19
#define LORA_MOSI 23
#define LORA_CS 5

#define USE_SX1262
#define LORA_DIO0 RADIOLIB_NC // not connected on the E22 module
#define LORA_RESET 13
#define LORA_DIO1 35 // IRQ
#define LORA_DIO2 2  // BUSY
#define LORA_DIO3 RADIOLIB_NC

#ifdef USE_SX1262
#define SX126X_CS LORA_CS
#define SX126X_DIO1 LORA_DIO1
#define SX126X_BUSY LORA_DIO2
#define SX126X_RESET LORA_RESET
#define SX126X_DIO2_AS_RF_SWITCH
// M5Stack's LoRa868 v1.2 example passes 3.0 V as the TCXO voltage
#define SX126X_DIO3_TCXO_VOLTAGE 3.0
#endif

// GPS (Unit GPS / AT6668 on Grove C = UART2: RX=G16, TX=G17)
#undef GPS_RX_PIN
#undef GPS_TX_PIN
#define GPS_RX_PIN 16
#define GPS_TX_PIN 17

#define ILI9341_DRIVER
#define TFT_HEIGHT 240
#define TFT_WIDTH 320
#define TFT_OFFSET_X 0
#define TFT_OFFSET_Y 0
#define TFT_BUSY -1
#define USE_TFTDISPLAY 1

// LCD screens are slow, so slowdown the wipe so it looks better
#define SCREEN_TRANSITION_FRAMERATE 1 // fps

#define ILI9341_SPI_HOST VSPI_HOST // VSPI_HOST or HSPI_HOST
