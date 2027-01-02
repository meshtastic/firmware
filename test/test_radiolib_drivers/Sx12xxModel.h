#pragma once

// A chip that remembers, for the SX126x and SX128x interface tests: its packet type and its registers. Canned replies
// cannot run an interface's own chip setup, which reads both back and resets the chip on the way.

#include "RecordingHal.h"

#include <map>
#include <string>

class Sx12xxModel
{
  public:
    struct Opcodes {
        uint8_t getPacketType, readRegister, writeRegister, getRssiInst, getIrqStatus;
        uint16_t versionRegister;
        const char *version;
    };

    explicit Sx12xxModel(const Opcodes &op) : op(op) { reset(); }

    // Answers for hal until its next reset().
    void attach(RecordingHal &hal)
    {
        reset();
        rssiRaw = 240; // -120 dBm, a quiet channel
        receiving = false;
        commandsInRx = 0;
        refuse = nullptr;
        hal.chip = [this](const uint8_t *out, size_t len, uint8_t *in) { transfer(out, len, in); };
    }

    // What a brownout leaves: GFSK packet type (0 on both families) and default registers.
    void reset()
    {
        packetType = 0;
        registers.clear();
        for (size_t i = 0; op.version[i]; i++)
            registers[op.versionRegister + i] = op.version[i];
    }

    std::vector<uint8_t> read(uint16_t addr, size_t n)
    {
        std::vector<uint8_t> out;
        for (size_t i = 0; i < n; i++)
            out.push_back(registers[addr + i]);
        return out;
    }

    uint8_t packetType = 0;
    uint8_t rssiRaw = 240; // -dBm * 2
    bool receiving = false;
    int commandsInRx = 0; // SetTx and modem settings sent while receiving, where the datasheets want standby first
    std::function<bool(const uint8_t *out, size_t len)> refuse; // the commands the chip answers with refusedStatus
    uint8_t refusedStatus = 0x08;                               // SX126x: command could not be processed

  private:
    // The same on both families
    static constexpr uint8_t SET_STANDBY = 0x80, SET_RX = 0x82, SET_TX = 0x83;
    static constexpr uint8_t SET_PACKET_TYPE = 0x8A, SET_MODULATION_PARAMS = 0x8B, SET_PACKET_PARAMS = 0x8C;

    void transfer(const uint8_t *out, size_t len, uint8_t *in)
    {
        memset(in, 0x04, len); // success, as RecordingHal's default
        if (len < 2)
            return;
        if (refuse && refuse(out, len)) {
            memset(in, refusedStatus, len);
            return;
        }
        if (receiving && (out[0] == SET_TX || out[0] == SET_MODULATION_PARAMS || out[0] == SET_PACKET_PARAMS))
            commandsInRx++;
        if (out[0] == SET_RX)
            receiving = true;
        else if (out[0] == SET_STANDBY || out[0] == SET_TX)
            receiving = false;
        const uint16_t addr = len > 2 ? (out[1] << 8) | out[2] : 0;
        if (out[0] == SET_PACKET_TYPE) {
            packetType = out[1];
        } else if (out[0] == op.writeRegister) {
            for (size_t i = 3; i < len; i++)
                registers[addr + i - 3] = out[i];
        } else if (out[0] == op.readRegister) {
            for (size_t i = 4; i < len; i++) // opcode, address, status
                in[i] = registers[addr + i - 4];
        } else if (out[0] == op.getPacketType) {
            answer(in, len, packetType);
        } else if (out[0] == op.getRssiInst) {
            answer(in, len, rssiRaw);
        } else if (out[0] == op.getIrqStatus) {
            answer(in, len, 0);
        }
    }

    // Data follows the opcode and a status byte.
    static void answer(uint8_t *in, size_t len, uint8_t value)
    {
        for (size_t i = 2; i < len; i++)
            in[i] = value;
    }

    const Opcodes op;
    std::map<uint16_t, uint8_t> registers;
};

// The last frame sent with this opcode, whole.
inline void assertLastSent(const RecordingHal &hal, const std::vector<uint8_t> &expected)
{
    const auto *t = hal.last({expected[0]});
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_UINT32(expected.size(), t->size());
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected.data(), t->data(), expected.size());
}
