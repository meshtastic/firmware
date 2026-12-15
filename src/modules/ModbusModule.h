#pragma once
#include "concurrency/OSThread.h"
#include <HardwareSerial.h>
#include <string>
#include <vector>
#include <cstdint>

// Modbus RTU master over HardwareSerial (UART1).
// Seeed XIAO S3: TX=GPIO5 (D4), RX=GPIO6 (D5), DE=GPIO3 (D2).
class ModbusModule : public concurrency::OSThread
{
  public:
    ModbusModule();
    ~ModbusModule() override = default;

    struct Config {
        bool     enabled     = false;
        uint8_t  slave_id    = 1;
        uint8_t  func_code   = 3;   // 3=Hold regs, 4=Input regs
        uint16_t start_reg   = 0;
        uint16_t num_regs    = 4;
        uint32_t interval_ms = 5000;
        uint32_t baud        = 9600;
        int8_t   de_pin      = 3;   // GPIO3
        int8_t   tx_pin      = 5;   // GPIO5
        int8_t   rx_pin      = 6;   // GPIO6
    };

    struct Reading {
        uint32_t timestamp = 0;   // millis()
        bool     ok        = false;
        std::vector<uint16_t> regs;
        uint8_t  error_code = 0;
    };

    static ModbusModule *instance;

    Config  cfg;
    Reading last;

    void loadConfig();
    void saveConfig();
    std::string jsonConfig() const;
    std::string jsonReading() const;
    bool applyConfigJson(const char *body, size_t len);

  protected:
    int32_t runOnce() override;

  private:
    bool txFrame(uint8_t *buf, size_t len);
    int  rxFrame(uint8_t *out, size_t maxLen, uint32_t timeoutMs);
    uint16_t crc16(const uint8_t *buf, size_t len);
    void deAssert();
    void deRelease();
};
