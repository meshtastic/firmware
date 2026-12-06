#pragma once

#ifdef PORTDUINO_LINUX_HARDWARE

#include <Arduino.h>
#include <SPI.h>
#include <string>

class SpidevSPI : public HardwareSPI
{
  public:
    explicit SpidevSPI(const std::string &path) : path(path) {}
    ~SpidevSPI();

    void begin(uint32_t freq = 2000000) override;
    void end() override;
    void beginTransaction(SPISettings settings) override;
    void endTransaction() override;
    uint8_t transfer(uint8_t data) override;
    void transfer(void *buf, size_t count) override;
    void transfer(void *out, void *in, size_t count) override;
    uint16_t transfer16(uint16_t data) override;

    bool isOpen() const { return fd >= 0; }
    bool takeError();

  private:
    std::string path;
    int fd = -1;
    uint32_t speed = 1000000;
    bool inTransaction = false;
    bool lsbFirst = false;
    bool failed = false;

    void xfer(const void *out, void *in, size_t count);
    void fail(const char *what);
};

#endif
