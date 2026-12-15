#pragma once
// RS485/serial sensor abstraction — multi-protocol channel model.
// Supports Modbus RTU, ASCII stream/poll, raw hex poll, binary frame.
#include "concurrency/OSThread.h"
#include <string>
#include <vector>
#include <cstdint>

class RS485Module : public concurrency::OSThread
{
  public:
    enum Proto : uint8_t {
        MODBUS_RTU   = 0,
        ASCII_STREAM = 1,
        ASCII_POLL   = 2,
        BINARY_FRAME = 3,
        RAW_HEX_POLL = 4,
    };

    struct Channel {
        uint8_t  idx;
        uint8_t  proto;
        char     name[24];
        char     unit[8];
        uint32_t baud;
        uint8_t  parity;        // 0=N 1=E 2=O
        uint8_t  stop_bits;
        uint32_t poll_ms;
        float    scale;
        float    offset;
        bool     enabled;

        union {
            struct { uint8_t slave_id; uint8_t func_code; uint16_t start_reg; uint16_t num_regs; uint16_t settle_ms; } modbus;
            struct { char cmd[48]; uint16_t settle_ms; uint8_t field_idx; char terminator; bool is_stream; } ascii;
            struct { char cmd_hex[64]; uint16_t settle_ms; uint8_t resp_offset; uint8_t resp_len; uint8_t byte_order; } raw;
            struct { uint8_t start_byte; uint8_t frame_len; uint8_t field_offset; uint8_t field_len; uint8_t byte_order; bool is_stream; } binary;
        };
    };

    struct Reading {
        uint32_t timestamp;
        bool     ok;
        float    value;
        std::vector<uint16_t> regs;
        uint8_t  error_code;
        char     raw_line[64];
    };

    static RS485Module *instance;

    RS485Module();
    ~RS485Module() override = default;

    std::vector<Channel> channels;
    std::vector<Reading> readings;

    int8_t de_pin = 3;
    int8_t tx_pin = 5;
    int8_t rx_pin = 6;

    void loadConfig();
    void saveConfig();
    std::string jsonChannels() const;
    std::string jsonReadings() const;
    bool applyConfigJson(const char *body, size_t len);

  protected:
    int32_t runOnce() override;

  private:
    size_t   _chIdx = 0;
    uint32_t _currentBaud = 0;
    uint8_t  _currentParity = 0;
    uint8_t  _currentStop = 1;

    bool pollModbus(const Channel &ch, Reading &rd);
    bool pollAscii(const Channel &ch, Reading &rd);
    bool pollRawHex(const Channel &ch, Reading &rd);
    bool pollBinary(const Channel &ch, Reading &rd);

    void   initUart(uint32_t baud, uint8_t parity, uint8_t stop_bits);
    bool   txBytes(const uint8_t *buf, size_t len);
    int    rxBytes(uint8_t *out, size_t maxLen, uint32_t timeoutMs);
    int    rxLine(char *out, size_t maxLen, char term, uint32_t timeoutMs);
    void   deAssert();
    void   deRelease();
    bool   parseHexStr(const char *s, uint8_t *out, size_t &outLen);
    float  extractFloat(const uint8_t *buf, uint8_t offset, uint8_t len, uint8_t bo);
    uint16_t crc16Modbus(const uint8_t *buf, size_t len);
};
