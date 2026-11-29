#pragma once

#include "configuration.h"
#include <Wire.h>

// KeiMesh 4x3 phone keypad: a CH32V003 does the matrix scan and multi-tap, and queues
// CardKB-style key codes (ASCII, 0x08, 0x0d, 0x1b, 0xb4-0xb7) in a FIFO read over I2C.
class KeiMeshKeypad
{
  public:
    static constexpr uint8_t REG_ID = 0x00;
    static constexpr uint8_t REG_FIFO_COUNT = 0x02;
    static constexpr uint8_t REG_FIFO = 0x03;
    static constexpr uint8_t REG_CMD = 0x09;

    static constexpr uint8_t ID_VALUE = 0x4B;
    static constexpr uint8_t CMD_RESET = 0x01;
    static constexpr uint8_t FIFO_SIZE = 32;

    void begin(uint8_t addr, TwoWire *wire);

    // Reads up to maxLen queued key codes into buf, returning how many were read.
    uint8_t readKeys(uint8_t *buf, uint8_t maxLen);

  private:
    bool readRegister(uint8_t reg, uint8_t *buf, uint8_t len);
    void writeRegister(uint8_t reg, uint8_t value);

    TwoWire *wire = nullptr;
    uint8_t addr = KEIMESH_KB_ADDR;
};
