#include "KeiMeshKeypad.h"
#include "DebugConfiguration.h"

#ifdef HAS_KEIMESH_KEYPAD

void KeiMeshKeypad::begin(uint8_t addr, TwoWire *wire)
{
    this->addr = addr;
    this->wire = wire;

    uint8_t id = 0;
    if (!readRegister(REG_ID, &id, 1) || id != ID_VALUE)
        LOG_WARN("KeiMesh keypad: unexpected ID 0x%02x", id);

    // Drop keys pressed while the host was booting; readKey() retries until this lands
    resetPending = !writeRegister(REG_CMD, CMD_RESET);
}

bool KeiMeshKeypad::readKey(uint8_t &key)
{
    if (resetPending) {
        resetPending = !writeRegister(REG_CMD, CMD_RESET);
        return false;
    }
    uint8_t count = 0;
    if (!readRegister(REG_FIFO_COUNT, &count, 1) || count == 0)
        return false;
    return readRegister(REG_FIFO, &key, 1);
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

bool KeiMeshKeypad::writeRegister(uint8_t reg, uint8_t value)
{
    if (!wire)
        return false;
    wire->beginTransmission(addr);
    wire->write(reg);
    wire->write(value);
    return wire->endTransmission() == 0;
}

#endif // HAS_KEIMESH_KEYPAD
