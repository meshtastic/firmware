#pragma once

#include <stdint.h>

// Sensirion CRC-8 (polynomial 0x31, init 0xFF) over one 16-bit word, STS3x-DIS datasheet 4.12
constexpr uint8_t sensirionCrc8(uint8_t msb, uint8_t lsb)
{
    uint8_t crc = 0xFF;
    const uint8_t bytes[2] = {msb, lsb};
    for (uint8_t i = 0; i < 2; i++) {
        crc ^= bytes[i];
        for (uint8_t bit = 0; bit < 8; bit++)
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
    return crc;
}

// The scan reads the STS3x status register (command 0xF32D): two bytes and their CRC. The CRC also rejects a floating
// bus (FF FF FF) and a part that ignores the command and reads back zeros (00 00 00).
constexpr bool matchesSts3xStatusReply(uint8_t msb, uint8_t lsb, uint8_t crc)
{
    return sensirionCrc8(msb, lsb) == crc;
}

constexpr float sts3xTemperatureC(uint16_t raw)
{
    return -45.0f + 175.0f * (float)raw / 65535.0f;
}
