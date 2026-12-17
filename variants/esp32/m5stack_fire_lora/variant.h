// M5Stack Fire v2.7 + Module LoRa868 v1.2 (E22-900M22S / SX1262)
// GPIOs confirmed against the module DIP switches:
//   NSS=G5, BUSY=G2, RST=G13, IRQ/DIO1=G35
//   SPI: MOSI=G23, MISO=G19, SCK=G18

#define I2C_SDA 21
#define I2C_SCL 22

// Buttons: A (left) = G39, B (middle) = G38, C (right) = G37.
// Use the two-way rocker input driver so the 3 buttons behave as expected:
//   left  = up / previous frame   (INPUT_BROKER_ALT_PRESS)
//   middle short = select/validate, long = SELECT_LONG
//   right = down / next frame     (INPUT_BROKER_USER_PRESS)
#define INPUTDRIVER_TWO_WAY_ROCKER
#define INPUTDRIVER_ENCODER_TYPE 2
#define INPUTDRIVER_TWO_WAY_ROCKER_LEFT 39
#define INPUTDRIVER_TWO_WAY_ROCKER_RIGHT 37
#define INPUTDRIVER_TWO_WAY_ROCKER_BTN 38
#define UPDOWN_LONG_PRESS_REPEAT_INTERVAL 150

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
