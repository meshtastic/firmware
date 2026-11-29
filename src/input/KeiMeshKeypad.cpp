#include "KeiMeshKeypad.h"
#include "DebugConfiguration.h"

void KeiMeshKeypad::begin(uint8_t addr, TwoWire *wire)
{
    this->addr = addr;
    this->wire = wire;

    uint8_t id = 0;
    if (!readRegister(REG_ID, &id, 1) || id != ID_VALUE)
        LOG_WARN("KeiMesh keypad: unexpected ID 0x%02x", id);

    // Drop keys pressed while the host was booting
    writeRegister(REG_CMD, CMD_RESET);
}

uint8_t KeiMeshKeypad::readKeys(uint8_t *buf, uint8_t maxLen)
{
    uint8_t count = 0;
    if (!readRegister(REG_FIFO_COUNT, &count, 1) || count == 0)
        return 0;
    if (count > maxLen)
        count = maxLen;
    return readRegister(REG_FIFO, buf, count) ? count : 0;
}

bool KeiMeshKeypad::readRegister(uint8_t reg, uint8_t *buf, uint8_t len)
{
    if (!wire)
        return false;
    wire->beginTransmission(addr);
    wire->write(reg);
    if (wire->endTransmission() != 0)
        return false;
    if (wire->requestFrom(addr, len) != len)
        return false;
    for (uint8_t i = 0; i < len; i++)
        buf[i] = wire->read();
    return true;
}

void KeiMeshKeypad::writeRegister(uint8_t reg, uint8_t value)
{
    if (!wire)
        return;
    wire->beginTransmission(addr);
    wire->write(reg);
    wire->write(value);
    wire->endTransmission();
}
