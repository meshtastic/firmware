#include "configuration.h"
#include "main.h"
#include "memory/MemAudit.h"
#if USE_TFTDISPLAY

#if ARCH_PORTDUINO
#include "platform/portduino/PortduinoGlue.h"
#endif

#ifndef TFT_BACKLIGHT_ON
#define TFT_BACKLIGHT_ON HIGH
#endif

#ifdef GPIO_EXTENDER
#include <SparkFunSX1509.h>
#include <Wire.h>
extern SX1509 gpioExtender;
#endif

#ifdef TFT_MESH_OVERRIDE
uint16_t TFT_MESH = TFT_MESH_OVERRIDE;
#else
uint16_t TFT_MESH = COLOR565(0x67, 0xEA, 0x94);
#endif

#if defined(CO5300_CS)
#include <LovyanGFX.hpp> // Graphics and font library for AMOLED driver chip

// Panel_CO5300's init table sends Sleep Out and Display On with zero delay. The CO5300 needs up
// to 120 ms after Sleep Out, or Display On is occasionally ignored and the panel stays dark.
class Panel_CO5300_Delayed : public lgfx::Panel_CO5300
{
  protected:
    const uint8_t *getInitCommands(uint8_t listno) const override
    {
        // clang-format off
        static constexpr uint8_t list0[] = {
            0xFE, 1, 0x00,                   // page 0
            0xC4, 1, 0x80,
            0x3A, 1, 0x55,                   // 16 bit/pixel
            0x35, 1, 0x00,                   // TE on
            0x53, 1, 0x20,
            0x63, 1, 0xFF,
            0x2A, 4, 0x00, 0x16, 0x01, 0xAF, // column 22..431
            0x2B, 4, 0x00, 0x00, 0x01, 0xF5, // row 0..501
            0x11, 0x80, 120,                 // sleep out, then the settle time the datasheet requires
            0x51, 1, 0x01,                   // brightness dark
            0x29, 0x80, 20,                  // display on
            0x51, 1, 0x80,                   // brightness
            0xff, 0xff
        };
        // clang-format on
        switch (listno) {
        case 0:
            return list0;
        default:
            return nullptr;
        }
    }
};

class LGFX : public lgfx::LGFX_Device
{
    Panel_CO5300_Delayed _panel_instance;
    lgfx::Bus_SPI _bus_instance;

  public:
    LGFX(void)
    {
        {
            auto cfg = _bus_instance.config();

            // configure SPI
            cfg.spi_host = CO5300_SPI_HOST; // ESP32-S2,S3,C3 : SPI2_HOST or SPI3_HOST / ESP32 : VSPI_HOST or HSPI_HOST
            cfg.spi_mode = SPI_MODE0;
            cfg.freq_write = SPI_FREQUENCY; // SPI clock for transmission (up to 80MHz, rounded to the value obtained by dividing
                                            // 80MHz by an integer)
            cfg.freq_read = SPI_READ_FREQUENCY; // SPI clock when receiving
            cfg.spi_3wire = false;              // Set to true if reception is done on the MOSI pin
            cfg.use_lock = true;                // Set to true to use transaction locking
            cfg.dma_channel = SPI_DMA_CH_AUTO;  // SPI_DMA_CH_AUTO; // Set DMA channel to use (0=not use DMA / 1=1ch / 2=ch /
                                                // SPI_DMA_CH_AUTO=auto setting)
            cfg.pin_sclk = CO5300_SCK;          // Set SPI SCLK pin number
            cfg.pin_io0 = CO5300_IO0;
            cfg.pin_io1 = CO5300_IO1;
            cfg.pin_io2 = CO5300_IO2;
            cfg.pin_io3 = CO5300_IO3;

            _bus_instance.config(cfg);              // applies the set value to the bus.
            _panel_instance.setBus(&_bus_instance); // set the bus on the panel.
        }

        {                                        // Set the display panel control.
            auto cfg = _panel_instance.config(); // Gets a structure for display panel settings.

            cfg.pin_cs = CO5300_CS;                    // Pin number where CS is connected (-1 = disable)
            cfg.pin_rst = CO5300_RESET;                // Pin number where RST is connected  (-1 = disable)
            cfg.panel_width = TFT_WIDTH;               // actual displayable width
            cfg.panel_height = TFT_HEIGHT;             // actual displayable height
            cfg.offset_rotation = TFT_OFFSET_ROTATION; // Rotation direction value offset 0~7 (4~7 is upside down)
            cfg.offset_x = TFT_OFFSET_X;
            cfg.offset_y = TFT_OFFSET_Y;
            cfg.dummy_read_pixel = 8; // Number of bits for dummy read before pixel readout
            cfg.dummy_read_bits = 1;  // Number of bits for dummy read before non-pixel data read
            cfg.readable = true;      // Set to true if data can be read
            cfg.invert = false;       // Set to true if the light/darkness of the panel is reversed
            cfg.rgb_order = false;    // Set to true if the panel's red and blue are swapped
            cfg.dlen_16bit = false;   // Set to true for panels that transmit data length in 16-bit units
            cfg.bus_shared = true;    // If the bus is shared with the SD card, set to true (bus control with drawJpgFile etc.)

            // Set the following only when the display is shifted with a driver with a variable number of pixels
            cfg.memory_width = TFT_WIDTH;   // Maximum width supported by the driver IC
            cfg.memory_height = TFT_HEIGHT; // Maximum height supported by the driver IC
            _panel_instance.config(cfg);
        }

        setPanel(&_panel_instance);
    }

    bool init()
    {
#ifdef CO5300_RESET
        LOG_DEBUG("LGFX_Panel_CO5300::init()");
        lgfx::pinMode(CO5300_RESET, lgfx::pin_mode_t::output);
        lgfx::gpio_hi(CO5300_RESET);
        delay(20);
        lgfx::gpio_lo(CO5300_RESET);
        delay(30);
        lgfx::gpio_hi(CO5300_RESET);
        delay(20);
#endif
        return lgfx::LGFX_Device::init();
    }
};

static LGFX *tft = nullptr;

#endif

#if defined(ST7735S)
#include <LovyanGFX.hpp> // Graphics and font library for ST7735 driver chip

#ifndef TFT_INVERT
#define TFT_INVERT true
#endif

// Panels sharing the bus with a RadioLib radio must set this to 0: once the IDF driver configures
// SPI2 for DMA, the Arduino SPI object's CPU/FIFO transfers stop returning valid data.
#ifndef TFT_DMA_CHANNEL
#define TFT_DMA_CHANNEL SPI_DMA_CH_AUTO
#endif

class LGFX : public lgfx::LGFX_Device
{
    lgfx::Panel_ST7735S _panel_instance;
    lgfx::Bus_SPI _bus_instance;
    lgfx::Light_PWM _light_instance;

  public:
    LGFX(void)
    {
        {
            auto cfg = _bus_instance.config();

            // configure SPI
            cfg.spi_host = ST7735_SPI_HOST; // ESP32-S2,S3,C3 : SPI2_HOST or SPI3_HOST / ESP32 : VSPI_HOST or HSPI_HOST
            cfg.spi_mode = 0;
            cfg.freq_write = SPI_FREQUENCY; // SPI clock for transmission (up to 80MHz, rounded to the value obtained by dividing
                                            // 80MHz by an integer)
            cfg.freq_read = SPI_READ_FREQUENCY; // SPI clock when receiving
            cfg.spi_3wire = false;              // Set to true if reception is done on the MOSI pin
            cfg.use_lock = true;                // Set to true to use transaction locking
            cfg.dma_channel = TFT_DMA_CHANNEL;  // Set DMA channel to use (0=not use DMA / 1=1ch / 2=ch /
                                                // SPI_DMA_CH_AUTO=auto setting)
            cfg.pin_sclk = ST7735_SCK;          // Set SPI SCLK pin number
            cfg.pin_mosi = ST7735_SDA;          // Set SPI MOSI pin number
            cfg.pin_miso = ST7735_MISO;         // Set SPI MISO pin number (-1 = disable)
            cfg.pin_dc = ST7735_RS;             // Set SPI DC pin number (-1 = disable)

            _bus_instance.config(cfg);              // applies the set value to the bus.
            _panel_instance.setBus(&_bus_instance); // set the bus on the panel.
        }

        {                                        // Set the display panel control.
            auto cfg = _panel_instance.config(); // Gets a structure for display panel settings.

            cfg.pin_cs = ST7735_CS;     // Pin number where CS is connected (-1 = disable)
            cfg.pin_rst = ST7735_RESET; // Pin number where RST is connected  (-1 = disable)
            cfg.pin_busy = ST7735_BUSY; // Pin number where BUSY is connected (-1 = disable)

            // The following setting values ​​are general initial values ​​for each panel, so please comment out any
            // unknown items and try them.

            cfg.panel_width = TFT_WIDTH;   // actual displayable width
            cfg.panel_height = TFT_HEIGHT; // actual displayable height
            cfg.offset_x = TFT_OFFSET_X;   // Panel offset amount in X direction
            cfg.offset_y = TFT_OFFSET_Y;   // Panel offset amount in Y direction
            cfg.offset_rotation = 0;       // Rotation direction value offset 0~7 (4~7 is upside down)
            cfg.dummy_read_pixel = 8;      // Number of bits for dummy read before pixel readout
            cfg.dummy_read_bits = 1;       // Number of bits for dummy read before non-pixel data read
            cfg.readable = true;           // Set to true if data can be read
            cfg.invert = TFT_INVERT;       // Set to true if the light/darkness of the panel is reversed
            cfg.rgb_order = false;         // Set to true if the panel's red and blue are swapped
            cfg.dlen_16bit =
                false;             // Set to true for panels that transmit data length in 16-bit units with 16-bit parallel or SPI
            cfg.bus_shared = true; // If the bus is shared with the SD card, set to true (bus control with drawJpgFile etc.)

            // Set the following only when the display is shifted with a driver with a variable number of pixels, such as the
            // ST7735 or ILI9163.
            cfg.memory_width = TFT_WIDTH;   // Maximum width supported by the driver IC
            cfg.memory_height = TFT_HEIGHT; // Maximum height supported by the driver IC
            _panel_instance.config(cfg);
        }

#ifdef TFT_BL
        // Set the backlight control
        {
            auto cfg = _light_instance.config(); // Gets a structure for backlight settings.

            cfg.pin_bl = TFT_BL; // Pin number to which the backlight is connected
            cfg.invert = true;   // true to invert the brightness of the backlight
            // cfg.freq = 44100;    // PWM frequency of backlight
            // cfg.pwm_channel = 1; // PWM channel number to use

            _light_instance.config(cfg);
            _panel_instance.setLight(&_light_instance); // Set the backlight on the panel.
        }
#endif

        setPanel(&_panel_instance);
    }
};

static LGFX *tft = nullptr;

#elif defined(RAK14014)
#include <RAK14014_FT6336U.h>
#include <TFT_eSPI.h>
TFT_eSPI *tft = nullptr;
FT6336U ft6336u;

static uint8_t _rak14014_touch_int = false; // TP interrupt generation flag.
static void rak14014_tpIntHandle(void)
{
    _rak14014_touch_int = true;
}

#elif defined(USE_ARDUINO_GFX)
#include <Arduino_GFX_Library.h>
Arduino_GFX *tft = nullptr;

#elif defined(ST72xx_DE)
#include <LovyanGFX.hpp>
#include <TCA9534.h>
#include <lgfx/v1/platforms/esp32s3/Bus_RGB.hpp>
#include <lgfx/v1/platforms/esp32s3/Panel_RGB.hpp>
TCA9534 ioex;

class LGFX : public lgfx::LGFX_Device
{
    lgfx::Bus_RGB _bus_instance;
    lgfx::Panel_RGB _panel_instance;
    lgfx::Touch_GT911 _touch_instance;

  public:
    const uint16_t screenWidth = TFT_WIDTH;
    const uint16_t screenHeight = TFT_HEIGHT;

    bool init_impl(bool use_reset, bool use_clear) override
    {
        ioex.attach(Wire);
        ioex.setDeviceAddress(0x18);
        ioex.config(1, TCA9534::Config::OUT);
        ioex.config(2, TCA9534::Config::OUT);
        ioex.config(3, TCA9534::Config::OUT);
        ioex.config(4, TCA9534::Config::OUT);

        ioex.output(1, TCA9534::Level::H);
        ioex.output(3, TCA9534::Level::L);
        ioex.output(4, TCA9534::Level::H);

        pinMode(1, OUTPUT);
        digitalWrite(1, LOW);
        ioex.output(2, TCA9534::Level::L);
        delay(20);
        ioex.output(2, TCA9534::Level::H);
        delay(100);
        pinMode(1, INPUT);

        return LGFX_Device::init_impl(use_reset, use_clear);
    }

    LGFX(void)
    {
        {
            auto cfg = _panel_instance.config();

            cfg.memory_width = screenWidth;
            cfg.memory_height = screenHeight;
            cfg.panel_width = screenWidth;
            cfg.panel_height = screenHeight;
            cfg.offset_x = 0;
            cfg.offset_y = 0;
            cfg.offset_rotation = 0;
            _panel_instance.config(cfg);
        }

        {
            auto cfg = _panel_instance.config_detail();
            cfg.use_psram = 0;
            _panel_instance.config_detail(cfg);
        }

        {
            auto cfg = _bus_instance.config();
            cfg.panel = &_panel_instance;
            cfg.pin_d0 = ST72xx_B0;  // B0
            cfg.pin_d1 = ST72xx_B1;  // B1
            cfg.pin_d2 = ST72xx_B2;  // B2
            cfg.pin_d3 = ST72xx_B3;  // B3
            cfg.pin_d4 = ST72xx_B4;  // B4
            cfg.pin_d5 = ST72xx_G0;  // G0
            cfg.pin_d6 = ST72xx_G1;  // G1
            cfg.pin_d7 = ST72xx_G2;  // G2
            cfg.pin_d8 = ST72xx_G3;  // G3
            cfg.pin_d9 = ST72xx_G4;  // G4
            cfg.pin_d10 = ST72xx_G5; // G5
            cfg.pin_d11 = ST72xx_R0; // R0
            cfg.pin_d12 = ST72xx_R1; // R1
            cfg.pin_d13 = ST72xx_R2; // R2
            cfg.pin_d14 = ST72xx_R3; // R3
            cfg.pin_d15 = ST72xx_R4; // R4

            cfg.pin_henable = ST72xx_DE;
            cfg.pin_vsync = ST72xx_VSYNC;
            cfg.pin_hsync = ST72xx_HSYNC;
            cfg.pin_pclk = ST72xx_PCLK;
            cfg.freq_write = 13000000;

#ifdef ST7265_HSYNC_POLARITY
            cfg.hsync_polarity = ST7265_HSYNC_POLARITY;
            cfg.hsync_front_porch = ST7265_HSYNC_FRONT_PORCH; // 8;
            cfg.hsync_pulse_width = ST7265_HSYNC_PULSE_WIDTH; // 4;
            cfg.hsync_back_porch = ST7265_HSYNC_BACK_PORCH;   // 8;

            cfg.vsync_polarity = ST7265_VSYNC_POLARITY;       // 0;
            cfg.vsync_front_porch = ST7265_VSYNC_FRONT_PORCH; // 8;
            cfg.vsync_pulse_width = ST7265_VSYNC_PULSE_WIDTH; // 4;
            cfg.vsync_back_porch = ST7265_VSYNC_BACK_PORCH;   // 8;

            cfg.pclk_idle_high = 1;
            cfg.pclk_active_neg = ST7265_PCLK_ACTIVE_NEG; // 0;
                                                          // cfg.pclk_idle_high = 0;
                                                          // cfg.de_idle_high = 1;
#endif

#ifdef ST7262_HSYNC_POLARITY
            cfg.hsync_polarity = ST7262_HSYNC_POLARITY;
            cfg.hsync_front_porch = ST7262_HSYNC_FRONT_PORCH; // 8;
            cfg.hsync_pulse_width = ST7262_HSYNC_PULSE_WIDTH; // 4;
            cfg.hsync_back_porch = ST7262_HSYNC_BACK_PORCH;   // 8;

            cfg.vsync_polarity = ST7262_VSYNC_POLARITY;       // 0;
            cfg.vsync_front_porch = ST7262_VSYNC_FRONT_PORCH; // 8;
            cfg.vsync_pulse_width = ST7262_VSYNC_PULSE_WIDTH; // 4;
            cfg.vsync_back_porch = ST7262_VSYNC_BACK_PORCH;   // 8;

            cfg.pclk_idle_high = 1;
            cfg.pclk_active_neg = ST7262_PCLK_ACTIVE_NEG; // 0;
                                                          // cfg.pclk_idle_high = 0;
                                                          // cfg.de_idle_high = 1;
#endif

#ifdef SC7277_HSYNC_POLARITY
            cfg.hsync_polarity = SC7277_HSYNC_POLARITY;
            cfg.hsync_front_porch = SC7277_HSYNC_FRONT_PORCH; // 8;
            cfg.hsync_pulse_width = SC7277_HSYNC_PULSE_WIDTH; // 4;
            cfg.hsync_back_porch = SC7277_HSYNC_BACK_PORCH;   // 8;

            cfg.vsync_polarity = SC7277_VSYNC_POLARITY;       // 0;
            cfg.vsync_front_porch = SC7277_VSYNC_FRONT_PORCH; // 8;
            cfg.vsync_pulse_width = SC7277_VSYNC_PULSE_WIDTH; // 4;
            cfg.vsync_back_porch = SC7277_VSYNC_BACK_PORCH;   // 8;

            cfg.pclk_idle_high = 1;
            cfg.pclk_active_neg = SC7277_PCLK_ACTIVE_NEG; // 0;
                                                          // cfg.pclk_idle_high = 0;
                                                          // cfg.de_idle_high = 1;
#endif

            _bus_instance.config(cfg);
        }
        _panel_instance.setBus(&_bus_instance);

        {
            auto cfg = _touch_instance.config();
            cfg.x_min = 0;
            cfg.x_max = TFT_WIDTH;
            cfg.y_min = 0;
            cfg.y_max = TFT_HEIGHT;
            cfg.pin_int = -1;
            cfg.pin_rst = -1;
            cfg.bus_shared = true;
            cfg.offset_rotation = 0;

            cfg.i2c_port = 0;
            cfg.i2c_addr = 0x5D;
            cfg.pin_sda = I2C_SDA;
            cfg.pin_scl = I2C_SCL;
            cfg.freq = 400000;
            _touch_instance.config(cfg);
            _panel_instance.setTouch(&_touch_instance);
        }

        setPanel(&_panel_instance);
    }
};

static LGFX *tft = nullptr;

#elif defined(ILI9488_CS)
#include <LovyanGFX.hpp> // Graphics and font library for ILI9488 driver chip
#ifndef ILI9488_RESET
#define ILI9488_RESET -1
#endif
#ifndef TFT_INVERT
#define TFT_INVERT true
#endif

class LGFX : public lgfx::LGFX_Device
{
    lgfx::Panel_ILI9488 _panel_instance;
    lgfx::Bus_SPI _bus_instance;
    lgfx::Light_PWM _light_instance;
#if defined(MAKERFABS_NOMAD_TERMINAL)
    lgfx::Touch_FT5x06 _touch_instance;
#else
    lgfx::Touch_GT911 _touch_instance;
#endif

  public:
#if defined(MAKERFABS_NOMAD_TERMINAL)
    // Touch init resets the I2C0 peripheral that Wire also drives; restart Wire or its next transfer times out
    bool init_impl(bool use_reset, bool use_clear) override
    {
        bool result = LGFX_Device::init_impl(use_reset, use_clear);
        Wire.end();
        Wire.begin(I2C_SDA, I2C_SCL);
        return result;
    }
#endif
    LGFX(void)
    {
        {
            auto cfg = _bus_instance.config();

            // configure SPI
            cfg.spi_host = ILI9488_SPI_HOST; // ESP32-S2,S3,C3 : SPI2_HOST or SPI3_HOST / ESP32 : VSPI_HOST or HSPI_HOST
            cfg.spi_mode = 0;
            cfg.freq_write = SPI_FREQUENCY; // SPI clock for transmission (up to 80MHz, rounded to the value obtained by dividing
                                            // 80MHz by an integer)
            cfg.freq_read = SPI_READ_FREQUENCY; // SPI clock when receiving
            cfg.spi_3wire = false;              // Set to true if reception is done on the MOSI pin
            cfg.use_lock = true;                // Set to true to use transaction locking
            cfg.dma_channel = SPI_DMA_CH_AUTO;  // SPI_DMA_CH_AUTO; // Set DMA channel to use (0=not use DMA / 1=1ch / 2=ch /
                                                // SPI_DMA_CH_AUTO=auto setting)
            cfg.pin_sclk = ILI9488_SCK;         // Set SPI SCLK pin number
            cfg.pin_mosi = ILI9488_SDA;         // Set SPI MOSI pin number
            cfg.pin_miso = ILI9488_MISO;        // Set SPI MISO pin number (-1 = disable)
            cfg.pin_dc = ILI9488_RS;            // Set SPI DC pin number (-1 = disable)

            _bus_instance.config(cfg);              // applies the set value to the bus.
            _panel_instance.setBus(&_bus_instance); // set the bus on the panel.
        }

        {                                        // Set the display panel control.
            auto cfg = _panel_instance.config(); // Gets a structure for display panel settings.

            cfg.pin_cs = ILI9488_CS;     // Pin number where CS is connected (-1 = disable)
            cfg.pin_rst = ILI9488_RESET; // Pin number where RST is connected  (-1 = disable)
            cfg.pin_busy = -1;           // Pin number where BUSY is connected (-1 = disable)

            // The following setting values ​​are general initial values ​​for each panel, so please comment out any
            // unknown items and try them.

            cfg.memory_width = TFT_WIDTH;              // Maximum width supported by the driver IC
            cfg.memory_height = TFT_HEIGHT;            // Maximum height supported by the driver IC
            cfg.panel_width = TFT_WIDTH;               // actual displayable width
            cfg.panel_height = TFT_HEIGHT;             // actual displayable height
            cfg.offset_x = TFT_OFFSET_X;               // Panel offset amount in X direction
            cfg.offset_y = TFT_OFFSET_Y;               // Panel offset amount in Y direction
            cfg.offset_rotation = TFT_OFFSET_ROTATION; // Rotation direction value offset 0~7 (4~7 is mirrored)
#ifdef TFT_DUMMY_READ_PIXELS
            cfg.dummy_read_pixel = TFT_DUMMY_READ_PIXELS; // Number of bits for dummy read before pixel readout
#else
            cfg.dummy_read_pixel = 9; // Number of bits for dummy read before pixel readout
#endif
            cfg.dummy_read_bits = 1; // Number of bits for dummy read before non-pixel data read
            cfg.readable = true;     // Set to true if data can be read
            cfg.invert = TFT_INVERT; // Set to true if the light/darkness of the panel is reversed
            cfg.rgb_order = false;   // Set to true if the panel's red and blue are swapped
            cfg.dlen_16bit =
                false;             // Set to true for panels that transmit data length in 16-bit units with 16-bit parallel or SPI
            cfg.bus_shared = true; // If the bus is shared with the SD card, set to true (bus control with drawJpgFile etc.)

            // Set the following only when the display is shifted with a driver with a variable number of pixels, such as the
            // ST7735 or ILI9163.
            // cfg.memory_width = TFT_WIDTH;   // Maximum width supported by the driver IC
            // cfg.memory_height = TFT_HEIGHT; // Maximum height supported by the driver IC
            _panel_instance.config(cfg);
        }

#ifdef ILI9488_BL
        // Set the backlight control
        {
            auto cfg = _light_instance.config(); // Gets a structure for backlight settings.

            cfg.pin_bl = ILI9488_BL; // Pin number to which the backlight is connected
            cfg.invert = false;      // true to invert the brightness of the backlight
            // cfg.freq = 44100;    // PWM frequency of backlight
            // cfg.pwm_channel = 1; // PWM channel number to use

            _light_instance.config(cfg);
            _panel_instance.setLight(&_light_instance); // Set the backlight on the panel.
        }
#endif

#if HAS_TOUCHSCREEN
        // Configure settings for touch screen control.
        {
            auto cfg = _touch_instance.config();

            cfg.pin_cs = -1;
            cfg.x_min = 0;
            cfg.x_max = TFT_HEIGHT - 1;
            cfg.y_min = 0;
            cfg.y_max = TFT_WIDTH - 1;
            cfg.pin_int = SCREEN_TOUCH_INT;
#ifdef SCREEN_TOUCH_RST
            cfg.pin_rst = SCREEN_TOUCH_RST;
#endif
            cfg.bus_shared = true;
            cfg.offset_rotation = TFT_OFFSET_ROTATION;
            // cfg.freq = 2500000;

            // I2C
            cfg.i2c_port = TOUCH_I2C_PORT;
            cfg.i2c_addr = TOUCH_SLAVE_ADDRESS;
#ifdef SCREEN_TOUCH_USE_I2C1
            cfg.pin_sda = I2C_SDA1;
            cfg.pin_scl = I2C_SCL1;
#else
            cfg.pin_sda = I2C_SDA;
            cfg.pin_scl = I2C_SCL;
#endif
            // cfg.freq = 400000;
#if defined(MAKERFABS_NOMAD_TERMINAL)
            // FT6236 reports in the panel's native portrait frame, so the panel rotation alone maps it
            cfg.x_max = TFT_WIDTH - 1;
            cfg.y_max = TFT_HEIGHT - 1;
            cfg.offset_rotation = 0;
            cfg.freq = 100000; // shares the 100 kHz sensor bus
#endif

            _touch_instance.config(cfg);
            _panel_instance.setTouch(&_touch_instance);
        }
#endif

        setPanel(&_panel_instance);
    }
};

static LGFX *tft = nullptr;

#elif defined(ST7789_CS) || defined(ST7789P3_PANEL)
#include <LovyanGFX.hpp> // Graphics and font library for ST7735 driver chip
#if defined(HELTEC_V4_TFT) || defined(HELTEC_V4_R8_TFT)
#include "chsc6x.h"
#include "lgfx/v1/Touch.hpp"
namespace lgfx
{
inline namespace v1
{
class TOUCH_CHSC6X : public ITouch
{
  public:
    TOUCH_CHSC6X(void)
    {
        _cfg.i2c_addr = TOUCH_SLAVE_ADDRESS;
        _cfg.x_min = 0;
        _cfg.x_max = 240;
        _cfg.y_min = 0;
        _cfg.y_max = 320;
    };

    bool init(void) override
    {
        if (chsc6xTouch == nullptr) {
#if (TOUCH_I2C_PORT == 1)
            chsc6xTouch = new chsc6x(&Wire1, TOUCH_SDA_PIN, TOUCH_SCL_PIN, TOUCH_INT_PIN, TOUCH_RST_PIN);
#else
            chsc6xTouch = new chsc6x(&Wire, TOUCH_SDA_PIN, TOUCH_SCL_PIN, TOUCH_INT_PIN, TOUCH_RST_PIN);
#endif
        }
        chsc6xTouch->chsc6x_init();
        return true;
    };

    uint_fast8_t getTouchRaw(touch_point_t *tp, uint_fast8_t count) override
    {
        uint16_t raw_x, raw_y;
        if (chsc6xTouch->chsc6x_read_touch_info(&raw_x, &raw_y) == 0) {
            tp[0].x = 320 - 1 - raw_y;
            tp[0].y = 240 - 1 - raw_x;
            tp[0].size = 1;
            tp[0].id = 1;
            return 1;
        }
        tp[0].size = 0;
        return 0;
    };

    void wakeup(void) override {};
    void sleep(void) override {};

  private:
    chsc6x *chsc6xTouch = nullptr;
};
} // namespace v1
} // namespace lgfx
#endif
class LGFX : public lgfx::LGFX_Device
{
#if defined(ST7789P3_PANEL)
    lgfx::Panel_ST7789P3 _panel_instance;
#else
    lgfx::Panel_ST7789 _panel_instance;
#endif
    lgfx::Bus_SPI _bus_instance;
    lgfx::Light_PWM _light_instance;
#if HAS_TOUCHSCREEN
#if defined(T_WATCH_S3) || defined(ELECROW)
    lgfx::Touch_FT5x06 _touch_instance;
#elif defined(HELTEC_V4_TFT) || defined(HELTEC_V4_R8_TFT)
    lgfx::TOUCH_CHSC6X _touch_instance;
#else
    lgfx::Touch_GT911 _touch_instance;
#endif
#endif

  public:
    LGFX(void)
    {
        {
            auto cfg = _bus_instance.config();

            // SPI
            cfg.spi_host = ST7789_SPI_HOST;
            cfg.spi_mode = 0;
            cfg.freq_write = SPI_FREQUENCY; // SPI clock for transmission (up to 80MHz, rounded to the value obtained by dividing
                                            // 80MHz by an integer)
            cfg.freq_read = SPI_READ_FREQUENCY; // SPI clock when receiving
#ifdef SPI_3_WIRE
            cfg.spi_3wire = SPI_3_WIRE;
#else
            cfg.spi_3wire = true; // Set to true if reception is done on the MOSI pin
#endif
            cfg.use_lock = true;               // Set to true to use transaction locking
            cfg.dma_channel = SPI_DMA_CH_AUTO; // SPI_DMA_CH_AUTO; // Set DMA channel to use (0=not use DMA / 1=1ch / 2=ch /
                                               // SPI_DMA_CH_AUTO=auto setting)
            cfg.pin_sclk = ST7789_SCK;         // Set SPI SCLK pin number
            cfg.pin_mosi = ST7789_SDA;         // Set SPI MOSI pin number
            cfg.pin_miso = ST7789_MISO;        // Set SPI MISO pin number (-1 = disable)
            cfg.pin_dc = ST7789_RS;            // Set SPI DC pin number (-1 = disable)

            _bus_instance.config(cfg);              // applies the set value to the bus.
            _panel_instance.setBus(&_bus_instance); // set the bus on the panel.
        }

        {                                        // Set the display panel control.
            auto cfg = _panel_instance.config(); // Gets a structure for display panel settings.

            cfg.pin_cs = ST7789_CS;     // Pin number where CS is connected (-1 = disable)
            cfg.pin_rst = ST7789_RESET; // Pin number where RST is connected  (-1 = disable)
            cfg.pin_busy = ST7789_BUSY; // Pin number where BUSY is connected (-1 = disable)

            // The following setting values ​​are general initial values ​​for each panel, so please comment out any
            // unknown items and try them.
#if defined(T_WATCH_S3)
            cfg.panel_width = 240;
            cfg.panel_height = 240;
            cfg.memory_width = 240;
            cfg.memory_height = 320;
            cfg.offset_x = 0;
            cfg.offset_y = 0;        // No vertical shift needed - panel is top-aligned
            cfg.offset_rotation = 2; // Rotate 180° to correct upside-down layout
#else
            cfg.memory_width = TFT_WIDTH;              // Maximum width supported by the driver IC
            cfg.memory_height = TFT_HEIGHT;            // Maximum height supported by the driver IC
            cfg.panel_width = TFT_WIDTH;               // actual displayable width
            cfg.panel_height = TFT_HEIGHT;             // actual displayable height
            cfg.offset_x = TFT_OFFSET_X;               // Panel offset amount in X direction
            cfg.offset_y = TFT_OFFSET_Y;               // Panel offset amount in Y direction
            cfg.offset_rotation = TFT_OFFSET_ROTATION; // Rotation direction value offset 0~7 (4~7 is mirrored)
#endif
#ifdef TFT_DUMMY_READ_PIXELS
            cfg.dummy_read_pixel = TFT_DUMMY_READ_PIXELS; // Number of bits for dummy read before pixel readout
#else
            cfg.dummy_read_pixel = 9; // Number of bits for dummy read before pixel readout
#endif
            cfg.dummy_read_bits = 1; // Number of bits for dummy read before non-pixel data read
            cfg.readable = true;     // Set to true if data can be read
            cfg.invert = true;       // Set to true if the light/darkness of the panel is reversed
            cfg.rgb_order = false;   // Set to true if the panel's red and blue are swapped
            cfg.dlen_16bit =
                false; // Set to true for panels that transmit data length in 16-bit units with 16-bit parallel or SPI
#if defined(HAS_SDCARD)
            cfg.bus_shared = true; // If the bus is shared with the SD card, set to true (bus control with drawJpgFile etc.)
#else
            cfg.bus_shared = false;
#endif
            // Set the following only when the display is shifted with a driver with a variable number of pixels, such as the
            // ST7735 or ILI9163.
            // cfg.memory_width = TFT_WIDTH;   // Maximum width supported by the driver IC
            // cfg.memory_height = TFT_HEIGHT; // Maximum height supported by the driver IC
            _panel_instance.config(cfg);
        }

#ifdef ST7789_BL
        // Set the backlight control. (delete if not necessary)
        {
            auto cfg = _light_instance.config(); // Gets a structure for backlight settings.

            cfg.pin_bl = ST7789_BL; // Pin number to which the backlight is connected
            cfg.invert = false;     // true to invert the brightness of the backlight
            // cfg.pwm_channel = 0;

            _light_instance.config(cfg);
            _panel_instance.setLight(&_light_instance); // Set the backlight on the panel.
        }
#endif

#if HAS_TOUCHSCREEN
        // Configure settings for touch screen control.
        {
            auto cfg = _touch_instance.config();

            cfg.pin_cs = -1;
            cfg.x_min = 0;
            cfg.x_max = TFT_HEIGHT - 1;
            cfg.y_min = 0;
            cfg.y_max = TFT_WIDTH - 1;
            cfg.pin_int = SCREEN_TOUCH_INT;
#ifdef SCREEN_TOUCH_RST
            cfg.pin_rst = SCREEN_TOUCH_RST;
#endif
            cfg.bus_shared = true;
            cfg.offset_rotation = TFT_OFFSET_ROTATION;
            // cfg.freq = 2500000;

            // I2C
            cfg.i2c_port = TOUCH_I2C_PORT;
            cfg.i2c_addr = TOUCH_SLAVE_ADDRESS;
#ifdef SCREEN_TOUCH_USE_I2C1
            cfg.pin_sda = I2C_SDA1;
            cfg.pin_scl = I2C_SCL1;
#else
            cfg.pin_sda = I2C_SDA;
            cfg.pin_scl = I2C_SCL;
#endif
            // cfg.freq = 400000;

            _touch_instance.config(cfg);
            _panel_instance.setTouch(&_touch_instance);
        }
#endif

        setPanel(&_panel_instance); // Sets the panel to use.
    }
};

static LGFX *tft = nullptr;

#elif defined(ST7796_CS)
#include <LovyanGFX.hpp> // Graphics and font library for ST7796 driver chip

class LGFX : public lgfx::LGFX_Device
{
    lgfx::Panel_ST7796 _panel_instance;
    lgfx::Bus_SPI _bus_instance;
    lgfx::Light_PWM _light_instance;

  public:
    LGFX(void)
    {
        {
            auto cfg = _bus_instance.config();

            // SPI
            cfg.spi_host = ST7796_SPI_HOST;
            cfg.spi_mode = 0;
            cfg.freq_write = SPI_FREQUENCY; // SPI clock for transmission (up to 80MHz, rounded to the value obtained by dividing
                                            // 80MHz by an integer)
            cfg.freq_read = SPI_READ_FREQUENCY; // SPI clock when receiving
            cfg.spi_3wire = false;
            cfg.use_lock = true;               // Set to true to use transaction locking
            cfg.dma_channel = SPI_DMA_CH_AUTO; // SPI_DMA_CH_AUTO; // Set DMA channel to use (0=not use DMA / 1=1ch / 2=ch /
                                               // SPI_DMA_CH_AUTO=auto setting)
            cfg.pin_sclk = ST7796_SCK;         // Set SPI SCLK pin number
            cfg.pin_mosi = ST7796_SDA;         // Set SPI MOSI pin number
            cfg.pin_miso = ST7796_MISO;        // Set SPI MISO pin number (-1 = disable)
            cfg.pin_dc = ST7796_RS;            // Set SPI DC pin number (-1 = disable)

            _bus_instance.config(cfg);              // applies the set value to the bus.
            _panel_instance.setBus(&_bus_instance); // set the bus on the panel.
        }

        {                                        // Set the display panel control.
            auto cfg = _panel_instance.config(); // Gets a structure for display panel settings.

            cfg.pin_cs = ST7796_CS;     // Pin number where CS is connected (-1 = disable)
            cfg.pin_rst = ST7796_RESET; // Pin number where RST is connected  (-1 = disable)
            cfg.pin_busy = ST7796_BUSY; // Pin number where BUSY is connected (-1 = disable)

            // cfg.memory_width = TFT_WIDTH;              // Maximum width supported by the driver IC
            // cfg.memory_height = TFT_HEIGHT;            // Maximum height supported by the driver IC
            cfg.panel_width = TFT_WIDTH;               // actual displayable width
            cfg.panel_height = TFT_HEIGHT;             // actual displayable height
            cfg.offset_x = TFT_OFFSET_X;               // Panel offset amount in X direction
            cfg.offset_y = TFT_OFFSET_Y;               // Panel offset amount in Y direction
            cfg.offset_rotation = TFT_OFFSET_ROTATION; // Rotation direction value offset 0~7 (4~7 is mirrored)
#ifdef TFT_DUMMY_READ_PIXELS
            cfg.dummy_read_pixel = TFT_DUMMY_READ_PIXELS; // Number of bits for dummy read before pixel readout
#else
            cfg.dummy_read_pixel = 8; // Number of bits for dummy read before pixel readout
#endif
            cfg.dummy_read_bits = 1; // Number of bits for dummy read before non-pixel data read
            cfg.readable = true;     // Set to true if data can be read
            cfg.invert = true;       // Set to true if the light/darkness of the panel is reversed
            cfg.rgb_order = false;   // Set to true if the panel's red and blue are swapped
            cfg.dlen_16bit =
                false;             // Set to true for panels that transmit data length in 16-bit units with 16-bit parallel or SPI
            cfg.bus_shared = true; // If the bus is shared with the SD card, set to true (bus control with drawJpgFile etc.)

            _panel_instance.config(cfg);
        }

#ifdef ST7796_BL
        // Set the backlight control. (delete if not necessary)
        {
            auto cfg = _light_instance.config(); // Gets a structure for backlight settings.

            cfg.pin_bl = ST7796_BL; // Pin number to which the backlight is connected
            cfg.invert = false;     // true to invert the brightness of the backlight
            cfg.freq = 44100;
            cfg.pwm_channel = 7;

            _light_instance.config(cfg);
            _panel_instance.setLight(&_light_instance); // Set the backlight on the panel.
        }
#endif

        setPanel(&_panel_instance); // Sets the panel to use.
    }
};

static LGFX *tft = nullptr;

#elif defined(SEEED_WIO_TRACKER_L2) // Inline LGFX: NV3031B panel + SPI3 + GT911 touch + LP5814 backlight

#include <LovyanGFX.hpp>

// LP5814 4-channel LED driver (backlight), I2C 0x2C
class Wio_Tracker_Light : public lgfx::v1::ILight
{
    static constexpr uint8_t REG_DEVICE_CONFIG0 = 0x00;
    static constexpr uint8_t REG_MAX_CURRENT = 0x01;
    static constexpr uint8_t REG_ENABLE_CONTROL = 0x02;
    static constexpr uint8_t REG_DIM_MODE = 0x04;
    static constexpr uint8_t REG_ENGINE_MODE = 0x05;
    static constexpr uint8_t REG_UPDATE = 0x0F;
    static constexpr uint8_t REG_LED0_DC = 0x14;
    static constexpr uint8_t REG_LED0_PWM = 0x18;

  public:
    struct config_t {
        uint8_t brightness = 153;
    }; // 60%

    const config_t &config(void) const { return _cfg; }
    void config(const config_t &cfg) { _cfg = cfg; }

    bool init(uint8_t brightness) override
    {
        Wire.beginTransmission(0x2c);
        if (Wire.endTransmission() != 0) {
            LOG_ERROR("LP5814 not found at 0x2c");
            return false;
        }
        bool result = true;
        result &= writeReg(REG_DEVICE_CONFIG0, 0x01); // chip enable
        result &= writeReg(REG_MAX_CURRENT, 0x01);    // 51 mA max current
        result &= writeReg(REG_ENABLE_CONTROL, 0x00); // disable outputs while configuring
        result &= writeReg(REG_DIM_MODE, 0x4E);       // dim mode config
        result &= writeReg(REG_ENGINE_MODE, 0xF0);    // engine mode config
        // Set DC current for all 4 channels (registers 0x14..0x17)
        for (uint8_t i = 0; i < 4; i++) {
            result &= writeReg(REG_LED0_DC + i, 200);
        }
        result &= writeReg(REG_ENABLE_CONTROL, 0x0F); // enable all 4 channels
        result &= writeReg(REG_UPDATE, 0x55);         // latch parameters (LP5814 requires 0x55)
        delay(5);                                     // LP5814 engine startup settling time

        setBrightness(brightness);
        return result;
    }

    void setBrightness(uint8_t brightness) override
    {
        // Write PWM to all 4 channels (registers 0x18..0x1B).
        for (uint8_t i = 0; i < 4; i++) {
            writeReg(REG_LED0_PWM + i, brightness);
        }
        _cfg.brightness = brightness;
    }

    uint8_t getBrightness(void) const { return _cfg.brightness; }
    virtual ~Wio_Tracker_Light(void) = default;

  private:
    bool writeReg(uint8_t reg, uint8_t value)
    {
        Wire.beginTransmission(0x2c);
        Wire.write(reg);
        Wire.write(value);
        uint8_t error = Wire.endTransmission();
        if (error != 0) {
            LOG_ERROR("LP5814 write reg 0x%02x failed: %d", reg, error);
            return false;
        }
        return true;
    }
    config_t _cfg;
};

class LGFX : public lgfx::LGFX_Device
{
    lgfx::Panel_NV3031B _panel_instance;
    lgfx::Bus_SPI _bus_instance;
    lgfx::Touch_GT911 _touch_instance;
    Wio_Tracker_Light _light_instance;

  public:
    const uint32_t screenWidth = 320;
    const uint32_t screenHeight = 240;

    bool hasButton(void) { return true; }

    bool init_impl(bool use_reset, bool use_clear) override
    {
        _light_instance.init(_light_instance.config().brightness);
        bool result = LGFX_Device::init_impl(use_reset, use_clear);
        // GT911 probe leaves I2C BUSY flag stuck; reset peripheral for LP5814 setBrightness
        Wire.end();
        Wire.begin(47, 48);
        Wire.setClock(100000);
        return result;
    }

    lgfx::ILight *light(void) const { return (lgfx::ILight *)&_light_instance; }

    LGFX(void)
    {
        // Bus: SPI3 quad pins (mode 3, 75 MHz write / 16 MHz read)
        {
            auto cfg = _bus_instance.config();
            cfg.spi_host = SPI3_HOST;
            cfg.spi_mode = 3;
            cfg.freq_write = 75000000;
            cfg.freq_read = 16000000;
            cfg.pin_sclk = 42;
            cfg.pin_io0 = 41;
            cfg.pin_io1 = 40;
            cfg.pin_io2 = 39;
            cfg.pin_io3 = 38;
            _bus_instance.config(cfg);
            _panel_instance.setBus(&_bus_instance);
        }
        // Panel: NV3031B (CS=46)
        {
            auto cfg = _panel_instance.config();
            cfg.pin_cs = 46;
            cfg.pin_rst = -1;
            cfg.pin_busy = -1;
            cfg.panel_width = screenHeight; // NV3031B native: 240 wide × 320 tall
            cfg.panel_height = screenWidth;
            cfg.memory_width = screenHeight;
            cfg.memory_height = screenWidth;
            cfg.offset_x = 0;
            cfg.offset_y = 0;
            cfg.offset_rotation = 1; // Landscape with setRotation(0); matches MUI
            cfg.invert = true;       // NV3031B requires invert, otherwise screen shows green grid
            cfg.rgb_order = true;
            cfg.dlen_16bit = false;
            cfg.bus_shared = false;
            _panel_instance.config(cfg);
        }
        // Touch: GT911 (I2C 0x5D on SDA=47 SCL=48)
        {
            auto cfg = _touch_instance.config();
            cfg.pin_cs = -1;
            cfg.x_min = 0;
            cfg.x_max = screenHeight - 1;
            cfg.y_min = 0;
            cfg.y_max = screenWidth - 1;
            cfg.pin_int = -1;
            cfg.offset_rotation = 2;
            cfg.i2c_port = 0;
            cfg.i2c_addr = 0x5D;
            cfg.pin_sda = 47;
            cfg.pin_scl = 48;
            cfg.bus_shared = false;
            cfg.freq = 100000;
            _touch_instance.config(cfg);
            _panel_instance.setTouch(&_touch_instance);
        }
        _panel_instance.setLight(&_light_instance);
        setPanel(&_panel_instance);
    }

    void sleep(void)
    {
        _panel->setSleep(true);
        _light_instance.setBrightness(0);
    }

    void wakeup(void)
    {
        _panel->setSleep(false);
        _light_instance.setBrightness(_light_instance.config().brightness);
    }
};

static LGFX *tft = nullptr;

#elif defined(ILI9341_DRIVER) || defined(ILI9342_DRIVER)

#include <LovyanGFX.hpp> // Graphics and font library for ILI9341/ILI9342 driver chip

#if defined(ILI9341_BACKLIGHT_EN) && !defined(TFT_BL)
#define TFT_BL ILI9341_BACKLIGHT_EN
#endif

class LGFX : public lgfx::LGFX_Device
{
#if defined(ILI9341_DRIVER)
    lgfx::Panel_ILI9341 _panel_instance;
#elif defined(ILI9342_DRIVER)
    lgfx::Panel_ILI9342 _panel_instance;
#endif
    lgfx::Bus_SPI _bus_instance;
    lgfx::Light_PWM _light_instance;

  public:
    LGFX(void)
    {
        {
            auto cfg = _bus_instance.config();

            // configure SPI
#if defined(ILI9341_DRIVER)
            cfg.spi_host = ILI9341_SPI_HOST; // ESP32-S2,S3,C3 : SPI2_HOST or SPI3_HOST / ESP32 : VSPI_HOST or HSPI_HOST
#elif defined(ILI9342_DRIVER)
            cfg.spi_host = ILI9342_SPI_HOST; // ESP32-S2,S3,C3 : SPI2_HOST or SPI3_HOST / ESP32 : VSPI_HOST or HSPI_HOST
#endif
            cfg.spi_mode = 0;
            cfg.freq_write = SPI_FREQUENCY; // SPI clock for transmission (up to 80MHz, rounded to the value obtained by dividing
                                            // 80MHz by an integer)
            cfg.freq_read = SPI_READ_FREQUENCY; // SPI clock when receiving
            cfg.spi_3wire = false;              // Set to true if reception is done on the MOSI pin
            cfg.use_lock = true;                // Set to true to use transaction locking
            cfg.dma_channel = SPI_DMA_CH_AUTO;  // SPI_DMA_CH_AUTO; // Set DMA channel to use (0=not use DMA / 1=1ch / 2=ch /
                                                // SPI_DMA_CH_AUTO=auto setting)
            cfg.pin_sclk = TFT_SCLK;            // Set SPI SCLK pin number
            cfg.pin_mosi = TFT_MOSI;            // Set SPI MOSI pin number
            cfg.pin_miso = TFT_MISO;            // Set SPI MISO pin number (-1 = disable)
            cfg.pin_dc = TFT_DC;                // Set SPI DC pin number (-1 = disable)

            _bus_instance.config(cfg);              // applies the set value to the bus.
            _panel_instance.setBus(&_bus_instance); // set the bus on the panel.
        }

        {                                        // Set the display panel control.
            auto cfg = _panel_instance.config(); // Gets a structure for display panel settings.

            cfg.pin_cs = TFT_CS;     // Pin number where CS is connected (-1 = disable)
            cfg.pin_rst = TFT_RST;   // Pin number where RST is connected  (-1 = disable)
            cfg.pin_busy = TFT_BUSY; // Pin number where BUSY is connected (-1 = disable)

            // The following setting values ​​are general initial values ​​for each panel, so please comment out any
            // unknown items and try them.

            cfg.panel_width = TFT_WIDTH;   // actual displayable width
            cfg.panel_height = TFT_HEIGHT; // actual displayable height
            cfg.offset_x = TFT_OFFSET_X;   // Panel offset amount in X direction
            cfg.offset_y = TFT_OFFSET_Y;   // Panel offset amount in Y direction
            cfg.offset_rotation = 0;       // Rotation direction value offset 0~7 (4~7 is upside down)
            cfg.dummy_read_pixel = 8;      // Number of bits for dummy read before pixel readout
            cfg.dummy_read_bits = 1;       // Number of bits for dummy read before non-pixel data read
            cfg.readable = true;           // Set to true if data can be read
            cfg.invert = false;            // Set to true if the light/darkness of the panel is reversed
            cfg.rgb_order = false;         // Set to true if the panel's red and blue are swapped
            cfg.dlen_16bit =
                false;             // Set to true for panels that transmit data length in 16-bit units with 16-bit parallel or SPI
            cfg.bus_shared = true; // If the bus is shared with the SD card, set to true (bus control with drawJpgFile etc.)

            // Set the following only when the display is shifted with a driver with a variable number of pixels, such as the
            // ST7735 or ILI9163.
            cfg.memory_width = TFT_WIDTH;   // Maximum width supported by the driver IC
            cfg.memory_height = TFT_HEIGHT; // Maximum height supported by the driver IC
            _panel_instance.config(cfg);
        }

#ifdef TFT_BL
        // Set the backlight control
        {
            auto cfg = _light_instance.config(); // Gets a structure for backlight settings.

            cfg.pin_bl = TFT_BL; // Pin number to which the backlight is connected
            cfg.invert = false;  // true to invert the brightness of the backlight
            // cfg.freq = 44100;    // PWM frequency of backlight
            // cfg.pwm_channel = 1; // PWM channel number to use

            _light_instance.config(cfg);
            _panel_instance.setLight(&_light_instance); // Set the backlight on the panel.
        }
#endif

        setPanel(&_panel_instance);
    }
};

static LGFX *tft = nullptr;

#elif defined(ST7735_CS)
#include <TFT_eSPI.h> // Graphics and font library for ILI9342 driver chip

static TFT_eSPI *tft = nullptr; // Invoke library, pins defined in User_Setup.h
#elif ARCH_PORTDUINO
#include "Panel_sdl.hpp"
#include <LovyanGFX.hpp> // Graphics and font library for ST7735 driver chip

class LGFX : public lgfx::LGFX_Device
{
    lgfx::Bus_SPI _bus_instance;

    lgfx::ITouch *_touch_instance = nullptr;

  public:
    lgfx::Panel_Device *_panel_instance;

    LGFX(void)
    {
        if (portduino_config.displayPanel == st7789)
            _panel_instance = new lgfx::Panel_ST7789;
        else if (portduino_config.displayPanel == st7735)
            _panel_instance = new lgfx::Panel_ST7735;
        else if (portduino_config.displayPanel == st7735s)
            _panel_instance = new lgfx::Panel_ST7735S;
        else if (portduino_config.displayPanel == st7796)
            _panel_instance = new lgfx::Panel_ST7796;
        else if (portduino_config.displayPanel == ili9341)
            _panel_instance = new lgfx::Panel_ILI9341;
        else if (portduino_config.displayPanel == ili9342)
            _panel_instance = new lgfx::Panel_ILI9342;
        else if (portduino_config.displayPanel == ili9488)
            _panel_instance = new lgfx::Panel_ILI9488;
        else if (portduino_config.displayPanel == hx8357d)
            _panel_instance = new lgfx::Panel_HX8357D;
#if defined(SDL_h_)

        else if (portduino_config.displayPanel == x11)
            _panel_instance = new lgfx::Panel_sdl;
#endif
        else {
            _panel_instance = new lgfx::Panel_NULL;
            LOG_ERROR("Unknown display panel configured");
        }

        auto buscfg = _bus_instance.config();
        buscfg.spi_mode = 0;
        buscfg.spi_host = portduino_config.display_spi_dev_int;

        buscfg.pin_dc = portduino_config.displayDC.pin; // Set SPI DC pin number (-1 = disable)

        _bus_instance.config(buscfg); // applies the set value to the bus.
        if (portduino_config.displayPanel != x11)
            _panel_instance->setBus(&_bus_instance); // set the bus on the panel.

        auto cfg = _panel_instance->config(); // Gets a structure for display panel settings.
        LOG_DEBUG("Width: %d, Height: %d", portduino_config.displayWidth, portduino_config.displayHeight);
        cfg.pin_cs = portduino_config.displayCS.pin; // Pin number where CS is connected (-1 = disable)
        cfg.pin_rst = portduino_config.displayReset.pin;
        if (portduino_config.displayRotate) {
            cfg.panel_width = portduino_config.displayHeight; // actual displayable width
            cfg.panel_height = portduino_config.displayWidth; // actual displayable height
        } else {
            cfg.panel_width = portduino_config.displayWidth;   // actual displayable width
            cfg.panel_height = portduino_config.displayHeight; // actual displayable height
        }
        cfg.offset_x = portduino_config.displayOffsetX;             // Panel offset amount in X direction
        cfg.offset_y = portduino_config.displayOffsetY;             // Panel offset amount in Y direction
        cfg.offset_rotation = portduino_config.displayOffsetRotate; // Rotation direction value offset 0~7 (4~7 is mirrored)
        cfg.invert = portduino_config.displayInvert;                // Set to true if the light/darkness of the panel is reversed

        _panel_instance->config(cfg);

        // Configure settings for touch  control.
        if (portduino_config.touchscreenModule) {
            if (portduino_config.touchscreenModule == xpt2046) {
                _touch_instance = new lgfx::Touch_XPT2046;
            } else if (portduino_config.touchscreenModule == stmpe610) {
                _touch_instance = new lgfx::Touch_STMPE610;
            } else if (portduino_config.touchscreenModule == ft5x06) {
                _touch_instance = new lgfx::Touch_FT5x06;
            }
            // Not every module in the config enum has a branch above (gt911 is handled by the
            // color-UI path in tftSetup.cpp), so the pointer can legitimately still be null here.
            if (_touch_instance) {
                auto touch_cfg = _touch_instance->config();

                touch_cfg.pin_cs = portduino_config.touchscreenCS.pin;
                touch_cfg.x_min = 0;
                touch_cfg.x_max = portduino_config.displayHeight - 1;
                touch_cfg.y_min = 0;
                touch_cfg.y_max = portduino_config.displayWidth - 1;
                touch_cfg.pin_int = portduino_config.touchscreenIRQ.pin;
                touch_cfg.bus_shared = true;
                touch_cfg.offset_rotation = portduino_config.touchscreenRotate;
                if (portduino_config.touchscreenI2CAddr != -1) {
                    touch_cfg.i2c_addr = portduino_config.touchscreenI2CAddr;
                } else {
                    touch_cfg.spi_host = portduino_config.touchscreen_spi_dev_int;
                }

                _touch_instance->config(touch_cfg);
                _panel_instance->setTouch(_touch_instance);
            }
        }
#if defined(SDL_h_)
        if (portduino_config.displayPanel == x11) {
            lgfx::Panel_sdl *sdl_panel_ = (lgfx::Panel_sdl *)_panel_instance;
            sdl_panel_->setup();
            sdl_panel_->addKeyCodeMapping(SDLK_RETURN, SDL_SCANCODE_KP_ENTER);
        }
#endif
        setPanel(_panel_instance); // Sets the panel to use.
    }
};

static LGFX *tft = nullptr;

#elif defined(HX8357_CS)
#include <LovyanGFX.hpp> // Graphics and font library for HX8357 driver chip

class LGFX : public lgfx::LGFX_Device
{
    lgfx::Panel_HX8357D _panel_instance;
    lgfx::Bus_SPI _bus_instance;
#if defined(USE_XPT2046)
    lgfx::Touch_XPT2046 _touch_instance;
#endif

  public:
    LGFX(void)
    {
        // Panel_HX8357D
        {
            // configure SPI
            auto cfg = _bus_instance.config();

            cfg.spi_host = HX8357_SPI_HOST;
            cfg.spi_mode = 0;
            cfg.freq_write = SPI_FREQUENCY; // SPI clock for transmission (up to 80MHz, rounded to the value obtained by dividing
                                            // 80MHz by an integer)
            cfg.freq_read = SPI_READ_FREQUENCY; // SPI clock when receiving
            cfg.spi_3wire = false;              // Set to true if reception is done on the MOSI pin
            cfg.use_lock = true;                // Set to true to use transaction locking
            cfg.dma_channel = SPI_DMA_CH_AUTO;  // SPI_DMA_CH_AUTO; // Set DMA channel to use (0=not use DMA / 1=1ch / 2=ch /
                                                // SPI_DMA_CH_AUTO=auto setting)
            cfg.pin_sclk = HX8357_SCK;          // Set SPI SCLK pin number
            cfg.pin_mosi = HX8357_MOSI;         // Set SPI MOSI pin number
            cfg.pin_miso = HX8357_MISO;         // Set SPI MISO pin number (-1 = disable)
            cfg.pin_dc = HX8357_RS;             // Set SPI DC pin number (-1 = disable)

            _bus_instance.config(cfg);              // applies the set value to the bus.
            _panel_instance.setBus(&_bus_instance); // set the bus on the panel.
        }
        {
            // Set the display panel control.
            auto cfg = _panel_instance.config(); // Gets a structure for display panel settings.

            cfg.pin_cs = HX8357_CS;     // Pin number where CS is connected (-1 = disable)
            cfg.pin_rst = HX8357_RESET; // Pin number where RST is connected  (-1 = disable)
            cfg.pin_busy = HX8357_BUSY; // Pin number where BUSY is connected (-1 = disable)

            cfg.panel_width = TFT_WIDTH;               // actual displayable width
            cfg.panel_height = TFT_HEIGHT;             // actual displayable height
            cfg.offset_x = TFT_OFFSET_X;               // Panel offset amount in X direction
            cfg.offset_y = TFT_OFFSET_Y;               // Panel offset amount in Y direction
            cfg.offset_rotation = TFT_OFFSET_ROTATION; // Rotation direction value offset 0~7 (4~7 is upside down)
            cfg.dummy_read_pixel = 8;                  // Number of bits for dummy read before pixel readout
            cfg.dummy_read_bits = 1;                   // Number of bits for dummy read before non-pixel data read
            cfg.readable = true;                       // Set to true if data can be read
            cfg.invert = TFT_INVERT;                   // Set to true if the light/darkness of the panel is reversed
            cfg.rgb_order = false;                     // Set to true if the panel's red and blue are swapped
            cfg.dlen_16bit = false;
            cfg.bus_shared = true; // If the bus is shared with the SD card, set to true (bus control with drawJpgFile etc.)

            _panel_instance.config(cfg);
        }
#if defined(USE_XPT2046)
        {
            // Configure settings for touch control.
            auto touch_cfg = _touch_instance.config();

            touch_cfg.pin_cs = TOUCH_CS;
            touch_cfg.x_min = 0;
            touch_cfg.x_max = TFT_HEIGHT - 1;
            touch_cfg.y_min = 0;
            touch_cfg.y_max = TFT_WIDTH - 1;
            touch_cfg.pin_int = -1;
            touch_cfg.bus_shared = true;
            touch_cfg.offset_rotation = 1;

            _touch_instance.config(touch_cfg);
            _panel_instance.setTouch(&_touch_instance);
        }
#endif
        setPanel(&_panel_instance);
    }
};

static LGFX *tft = nullptr;

#elif defined(ST7701_CS)
#include <LovyanGFX.hpp> // Graphics and font library for ST7701 driver chip
#include <lgfx/v1/platforms/esp32s3/Bus_RGB.hpp>
#include <lgfx/v1/platforms/esp32s3/Panel_RGB.hpp>

class PanelInit_ST7701 : public lgfx::Panel_ST7701
{
  public:
    const uint8_t *getInitCommands(uint8_t listno) const override
    {
        // 180 degree hw rotation: vertical flip, horizontal flip
        static constexpr const uint8_t list1[] = {0x36, 1,   0x10,                         // MADCTL for vertical flip
                                                  0xFF, 5,   0x77, 0x01, 0x00, 0x00, 0x10, // Command2 BK0 SEL
                                                  0xC7, 1,   0x04, // SDIR: X-direction Control (Horizontal Flip)
                                                  0xFF, 5,   0x77, 0x01, 0x00, 0x00, 0x00, // Command2 BK0 DIS
                                                  0xFF, 0xFF};
        switch (listno) {
        case 1:
            return list1;
        default:
            return lgfx::Panel_ST7701::getInitCommands(listno);
        }
    }
};

#ifdef SENSECAP_INDICATOR
#include "lgfx/v1/Touch.hpp"
#include <Wire.h>
namespace lgfx
{
inline namespace v1
{
// FT6336U over Wire: Touch_FT5x06 brings its own I2C code onto the bus the core's IO expander task uses, and lost
// expander writes (the panel and radio chip selects) leave the panel dark behind a lit backlight
class Touch_FT6336_Wire : public ITouch
{
  public:
    bool init(void) override
    {
        // Arduino's calls, not lgfx's: the core routes expander pins (SCREEN_TOUCH_RST is one)
        if (!_resetDone && _cfg.pin_rst >= 0) {
            ::pinMode(_cfg.pin_rst, OUTPUT);
            ::digitalWrite(_cfg.pin_rst, LOW);
            ::delay(10);
            ::digitalWrite(_cfg.pin_rst, HIGH);
            ::delay(300); // FT6336U start-up time before it answers on I2C
        }
        _resetDone = true;
        return true;
    }

    uint_fast8_t getTouchRaw(touch_point_t *tp, uint_fast8_t count) override
    {
        if (count == 0)
            return 0;
        // TD_STATUS, then P1_XH, P1_XL, P1_YH, P1_YL
        uint8_t buf[5];
        Wire.beginTransmission(_cfg.i2c_addr);
        Wire.write(0x02);
        if (Wire.endTransmission(false) != 0 || Wire.requestFrom((uint8_t)_cfg.i2c_addr, (uint8_t)sizeof(buf)) != sizeof(buf))
            return 0;
        for (auto &b : buf)
            b = Wire.read();
        const uint8_t touches = buf[0] & 0x0F;
        if (touches == 0 || touches > 2) // 0x0F until the controller has a reading
            return 0;
        tp[0].x = ((buf[1] & 0x0F) << 8) | buf[2];
        tp[0].y = ((buf[3] & 0x0F) << 8) | buf[4];
        tp[0].size = 1;
        tp[0].id = buf[3] >> 4;
        return 1;
    }

    void wakeup(void) override {}
    void sleep(void) override {}

  private:
    bool _resetDone = false;
};
} // namespace v1
} // namespace lgfx
#endif

class LGFX : public lgfx::LGFX_Device
{
    PanelInit_ST7701 _panel_instance;
    lgfx::Bus_RGB _bus_instance;
    lgfx::Light_PWM _light_instance;
#ifdef SENSECAP_INDICATOR
    lgfx::Touch_FT6336_Wire _touch_instance;
#else
    lgfx::Touch_FT5x06 _touch_instance;
#endif

  public:
    LGFX(void)
    {
        {
            auto cfg = _panel_instance.config();
            cfg.memory_width = 800;
            cfg.memory_height = 480;
            cfg.panel_width = TFT_WIDTH;
            cfg.panel_height = TFT_HEIGHT;
            cfg.offset_x = TFT_OFFSET_X;
            cfg.offset_y = TFT_OFFSET_Y;
            _panel_instance.config(cfg);
        }

        {
            auto cfg = _panel_instance.config_detail();
            cfg.pin_cs = ST7701_CS;
            cfg.pin_sclk = ST7701_SCK;
            cfg.pin_mosi = ST7701_SDA;
            // cfg.use_psram = 1;
            _panel_instance.config_detail(cfg);
        }

        {
            auto cfg = _bus_instance.config();
            cfg.panel = &_panel_instance;
#ifdef SENSECAP_INDICATOR
            cfg.pin_d0 = GPIO_NUM_15; // B0
            cfg.pin_d1 = GPIO_NUM_14; // B1
            cfg.pin_d2 = GPIO_NUM_13; // B2
            cfg.pin_d3 = GPIO_NUM_12; // B3
            cfg.pin_d4 = GPIO_NUM_11; // B4

            cfg.pin_d5 = GPIO_NUM_10; // G0
            cfg.pin_d6 = GPIO_NUM_9;  // G1
            cfg.pin_d7 = GPIO_NUM_8;  // G2
            cfg.pin_d8 = GPIO_NUM_7;  // G3
            cfg.pin_d9 = GPIO_NUM_6;  // G4
            cfg.pin_d10 = GPIO_NUM_5; // G5

            cfg.pin_d11 = GPIO_NUM_4; // R0
            cfg.pin_d12 = GPIO_NUM_3; // R1
            cfg.pin_d13 = GPIO_NUM_2; // R2
            cfg.pin_d14 = GPIO_NUM_1; // R3
            cfg.pin_d15 = GPIO_NUM_0; // R4

            cfg.pin_henable = GPIO_NUM_18;
            cfg.pin_vsync = GPIO_NUM_17;
            cfg.pin_hsync = GPIO_NUM_16;
            cfg.pin_pclk = GPIO_NUM_21;
            cfg.freq_write = 12000000;

            cfg.hsync_polarity = 0;
            cfg.hsync_front_porch = 10;
            cfg.hsync_pulse_width = 8;
            cfg.hsync_back_porch = 50;

            cfg.vsync_polarity = 0;
            cfg.vsync_front_porch = 10;
            cfg.vsync_pulse_width = 8;
            cfg.vsync_back_porch = 20;

            cfg.pclk_active_neg = 0;
            cfg.de_idle_high = 1;
            cfg.pclk_idle_high = 0;
#endif
            _bus_instance.config(cfg);
        }
        _panel_instance.setBus(&_bus_instance);

        {
            auto cfg = _light_instance.config();
            cfg.pin_bl = ST7701_BL;
            _light_instance.config(cfg);
        }
        _panel_instance.light(&_light_instance);

        {
            auto cfg = _touch_instance.config();
            cfg.pin_cs = -1;
            cfg.x_min = 0;
            cfg.x_max = 479;
            cfg.y_min = 0;
            cfg.y_max = 479;
            cfg.pin_int = -1; // don't use SCREEN_TOUCH_INT;
            cfg.pin_rst = SCREEN_TOUCH_RST;
            cfg.bus_shared = true;
#ifdef SENSECAP_INDICATOR
            cfg.offset_rotation = 2; // the touch panel sits 180 degrees from the picture
#else
            cfg.offset_rotation = TFT_OFFSET_ROTATION;
#endif

            cfg.i2c_addr = TOUCH_SLAVE_ADDRESS;
#ifndef SENSECAP_INDICATOR // Touch_FT6336_Wire uses Wire as it is already set up
            cfg.i2c_port = TOUCH_I2C_PORT;
            cfg.pin_sda = I2C_SDA;
            cfg.pin_scl = I2C_SCL;
            cfg.freq = 400000;
#endif
            _touch_instance.config(cfg);
            _panel_instance.setTouch(&_touch_instance);
        }

        setPanel(&_panel_instance);
    }
};

static LGFX *tft = nullptr;

#elif defined(VARIANT_DISPLAY_DRIVER)
// Board-specific framebuffer backends (class LGFX) can livee in the
// variant files - variant_display.h (declaration) and
// variant_display.cpp (bodies) - so this shared
// file isn't inflated for a single board. It exposes the same surface TFTDisplay
// drives, so the generic `tft = new LGFX;` in connect() works.
#include "variant_display.h"

static LGFX *tft = nullptr;

#endif
#include "SPILock.h"
#include "ScreenMirror.h"
#include "TFTColorRegions.h"
#include "TFTDisplay.h"
#include "TFTPalette.h"
#include "mesh/Throttle.h"
#include <SPI.h>

#ifdef UNPHONE
#include "unPhone.h"
extern unPhone unphone;
#endif

GpioPin *TFTDisplay::backlightEnable = NULL;

namespace
{
static constexpr uint8_t kFullRepaintChunkRows = 8;

static inline uint16_t getThemeDefaultOnColor()
{
    return graphics::TFTPalette::White;
}

static inline uint16_t getThemeDefaultOffColor()
{
#if GRAPHICS_TFT_COLORING_ENABLED
    return graphics::getThemeBodyBg();
#else
    return TFT_BLACK;
#endif
}
} // namespace

TFTDisplay::TFTDisplay(uint8_t address, int sda, int scl, OLEDDISPLAY_GEOMETRY geometry, HW_I2C i2cBus)
{
    LOG_DEBUG("TFTDisplay");

#ifdef TFT_BL
    GpioPin *p = new GpioHwPin(TFT_BL);

    if (!TFT_BACKLIGHT_ON) { // Need to invert the pin before hardware
        auto virtPin = new GpioVirtPin();
        new GpioNotTransformer(
            virtPin, p); // We just leave this created object on the heap so it can stay watching virtPin and driving en_gpio
        p = virtPin;
    }
#else
    GpioPin *p = new GpioVirtPin(); // Just simulate a pin
#endif
    backlightEnable = p;

#if ARCH_PORTDUINO
    if (portduino_config.displayRotate) {
        setGeometry(GEOMETRY_RAWMODE, portduino_config.displayWidth, portduino_config.displayWidth);
    } else {
        setGeometry(GEOMETRY_RAWMODE, portduino_config.displayHeight, portduino_config.displayHeight);
    }

#elif defined(SCREEN_ROTATE)
    setGeometry(GEOMETRY_RAWMODE, TFT_HEIGHT, TFT_WIDTH);
#else
    setGeometry(GEOMETRY_RAWMODE, TFT_WIDTH, TFT_HEIGHT);
#endif
}

TFTDisplay::~TFTDisplay()
{
    // Clean up allocated line pixel buffer to prevent memory leak
    if (linePixelBuffer != nullptr) {
        free(linePixelBuffer);
        linePixelBuffer = nullptr;
    }
    if (repaintChunkBuffer != nullptr) {
        free(repaintChunkBuffer);
        repaintChunkBuffer = nullptr;
    }
    memaudit::set("display", 0);
}

// Write the buffer to the display memory
void TFTDisplay::display()
{
#if defined(TFT_NV3031B)
    const bool waking = wakeRepaintPending;
    display(waking);
    if (waking) {
        wakeRepaintPending = false;
        backlightEnable->set(true);
        tft->setBrightness(172);
    }
#else
    display(rotationRepaintPending);
#endif
    rotationRepaintPending = false;
}

void TFTDisplay::setQuarterTurns(uint8_t turns)
{
#if HAS_SCREEN_AUTO_ROTATE
    turns &= 3;
    if (turns == quarterTurns || tft == nullptr)
        return;
    concurrency::LockGuard g(spiLock);
    quarterTurns = turns;
    // The buffer keeps its size (w x h / 8 bytes either way); a quarter turn swaps its width and height
    if (turns & 1)
        setGeometry(GEOMETRY_RAWMODE, baseHeight, baseWidth);
    else
        setGeometry(GEOMETRY_RAWMODE, baseWidth, baseHeight);
    memset(buffer, 0, displayBufferSize);
#ifdef OLEDDISPLAY_DOUBLE_BUFFER
    memset(buffer_back, 0, displayBufferSize);
#endif
    // A panel rotation step turns the picture a quarter turn clockwise: undo the device's turn
    tft->setRotation((baseRotation + 4 - turns) & 3);
    tft->fillScreen(getThemeDefaultOffColor());
    rotationRepaintPending = true;
    LOG_INFO("TFT: %u quarter turns, %ux%u", turns, displayWidth, displayHeight);
#else
    (void)turns;
#endif
}

void TFTDisplay::display(bool fromBlank)
{
    concurrency::LockGuard g(spiLock);

    uint32_t x, y;
    uint32_t y_byteIndex;
    uint8_t y_byteMask;
    uint32_t x_FirstPixelUpdate;
    uint32_t x_LastPixelUpdate;
    bool isset, dblbuf_isset;
    uint16_t colorTftWhite, colorTftBlack;
    bool somethingChanged = false;

    // Theme defaults for non-role pixels.
    const uint16_t defaultOnColor = getThemeDefaultOnColor();
    const uint16_t defaultOffColor = getThemeDefaultOffColor();
    static uint16_t lastDefaultOnColor = 0;
    static uint16_t lastDefaultOffColor = 0;
    static bool haveLastDefaults = false;
    const bool themeDefaultsChanged =
        !haveLastDefaults || (defaultOnColor != lastDefaultOnColor) || (defaultOffColor != lastDefaultOffColor);
    const bool forceFullRepaint = fromBlank || themeDefaultsChanged;

    // If theme defaults changed, reset panel background immediately so stale pixels don't linger.
    if (forceFullRepaint) {
        tft->fillScreen(defaultOffColor);
    }

    colorTftWhite = (defaultOnColor >> 8) | ((defaultOnColor & 0xFF) << 8);
    colorTftBlack = (defaultOffColor >> 8) | ((defaultOffColor & 0xFF) << 8);

#if GRAPHICS_TFT_COLORING_ENABLED
    static uint32_t lastColorFrameSignature = 0;
    const bool hasColorRegions = graphics::getTFTColorRegionCount() > 0;
    const uint32_t colorFrameSignature = graphics::getTFTColorFrameSignature();
    const bool forceFullColorRepaint = forceFullRepaint || (colorFrameSignature != lastColorFrameSignature);

    // When region roles/layout changed, color can differ even with identical monochrome glyph bits.
    // Repaint full frame only for those frames, then return to diff-based updates.
    if (forceFullColorRepaint) {
        for (uint32_t yStart = 0; yStart < displayHeight; yStart += kFullRepaintChunkRows) {
            const uint32_t rowsThisChunk = min<uint32_t>(kFullRepaintChunkRows, displayHeight - yStart);
            for (uint32_t row = 0; row < rowsThisChunk; row++) {
                y = yStart + row;
                y_byteIndex = (y / 8) * displayWidth;
                y_byteMask = (1 << (y & 7));

                uint16_t *chunkRow = repaintChunkBuffer + (row * displayWidth);

                // Step 1: fill the whole row with the default colors. No per-pixel
                // region scan, so background pixels (the bulk of the screen) are O(1).
                for (x = 0; x < displayWidth; x++) {
                    isset = (buffer[x + y_byteIndex] & y_byteMask) != 0;
                    chunkRow[x] = isset ? colorTftWhite : colorTftBlack;
                }

                // Step 2: overprint each region overlapping this row, applied in
                // ascending index order so the highest-index region wins (matches
                // resolveTFTColorPixel precedence). Only region-covered pixels are
                // re-touched, so total cost is ~screen + sum of region spans.
                if (hasColorRegions) {
                    graphics::beginTFTColorRow(static_cast<int16_t>(y));
                    for (uint8_t k = 0; k < graphics::tftColorRowCount; k++) {
                        const graphics::TFTColorRegion &r = graphics::colorRegions[graphics::tftColorRowRegions[k]];
                        int32_t xs = r.x > 0 ? r.x : 0;
                        int32_t xe = r.x + r.width;
                        if (xe > (int32_t)displayWidth)
                            xe = (int32_t)displayWidth;
                        for (int32_t xx = xs; xx < xe; xx++) {
                            isset = (buffer[xx + y_byteIndex] & y_byteMask) != 0;
                            chunkRow[xx] = isset ? r.onColorBe : r.offColorBe;
                        }
                    }
                }
            }
#if defined(USE_ARDUINO_GFX)
            tft->draw16bitBeRGBBitmap(0, yStart, repaintChunkBuffer, displayWidth, rowsThisChunk);
#else
            tft->pushImage(0, yStart, displayWidth, rowsThisChunk, repaintChunkBuffer);
#endif
        }

        memcpy(buffer_back, buffer, displayBufferSize);
        lastColorFrameSignature = colorFrameSignature;
        haveLastDefaults = true;
        lastDefaultOnColor = defaultOnColor;
        lastDefaultOffColor = defaultOffColor;
#if HAS_SCREEN_MIRROR
        // regions are cleared below; hand the mirror the palette this frame was painted with
        graphics::screenMirror.capturePalette(colorFrameSignature, colorTftWhite, colorTftBlack, graphics::colorRegions,
                                              graphics::getTFTColorRegionCount());
#endif
        graphics::clearTFTColorRegions();
        return;
    }
#endif

    y = 0;
    while (y < displayHeight) {
        y_byteIndex = (y / 8) * displayWidth;
        y_byteMask = (1 << (y & 7));

        // Step 1: Do a quick scan of 8 rows together. This allows fast-forwarding over unchanged screen areas.
        if (y_byteMask == 1) {
            if (!forceFullRepaint) {
                for (x = 0; x < displayWidth; x++) {
                    if (buffer[x + y_byteIndex] != buffer_back[x + y_byteIndex])
                        break;
                }
            } else {
                for (x = 0; x < displayWidth; x++) {
                    if (buffer[x + y_byteIndex] != 0)
                        break;
                }
            }
            if (x >= displayWidth) {
                // No changed pixels found in these 8 rows, fast-forward to the next 8
                y = y + 8;
                continue;
            }
        }

        // Step 2: Scan this row for changed span (first and last changed pixel).
        uint32_t x_FirstChanged = 0;
        for (x_FirstChanged = 0; x_FirstChanged < displayWidth; x_FirstChanged++) {
            isset = buffer[x_FirstChanged + y_byteIndex] & y_byteMask;

            if (!forceFullRepaint) {
                // get src pixel in the page based ordering the OLED lib uses
                dblbuf_isset = buffer_back[x_FirstChanged + y_byteIndex] & y_byteMask;
                if (isset != dblbuf_isset) {
                    break;
                }
            } else if (isset) {
                break;
            }
        }

        // Did we find a pixel that needs updating on this row?
        if (x_FirstChanged < displayWidth) {
            uint32_t x_LastChanged = displayWidth - 1;
            while (x_LastChanged > x_FirstChanged) {
                isset = buffer[x_LastChanged + y_byteIndex] & y_byteMask;
                if (!forceFullRepaint) {
                    dblbuf_isset = buffer_back[x_LastChanged + y_byteIndex] & y_byteMask;
                    if (isset != dblbuf_isset) {
                        break;
                    }
                } else if (isset) {
                    break;
                }
                x_LastChanged--;
            }

            // Align the first pixel for update to an even number so the total alignment of
            // the data will be at 32-bit boundary, which is required by GDMA SPI transfers.
            x_FirstPixelUpdate = x_FirstChanged & ~1U;
            x_LastPixelUpdate = x_LastChanged | 1U;
            if (x_LastPixelUpdate >= displayWidth) {
                x_LastPixelUpdate = displayWidth - 1;
            }

            // Step 3: Copy only the changed span into the pixel line buffer.
#if defined(CO5300_CS)
            constexpr uint32_t kCO5300MinTransferBytes = 80;
            constexpr uint32_t kCO5300BytesPerColumn = sizeof(uint16_t) * 2; // two rows, RGB565
            constexpr uint32_t kCO5300MinColumns = (kCO5300MinTransferBytes + kCO5300BytesPerColumn - 1) / kCO5300BytesPerColumn;

            // CO5300 workaround: widen very small updates so LovyanGFX avoids tiny SPI writes.
            uint32_t span = x_LastPixelUpdate - x_FirstPixelUpdate + 1;
            if (span < kCO5300MinColumns) {
                uint32_t needed = kCO5300MinColumns - span;
                uint32_t growLeft = needed / 2;
                uint32_t growRight = needed - growLeft;

                const uint32_t availableLeft = x_FirstPixelUpdate;
                if (growLeft > availableLeft)
                    growLeft = availableLeft;
                x_FirstPixelUpdate -= growLeft;
                needed -= growLeft;

                const uint32_t availableRight = (displayWidth - 1) - x_LastPixelUpdate;
                const uint32_t extendRight = (needed < availableRight) ? needed : availableRight;
                x_LastPixelUpdate += extendRight;
                needed -= extendRight;

                const uint32_t extendLeft = (needed < x_FirstPixelUpdate) ? needed : x_FirstPixelUpdate;
                x_FirstPixelUpdate -= extendLeft;
            }

            // Keep transfer edges aligned as before for DMA-friendly boundaries.
            x_FirstPixelUpdate &= ~1U;
            x_LastPixelUpdate = (x_LastPixelUpdate | 1U);
            if (x_LastPixelUpdate >= displayWidth) {
                x_LastPixelUpdate = displayWidth - 1;
            }

            // snap y down to the even-row pair (AMOLED requires 2-row aligned writes)
            const uint32_t y_draw = y & ~1U;
            span = x_LastPixelUpdate - x_FirstPixelUpdate + 1;
            const int y_offset = (int)y_draw - (int)y;
            for (x = x_FirstPixelUpdate; x <= x_LastPixelUpdate; x++) {
                const uint32_t col = x - x_FirstPixelUpdate;
                uint32_t bi = (y_draw / 8) * displayWidth;
                isset = buffer[x + bi] & (1 << (y_draw & 7));
#if GRAPHICS_TFT_COLORING_ENABLED
                linePixelBuffer[x_FirstPixelUpdate + col] =
                    hasColorRegions ? graphics::resolveTFTColorPixel(static_cast<int16_t>(x), static_cast<int16_t>(y_draw), isset,
                                                                     colorTftWhite, colorTftBlack)
                                    : (isset ? colorTftWhite : colorTftBlack);
#else
                linePixelBuffer[x_FirstPixelUpdate + col] = isset ? colorTftWhite : colorTftBlack;
#endif
                bi = ((y_draw + 1) / 8) * displayWidth;
                isset = buffer[x + bi] & (1 << ((y_draw + 1) & 7));
#if GRAPHICS_TFT_COLORING_ENABLED
                linePixelBuffer[x_FirstPixelUpdate + span + col] =
                    hasColorRegions ? graphics::resolveTFTColorPixel(static_cast<int16_t>(x), static_cast<int16_t>(y_draw + 1),
                                                                     isset, colorTftWhite, colorTftBlack)
                                    : (isset ? colorTftWhite : colorTftBlack);
#else
                linePixelBuffer[x_FirstPixelUpdate + span + col] = isset ? colorTftWhite : colorTftBlack;
#endif
            }
            const uint8_t lines_updated = 2;
#else
            int y_offset = 0;
#if GRAPHICS_TFT_COLORING_ENABLED
            if (hasColorRegions)
                graphics::beginTFTColorRow(static_cast<int16_t>(y));
#endif
            for (x = x_FirstPixelUpdate; x <= x_LastPixelUpdate; x++) {
                isset = buffer[x + y_byteIndex] & y_byteMask;
#if GRAPHICS_TFT_COLORING_ENABLED
                if (hasColorRegions) {
                    linePixelBuffer[x] =
                        graphics::resolveTFTColorPixelRow(static_cast<int16_t>(x), isset, colorTftWhite, colorTftBlack);
                } else {
                    linePixelBuffer[x] = isset ? colorTftWhite : colorTftBlack;
                }
#else
                linePixelBuffer[x] = isset ? colorTftWhite : colorTftBlack;
#endif
            }
            const uint8_t lines_updated = 1;
#endif

#if defined(USE_ARDUINO_GFX)
            tft->draw16bitBeRGBBitmap(x_FirstPixelUpdate, y, &linePixelBuffer[x_FirstPixelUpdate],
                                      (x_LastPixelUpdate - x_FirstPixelUpdate + 1), 1);
#else
            // Step 4: Send the changed pixels on this line to the screen as a single block transfer.
            // This function accepts pixel data MSB first so it can dump the memory straight out the SPI port.
            tft->pushImage(x_FirstPixelUpdate, y + y_offset, (x_LastPixelUpdate - x_FirstPixelUpdate + 1), lines_updated,
                           &linePixelBuffer[x_FirstPixelUpdate]);
#endif
            somethingChanged = true;
        }
        y++;
    }
    // Copy the Buffer to the Back Buffer
    if (somethingChanged)
        memcpy(buffer_back, buffer, displayBufferSize);

#if GRAPHICS_TFT_COLORING_ENABLED
    lastColorFrameSignature = colorFrameSignature;
#endif
    haveLastDefaults = true;
    lastDefaultOnColor = defaultOnColor;
    lastDefaultOffColor = defaultOffColor;
#if HAS_SCREEN_MIRROR && GRAPHICS_TFT_COLORING_ENABLED
    graphics::screenMirror.capturePalette(colorFrameSignature, colorTftWhite, colorTftBlack, graphics::colorRegions,
                                          graphics::getTFTColorRegionCount());
#endif
    graphics::clearTFTColorRegions();
}

void TFTDisplay::sdlLoop()
{
#if defined(SDL_h_)
    static int lastPressed = 0;
    static int shuttingDown = false;
    if (portduino_config.displayPanel == x11) {
        lgfx::Panel_sdl *sdl_panel_ = (lgfx::Panel_sdl *)tft->_panel_instance;
        if (sdl_panel_->loop() && !shuttingDown) {
            LOG_WARN("Window Closed");
            InputEvent event = {.inputEvent = (input_broker_event)INPUT_BROKER_SHUTDOWN, .kbchar = 0, .touchX = 0, .touchY = 0};
            inputBroker->injectInputEvent(&event);
        }
        // debounce
        if (lastPressed != 0 && !sdl_panel_->gpio_in(lastPressed))
            return;
        if (!sdl_panel_->gpio_in(37)) {
            lastPressed = 37;
            InputEvent event = {.inputEvent = (input_broker_event)INPUT_BROKER_RIGHT, .kbchar = 0, .touchX = 0, .touchY = 0};
            inputBroker->injectInputEvent(&event);
        } else if (!sdl_panel_->gpio_in(36)) {
            lastPressed = 36;
            InputEvent event = {.inputEvent = (input_broker_event)INPUT_BROKER_UP, .kbchar = 0, .touchX = 0, .touchY = 0};
            inputBroker->injectInputEvent(&event);
        } else if (!sdl_panel_->gpio_in(38)) {
            lastPressed = 38;
            InputEvent event = {.inputEvent = (input_broker_event)INPUT_BROKER_DOWN, .kbchar = 0, .touchX = 0, .touchY = 0};
            inputBroker->injectInputEvent(&event);
        } else if (!sdl_panel_->gpio_in(39)) {
            lastPressed = 39;
            InputEvent event = {.inputEvent = (input_broker_event)INPUT_BROKER_LEFT, .kbchar = 0, .touchX = 0, .touchY = 0};
            inputBroker->injectInputEvent(&event);
        } else if (!sdl_panel_->gpio_in(SDL_SCANCODE_KP_ENTER)) {
            lastPressed = SDL_SCANCODE_KP_ENTER;
            InputEvent event = {.inputEvent = (input_broker_event)INPUT_BROKER_SELECT, .kbchar = 0, .touchX = 0, .touchY = 0};
            inputBroker->injectInputEvent(&event);
        } else {
            lastPressed = 0;
        }
    }
#endif
}

#if defined(TFT_BLANK_ON_DISPLAY_OFF) || defined(TFT_SLEEP_WHEN_OFF)
// Neither LovyanGFX nor TFT_eSPI exposes display on/off, so send the MIPI DCS opcodes directly.
static constexpr uint8_t kCmdDispOff = 0x28;
static constexpr uint8_t kCmdDispOn = 0x29;
// Quiet time the controller needs after sleep out before it will accept the next command.
static constexpr uint32_t kSleepOutSettleMs = 120;
#endif

#ifdef TFT_SLEEP_WHEN_OFF
// TFT_eSPI has no sleep()/wakeup() either. Frame memory survives sleep-in, so the last frame
// reappears on sleep-out and the dirty-window diff carries on.
static constexpr uint8_t kCmdSleepIn = 0x10;
static constexpr uint8_t kCmdSleepOut = 0x11;
static bool panelAsleep = false;
static uint32_t sleepInMs = 0;
#endif

// Send a command to the display (low level function)
void TFTDisplay::sendCommand(uint8_t com)
{
    // handle display on/off directly
    switch (com) {
    case DISPLAYON: {
        LOG_DEBUG("Display on");
#if defined(TFT_NV3031B)
        if (panelAwake)
            break;
        panelAwake = true;
        tft->setBrightness(0);
#endif
#if defined(TFT_NV3001B)
        // DISPLAYOFF cuts the panel rail, so the controller loses its configuration and sleep-out
        // alone cannot bring it back. Restore the rail, let it settle, then re-run the init sequence.
        digitalWrite(VTFT_CTRL, TFT_EN_ON);
        delay(10);
        if (!tft->begin(SPI_FREQUENCY)) {
            // Nothing below this point can reach the panel, so skip the wake instead of lighting
            // the backlight and repainting over a bus that did not come up.
            LOG_ERROR("NV3001B re-init failed on wake");
            break;
        }
#endif
#if !defined(TFT_NV3031B)
        backlightEnable->set(true);
#endif
#if ARCH_PORTDUINO
        display(true);
        if (portduino_config.displayBacklight.pin > 0)
            digitalWrite(portduino_config.displayBacklight.pin, TFT_BACKLIGHT_ON);
#elif defined(USE_ARDUINO_GFX)
        tft->displayOn();
#elif !defined(RAK14014) && !defined(M5STACK) && !defined(UNPHONE) && !defined(HELTEC_MESH_NODE_T096) &&                         \
    !defined(HELTEC_MESH_NODE_T1)
#ifdef TFT_BLANK_ON_DISPLAY_OFF
        {
            concurrency::LockGuard g(spiLock);
            tft->wakeup(); // sleep out
        }
        // Settle outside the lock - a radio may be sharing this bus and 120 ms is a long time to
        // hold it for a panel that is not being drawn to yet.
        delay(kSleepOutSettleMs);
        {
            concurrency::LockGuard g(spiLock);
            tft->startWrite();
            tft->writeCommand(kCmdDispOn);
            tft->endWrite();
        }
#else
        {
#ifdef ST7701_CS
            // The panel's command lines are the radio's SPI pins
            concurrency::LockGuard g(spiLock);
#endif
            tft->wakeup();
            tft->powerSaveOff();
        }
#endif
#elif defined(TFT_SLEEP_WHEN_OFF)
        // Screen::handleSetOn() calls displayOn() twice per wake; only the first one has work to do.
        if (panelAsleep) {
#ifdef VTFT_CTRL
            digitalWrite(VTFT_CTRL, LOW); // rail up before the panel is addressed
#endif
            // SLPOUT within 120 ms of SLPIN is ignored, e.g. a button press as the timeout fires.
            // Wait out what is left of that window, not a fresh 120 ms on top of it.
            if (uint32_t settleLeft = Throttle::remainingMs(sleepInMs, kSleepOutSettleMs))
                delay(settleLeft);
            tft->writecommand(kCmdSleepOut);
            delay(kSleepOutSettleMs); // datasheet minimum before the panel accepts DISPON
            tft->writecommand(kCmdDispOn);
            panelAsleep = false;
        }
#endif

#if defined(TFT_NV3031B)
        wakeRepaintPending = true;
#elif defined(TFT_NV3001B) || defined(TFT_BLANK_ON_DISPLAY_OFF)
        // Display RAM no longer describes the panel - the NV3001B lost it with its rail, and
        // TFT_BLANK_ON_DISPLAY_OFF cleared it deliberately - so repaint in full rather than diff
        // against a buffer that would leave most of the screen black.
        display(true);
#endif

#if defined(VTFT_CTRL) && !defined(TFT_NV3001B) // NV3001B panels already powered the rail above
        digitalWrite(VTFT_CTRL, LOW);
#endif
#ifdef UNPHONE
        unphone.backlight(true); // using unPhone library
#endif
#if defined(RAK14014) || defined(HELTEC_MESH_NODE_T096) || defined(HELTEC_MESH_NODE_T1)
#elif !defined(M5STACK) && !defined(ST7789_CS) && !defined(TFT_NV3031B) &&                                                       \
    !defined(USE_ARDUINO_GFX) // T-Deck gets brightness set in Screen.cpp in the handleSetOn function
        tft->setBrightness(172);
#endif
        break;
    }
    case DISPLAYOFF: {
        LOG_DEBUG("Display off");
#if defined(TFT_NV3031B)
        panelAwake = false;
        wakeRepaintPending = false;
#endif
        backlightEnable->set(false);
#if ARCH_PORTDUINO
        tft->clear();
        if (portduino_config.displayBacklight.pin > 0)
            digitalWrite(portduino_config.displayBacklight.pin, !TFT_BACKLIGHT_ON);
#elif defined(USE_ARDUINO_GFX)
        tft->displayOff();
#elif !defined(RAK14014) && !defined(M5STACK) && !defined(UNPHONE) && !defined(HELTEC_MESH_NODE_T096) &&                         \
    !defined(HELTEC_MESH_NODE_T1)
#ifdef TFT_BLANK_ON_DISPLAY_OFF
        {
            concurrency::LockGuard g(spiLock);
            // With no switchable backlight the panel itself has to go dark, and sleep() alone will
            // not do it: that sends only sleep in, which halts the scan without blanking, so the
            // last frame stays lit until the panel bias decays. Clear frame memory, turn the
            // display output off, and only then drop the controller into sleep.
            tft->fillScreen(TFT_BLACK);
            tft->startWrite();
            tft->writeCommand(kCmdDispOff);
            tft->endWrite();
            tft->sleep();
        }
        // Deliberately no powerSaveOn() here: that is idle mode (reduced colour depth), which does
        // not blank anything, and it would land inside the settling window sleep in just opened.
#else
        {
#ifdef ST7701_CS
            concurrency::LockGuard g(spiLock); // see DISPLAYON
#endif
            tft->sleep();
            tft->powerSaveOn();
        }
#endif
#elif defined(TFT_SLEEP_WHEN_OFF)
        // Without this the LCD keeps driving the last frame unlit, which is what builds image retention.
        if (!panelAsleep) {
            tft->writecommand(kCmdDispOff);
            tft->writecommand(kCmdSleepIn);
            sleepInMs = millis();
            panelAsleep = true;
        }
#endif

#ifdef VTFT_CTRL
        digitalWrite(VTFT_CTRL, HIGH);
#endif
#ifdef UNPHONE
        unphone.backlight(false); // using unPhone library
#endif
#if defined(RAK14014) || defined(HELTEC_MESH_NODE_T096) || defined(HELTEC_MESH_NODE_T1)
#elif !defined(M5STACK) && !defined(USE_ARDUINO_GFX)
        tft->setBrightness(0);
#endif
        break;
    }
    default:
        break;
    }

    // Drop all other commands to device (we just update the buffer)
}

void TFTDisplay::setDisplayBrightness(uint8_t _brightness)
{
#if defined(RAK14014) || defined(HELTEC_MESH_NODE_T096) || defined(HELTEC_MESH_NODE_T1)
    // todo
#elif !defined(USE_ARDUINO_GFX)
    tft->setBrightness(_brightness);
    LOG_DEBUG("Brightness is set to value: %i ", _brightness);
#endif
}

void TFTDisplay::flipScreenVertically()
{
#if defined(T_WATCH_S3)
    LOG_DEBUG("Flip TFT vertically"); // T-Watch S3 right-handed orientation
    tft->setRotation(0);
#endif
}

bool TFTDisplay::hasTouch(void)
{
#ifdef RAK14014
    return true;
#elif !defined(M5STACK) && !defined(USE_ARDUINO_GFX) && !defined(HELTEC_MESH_NODE_T096) && !defined(HELTEC_MESH_NODE_T1)
    return tft->touch() != nullptr;
#else
    return false;
#endif
}

bool TFTDisplay::getTouch(int16_t *x, int16_t *y)
{
#ifdef RAK14014
    if (_rak14014_touch_int) {
        _rak14014_touch_int = false;
        /* The X and Y axes have to be switched */
        *y = ft6336u.read_touch1_x();
        *x = TFT_HEIGHT - ft6336u.read_touch1_y();
        return true;
    } else {
        return false;
    }
#elif !defined(M5STACK) && !defined(USE_ARDUINO_GFX) && !defined(HELTEC_MESH_NODE_T096) && !defined(HELTEC_MESH_NODE_T1)
    return tft->getTouch(x, y);
#else
    return false;
#endif
}

void TFTDisplay::setDetected(uint8_t detected)
{
    (void)detected;
}

// Connect to the display
bool TFTDisplay::connect()
{
    concurrency::LockGuard g(spiLock);
    LOG_INFO("Do TFT init");
    // connect() re-runs on every display wake on variants whose handleSetOn() re-inits
    // the UI (see the gates in Screen::handleSetOn); construct the driver exactly once.
    if (!tft) {
#if defined(RAK14014) || defined(HELTEC_MESH_NODE_T096) || defined(HELTEC_MESH_NODE_T1)
        tft = new TFT_eSPI;
#elif defined(HACKADAY_COMMUNICATOR)
        Arduino_DataBus *bus =
            new Arduino_ESP32SPI(TFT_DC, TFT_CS, 38 /* SCK */, 21 /* MOSI */, GFX_NOT_DEFINED /* MISO */, HSPI /* spi_num */);
        tft = new Arduino_NV3007(bus, 40, 0 /* rotation */, false /* IPS */, 142 /* width */, 428 /* height */,
                                 12 /* col offset 1 */, 0 /* row offset 1 */, 14 /* col offset 2 */, 0 /* row offset 2 */,
                                 nv3007_279_init_operations, sizeof(nv3007_279_init_operations));
#elif defined(TFT_NV3001B)
        // The Heltec RC panels all use the same controller and differ only in how the bus is wired.
#if defined(ARCH_NRF52)
        // nRF52840: the panel sits on SPI1, clear of the LoRa radio on SPI0.
        Arduino_DataBus *bus = new Arduino_HWSPI(TFT_RS, TFT_CS, &SPI1, true /* is_shared_interface */);
#elif defined(HELTEC_RCC6)
        // ESP32-C6: the panel shares pins with the LoRa host, so bit-bang it rather than claim the peripheral.
        Arduino_DataBus *bus = new Arduino_SWSPI(TFT_RS, TFT_CS, TFT_SCL, TFT_SDA, GFX_NOT_DEFINED /* MISO */);
#else
        // ESP32-S3: keep the panel off the LoRa FSPI host, since Arduino_GFX reconfigures whichever bus it is handed.
        Arduino_DataBus *bus =
            new Arduino_ESP32SPI(TFT_RS, TFT_CS, TFT_SCL, TFT_SDA, GFX_NOT_DEFINED /* MISO */, HSPI /* spi_num */);
#endif
        tft = new Arduino_NV3001B(bus, TFT_RST, 3 /* rotation */, true /* IPS */, TFT_WIDTH, TFT_HEIGHT, 0 /* col offset 1 */,
                                  0 /* row offset 1 */, 0 /* col offset 2 */, 0 /* row offset 2 */);
#else
        tft = new LGFX;
#endif
    }

    LOG_INFO("Power to TFT Backlight");
    backlightEnable->set(true);

#ifdef UNPHONE
    unphone.backlight(true); // using unPhone library
#endif
#ifdef USE_ARDUINO_GFX
#if defined(TFT_NV3001B)
    // Arduino_SWSPI ignores the clock argument, so this only bites on the hardware-SPI variants.
    bool beginStatus = tft->begin(SPI_FREQUENCY);
#else
    bool beginStatus = tft->begin();
#endif
    if (beginStatus)
        LOG_DEBUG("TFT Success");
    else
        LOG_ERROR("TFT Fail");
#else
    tft->init();
#endif

#if defined(M5STACK)
    tft->setRotation(0);
#elif defined(RAK14014)
    tft->setRotation(1);
    tft->setSwapBytes(true);
    //    tft->fillScreen(TFT_BLACK);
    ft6336u.begin();
    pinMode(SCREEN_TOUCH_INT, INPUT_PULLUP);
    attachInterrupt(digitalPinToInterrupt(SCREEN_TOUCH_INT), rak14014_tpIntHandle, FALLING);
#elif defined(T_DECK) || defined(PICOMPUTER_S3) || defined(CHATTER_2) || defined(HELTEC_MESH_NODE_T096) ||                       \
    defined(HELTEC_MESH_POCKET_V2)
    tft->setRotation(1); // T-Deck has the TFT in landscape
#elif defined(T_WATCH_S3) || defined(T_DISPLAY_S3_PRO)
    tft->setRotation(2); // T-Watch S3 left-handed orientation
#elif ARCH_PORTDUINO || defined(SENSECAP_INDICATOR) || defined(T_LORA_PAGER) || defined(T_WATCH_ULTRA) ||                        \
    defined(SEEED_WIO_TRACKER_L2) || defined(SEEED_MESHPAGER_X2)
    tft->setRotation(0); // use config.yaml to set rotation
#else
    tft->setRotation(3); // Orient horizontal and wide underneath the silkscreen name label
#endif
    tft->fillScreen(getThemeDefaultOffColor());
#if HAS_SCREEN_AUTO_ROTATE
    // connect() runs again on a wake: the build's orientation is the first one, and a turned picture stays turned
    if (baseWidth == 0) {
        baseRotation = tft->getRotation();
        baseWidth = displayWidth;
        baseHeight = displayHeight;
    } else if (quarterTurns != 0) {
        tft->setRotation((baseRotation + 4 - quarterTurns) & 3);
        rotationRepaintPending = true;
    }
#endif
#if HAS_SCREEN_AUTO_ROTATE
    // Rows as wide as the screen in either orientation
    const uint32_t lineWidth = displayWidth > displayHeight ? displayWidth : displayHeight;
#else
    const uint32_t lineWidth = displayWidth;
#endif

    if (this->linePixelBuffer == NULL) {
#if defined(CO5300_CS)
        this->linePixelBuffer = (uint16_t *)malloc(sizeof(uint16_t) * lineWidth * 2);
#else
        this->linePixelBuffer = (uint16_t *)malloc(sizeof(uint16_t) * lineWidth);
#endif

        if (!this->linePixelBuffer) {
            LOG_ERROR("Not enough memory to create TFT line buffer");
            return false;
        }
        memaudit::add("display", sizeof(uint16_t) * lineWidth);
    }
    if (this->repaintChunkBuffer == NULL) {
        this->repaintChunkBuffer = (uint16_t *)malloc(sizeof(uint16_t) * lineWidth * kFullRepaintChunkRows);

        if (!this->repaintChunkBuffer) {
            LOG_ERROR("Not enough memory to create TFT repaint chunk buffer");
            return false;
        }
        memaudit::add("display", sizeof(uint16_t) * lineWidth * kFullRepaintChunkRows);
    }
    return true;
}

#endif // USE_TFTDISPLAY
