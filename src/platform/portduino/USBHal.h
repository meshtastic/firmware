#ifndef PI_HAL_LGPIO_H
#define PI_HAL_LGPIO_H

// include RadioLib
#include "platform/portduino/PortduinoGlue.h"
#include <RadioLib.h>
#include <chrono>
#include <csignal>
#include <cstring>
#include <iostream>
#include <libpinedio-usb.h>
#include <optional>
#include <sys/time.h> // gettimeofday(), previously pulled in via libusb.h
#include <unistd.h>

extern uint32_t rebootAtMsec;

// include the library for Raspberry GPIO pins

#define PI_RISING (PINEDIO_INT_MODE_RISING)
#define PI_FALLING (PINEDIO_INT_MODE_FALLING)
#define PI_INPUT (0)
#define PI_OUTPUT (1)
#define PI_LOW (0)
#define PI_HIGH (1)

#define CH341_PIN_CS (101)
#define CH341_PIN_IRQ (0)

// The adapter's chip select, D0, which pinedio_transceive_select() drives
#define CH341_PIN_D0 (0)

// the HAL must inherit from the base RadioLibHal class
// and implement all of its virtual methods
class Ch341Hal : public RadioLibHal
{
  public:
    // default constructor - initializes the base HAL and any needed private members
    explicit Ch341Hal(uint8_t spiChannel, const std::string &serial = "", uint32_t vid = 0x1A86, uint32_t pid = 0x5512,
                      uint32_t spiSpeed = 2000000, uint8_t spiDevice = 0, uint8_t gpioDevice = 0)
        : RadioLibHal(PI_INPUT, PI_OUTPUT, PI_LOW, PI_HIGH, PI_RISING, PI_FALLING)
    {
        if (serial != "") {
            std::strncpy(pinedio.serial_number, serial.c_str(), 8);
            pinedio_set_option(&pinedio, PINEDIO_OPTION_SEARCH_SERIAL, 1);
        }
        // LOG_INFO("USB Serial: %s", pinedio.serial_number);

        // There is no vendor with 0x0 -> so check
        if (vid != 0x0) {
            pinedio_set_option(&pinedio, PINEDIO_OPTION_VID, vid);
            pinedio_set_option(&pinedio, PINEDIO_OPTION_PID, pid);
        }
        int32_t ret = pinedio_init(&pinedio, NULL);
        if (ret != 0) {
            std::string s = "Could not open SPI: ";
            throw std::runtime_error(s + std::to_string(ret));
        }

        pinedio_set_option(&pinedio, PINEDIO_OPTION_AUTO_CS, 0);
        pinedio_set_pin_mode(&pinedio, 3, true);
        pinedio_set_pin_mode(&pinedio, 5, true);
    }

    ~Ch341Hal() { pinedio_deinit(&pinedio); }

    /** The radio's CS and BUSY pins, as handed to its RadioLib Module, so the HAL can save bus round trips on them */
    void setRadioPins(uint32_t csPin, uint32_t busyPin)
    {
        this->busyPin = busyPin;
        busyLowAtUs.reset();
#ifdef PINEDIO_HAS_TRANSCEIVE_SELECT
        // pinedio_transceive_select() drives D0, so it only stands in for RadioLib's CS writes where D0 is the CS line
        packedCs = csPin == CH341_PIN_D0;
        LOG_INFO("CH341: CS %s", packedCs ? "carried in each SPI transfer" : "written separately, as it is not D0");
#endif
    }

    void getSerialString(char *_serial, size_t len)
    {
        if (len == 0)
            return;
        size_t bytesCopied = (len - 1) < 8 ? (len - 1) : 8;
        std::strncpy(_serial, pinedio.serial_number, bytesCopied);
        _serial[bytesCopied] = '\0';
    }

    void getProductString(char *_product_string, size_t len)
    {
        len = len > 95 ? 95 : len;
        memcpy(_product_string, pinedio.product_string, len);
    }

    // int16_t since RadioLib 8.0; nothing to do here, so nothing can fail
    int16_t init() override { return RADIOLIB_ERR_NONE; }
    int16_t term() override { return RADIOLIB_ERR_NONE; }

    // GPIO-related methods (pinMode, digitalWrite etc.) should check
    // RADIOLIB_NC as an alias for non-connected pins
    void pinMode(uint32_t pin, uint32_t mode) override
    {
        if (checkError()) {
            return;
        }
        if (pin == RADIOLIB_NC) {
            return;
        }
        auto res = pinedio_set_pin_mode(&pinedio, pin, mode);
        if (res < 0 && rebootAtMsec == 0) {
            LOG_ERROR("USBHal pinMode: Can't set pin %u mode to %u: %d", pin, mode, res);
        }
    }

    void digitalWrite(uint32_t pin, uint32_t value) override
    {
        if (checkError()) {
            return;
        }
        if (pin == RADIOLIB_NC) {
            return;
        }
        busyLowAtUs.reset(); // a write can start the chip on something, so the last BUSY read no longer holds
        if (packedCs && pin == CH341_PIN_D0) {
            return; // spiTransfer() drives both levels itself
        }
        auto res = pinedio_digital_write(&pinedio, pin, value);
        if (res < 0 && rebootAtMsec == 0) {
            LOG_ERROR("USBHal digitalWrite: Can't write pin %u: %d", pin, res);
            portduino_status.LoRa_in_error = true;
        }
    }

    uint32_t digitalRead(uint32_t pin) override
    {
        if (checkError()) {
            return 0;
        }
        if (pin == RADIOLIB_NC) {
            return 0;
        }
        // RadioLib waits for BUSY low after each command and again before the next. With nothing sent to the chip in
        // between, the second wait can only repeat the first, so it is answered from it, once, saving a round trip.
        const bool busyStillLow = pin == busyPin && busyLowAtUs && micros() - *busyLowAtUs < BUSY_REUSE_US;
        busyLowAtUs.reset();
        if (busyStillLow) {
            return 0;
        }
        auto res = pinedio_digital_read(&pinedio, pin);
        if (res < 0 && rebootAtMsec == 0) {
            LOG_ERROR("USBHal digitalRead: Can't read pin %u: %d", pin, res);
            portduino_status.LoRa_in_error = true;
            return 0;
        }
        // The reads after a transfer are RadioLib's wait for BUSY low; the one that ends it is the one worth keeping
        if (afterSpi && pin == busyPin && res == 0) {
            busyLowAtUs = micros();
        }
        if (pin != busyPin || res == 0) {
            afterSpi = false;
        }
        return res;
    }

    void attachInterrupt(uint32_t interruptNum, void (*interruptCb)(void), uint32_t mode) override
    {
        if (checkError()) {
            return;
        }
        if (interruptNum == RADIOLIB_NC) {
            return;
        }
        // LOG_DEBUG("Attach interrupt to pin %d", interruptNum);
        pinedio_attach_interrupt(&this->pinedio, (pinedio_int_pin)interruptNum, (pinedio_int_mode)mode, interruptCb);
    }

    void detachInterrupt(uint32_t interruptNum) override
    {
        if (checkError()) {
            return;
        }
        if (interruptNum == RADIOLIB_NC) {
            return;
        }
        // LOG_DEBUG("Detach interrupt from pin %d", interruptNum);
        pinedio_deattach_interrupt(&this->pinedio, (pinedio_int_pin)interruptNum);
    }

    void delay(unsigned long ms) override { delayMicroseconds(ms * 1000); }

    void delayMicroseconds(unsigned long us) override
    {
        if (us == 0) {
            sched_yield();
            return;
        }
        // usleep() rounds a few microseconds up to the timer slack, ~50 us, and RadioLib waits 1 us around each command
        if (us < SPIN_DELAY_MAX_US) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
            while (std::chrono::steady_clock::now() < until) {
            }
            return;
        }
        usleep(us);
    }

    void yield() override { sched_yield(); }

    unsigned long millis() override
    {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (tv.tv_sec * 1000ULL) + (tv.tv_usec / 1000ULL);
    }

    unsigned long micros() override
    {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (tv.tv_sec * 1000000ULL) + tv.tv_usec;
    }

    long pulseIn(uint32_t pin, uint32_t state, unsigned long timeout) override
    {
        std::cerr << "pulseIn for pin " << pin << "is not supported!" << std::endl;
        return 0;
    }

    int16_t spiBegin() { return RADIOLIB_ERR_NONE; }
    void spiBeginTransaction() {}

    // Reports failure since RadioLib 8.0, which propagates it up from the HAL. A ch341 left in its error
    // state, or a transfer the adapter refused, used to read back as a clean transfer of whatever was in
    // the buffer, so the driver took the reply apart as if the chip had answered.
    int16_t spiTransfer(uint8_t *out, size_t len, uint8_t *in)
    {
        if (checkError()) {
            return RADIOLIB_ERR_SPI_CMD_FAILED;
        }
        busyLowAtUs.reset();
        afterSpi = true;
#ifdef PINEDIO_HAS_TRANSCEIVE_SELECT
        // RadioLib does exactly one spiTransfer per CS window, so the chip sees the same traffic, but select, command
        // and deselect cost one wait on the bus instead of three
        int32_t ret =
            packedCs ? pinedio_transceive_select(&this->pinedio, out, in, len) : pinedio_transceive(&this->pinedio, out, in, len);
#else
        int32_t ret = pinedio_transceive(&this->pinedio, out, in, len);
#endif
        if (ret < 0) {
            std::cerr << "Could not perform SPI transfer: " << ret << std::endl;
            return RADIOLIB_ERR_SPI_CMD_FAILED;
        }
        return RADIOLIB_ERR_NONE;
    }

    void spiEndTransaction() {}
    int16_t spiEnd() { return RADIOLIB_ERR_NONE; }
    bool checkError()
    {
        if (pinedio.in_error) {
            if (!has_warned)
                LOG_ERROR("USBHal: libch341 in_error detected");
            portduino_status.LoRa_in_error = true;
            has_warned = true;
            return true;
        }
        has_warned = false;
        return false;
    }

  private:
    static constexpr unsigned long BUSY_REUSE_US = 1000;
    static constexpr unsigned long SPIN_DELAY_MAX_US = 100;

    pinedio_inst pinedio = {0};
    bool has_warned = false;
    uint32_t busyPin = RADIOLIB_NC;
    /** CS is D0 and the library can carry it in the SPI transfer */
    bool packedCs = false;
    /** An SPI transfer went out and nothing has yet found BUSY low after it */
    bool afterSpi = false;
    /** When the first read after a transfer found BUSY low; cleared once anything else touches the adapter */
    std::optional<unsigned long> busyLowAtUs;
};

#endif
