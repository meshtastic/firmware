// T-Deck Max e-ink: radio-first base plus GDEQ031T10 status display.
// Peripheral power is on XL9555, not direct GPIO. EPD is always powered.

#define I2C_SDA SDA
#define I2C_SCL SCL

#define BUTTON_PIN 0

// BQ27220 fuel gauge; LipoCharger skips the incompatible charger init on this board.
#define HAS_PPM 1
#define XPOWERS_CHIP_BQ25896
#define HAS_BQ27220 1
#define BQ27220_I2C_SDA SDA
#define BQ27220_I2C_SCL SCL
#define BQ27220_DESIGN_CAPACITY 1400

// Display (E-Ink). Shared SPI with SX1262; same global SPIClass as RadioLib.
#define PIN_EINK_CS 34
#define PIN_EINK_DC 35
#define PIN_EINK_RES 9
#define PIN_EINK_BUSY 37
#define PIN_EINK_SCLK 36
#define PIN_EINK_MOSI 33

#define USE_SX1262
#define LORA_SCK 36
#define LORA_MISO 47
#define LORA_MOSI 33
#define LORA_CS 3
#define LORA_DIO0 -1
#define LORA_RESET 4
#define LORA_DIO1 5
#define LORA_DIO2 6

#define SX126X_CS LORA_CS
#define SX126X_DIO1 LORA_DIO1
#define SX126X_BUSY LORA_DIO2
#define SX126X_RESET LORA_RESET
#define SX126X_DIO2_AS_RF_SWITCH
#define SX126X_DIO3_TCXO_VOLTAGE 2.4

#define PERIPHERAL_WARMUP_MS 10
