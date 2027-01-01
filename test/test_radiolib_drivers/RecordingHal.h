#pragma once

// A stand-in for the radio chip: records every SPI transaction and answers with scripted bytes.
// Shared by every chip family's tests in this suite; see test_main.cpp for why it is enough.

#include <RadioLib.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

class RecordingHal : public RadioLibHal
{
  public:
    // A scripted answer, chosen by the leading bytes (the opcode) of what the driver sent.
    struct Reply {
        std::vector<uint8_t> prefix;
        uint8_t after; // answer the after-th transaction following the match, 0 = the match itself.
                       // LRxxxx reads reply in a second transaction; prefix-less ones (IRQ status) need more
        std::vector<uint8_t> head;
        uint8_t fill; // every byte after head
    };

    // 0x04 decodes as success on every status-byte family: LRxxxx CMD_OK, SX126x DATA_AVAILABLE,
    // SX128x CMD_PROCESSED, and is neither 0x00 nor 0xFF (CHIP_NOT_FOUND).
    explicit RecordingHal(uint8_t defaultFill = 0x04) : RadioLibHal(0, 1, 0, 1, 2, 3), defaultFill(defaultFill) {}

    // Back to a fresh chip, keeping the allocation: see freshHal().
    void reset(uint8_t fill = 0x04)
    {
        transactions.clear();
        replies.clear();
        registerEcho = false;
        memset(registers, 0, sizeof(registers));
        defaultFill = fill;
        pending.clear();
        checks.clear();
        irqPin = RADIOLIB_NC;
        resetPin = RADIOLIB_NC;
        resetAt = 0;
        limited.clear();
        nowUs = 0;
    }

    std::vector<std::vector<uint8_t>> transactions;
    std::vector<Reply> replies;

    // SX127x mode: no status byte, and with RADIOLIB_SPI_PARANOID RadioLib reads every register write
    // back, so writes are stored and reads answered from the store.
    bool registerEcho = false;
    uint8_t registers[128] = {};

    void reply(std::vector<uint8_t> prefix, uint8_t fill, std::vector<uint8_t> head = {}, uint8_t after = 0)
    {
        replies.push_back({std::move(prefix), after, std::move(head), fill});
    }

    // The next `times` commands matching `prefix` are answered with `head` in the following transaction, ahead of any
    // reply() for the same prefix: a read that fails for a while and then works.
    void replyTimes(int times, std::vector<uint8_t> prefix, std::vector<uint8_t> head)
    {
        if (times > 0)
            limited.push_back({Reply{std::move(prefix), 1, std::move(head), defaultFill}, times});
    }

    // End every replyTimes() now, whatever its count has left.
    void endReplyTimes() { limited.clear(); }

    // Chip model: a command matching `prefix` whose bytes `accepts` refuses gets `status` in the first
    // byte of the next transaction, where an LRxxxx reports it: paranoid SPI's status read, or else the
    // next command's own status byte (see SENT_AFTER_REFUSAL).
    using Accepts = std::function<bool(const std::vector<uint8_t> &)>;
    void rejectUnless(std::vector<uint8_t> prefix, Accepts accepts, uint8_t status)
    {
        checks.push_back({std::move(prefix), std::move(accepts), status});
    }

    // Reads high, so RadioLib's blocking scanChannel() sees its IRQ and returns; every other pin is low.
    uint32_t irqPin = RADIOLIB_NC;

    // A hardware reset drops everything the chip was told: resetAt is the first transaction after the last one.
    uint32_t resetPin = RADIOLIB_NC;
    size_t resetAt = 0;

    const std::vector<uint8_t> *lastSinceReset(const std::vector<uint8_t> &prefix) const
    {
        for (size_t i = transactions.size(); i-- > resetAt;)
            if (startsWith(transactions[i].data(), transactions[i].size(), prefix))
                return &transactions[i];
        return nullptr;
    }

    // Transactions whose leading bytes are `prefix`.
    size_t count(const std::vector<uint8_t> &prefix) const
    {
        size_t n = 0;
        for (const auto &t : transactions)
            n += startsWith(t.data(), t.size(), prefix);
        return n;
    }

    const std::vector<uint8_t> *first(const std::vector<uint8_t> &prefix) const
    {
        for (const auto &t : transactions)
            if (startsWith(t.data(), t.size(), prefix))
                return &t;
        return nullptr;
    }

    const std::vector<uint8_t> *last(const std::vector<uint8_t> &prefix) const
    {
        for (auto it = transactions.rbegin(); it != transactions.rend(); ++it)
            if (startsWith(it->data(), it->size(), prefix))
                return &*it;
        return nullptr;
    }

    void pinMode(uint32_t, uint32_t) override {}
    void digitalWrite(uint32_t pin, uint32_t value) override
    {
        if (resetPin != RADIOLIB_NC && pin == resetPin && value == GpioLevelLow)
            resetAt = transactions.size();
    }
    uint32_t digitalRead(uint32_t pin) override { return irqPin != RADIOLIB_NC && pin == irqPin; } // BUSY low, irqPin high
    void attachInterrupt(uint32_t, void (*)(void), uint32_t) override {}
    void detachInterrupt(uint32_t) override {}
    void delay(RadioLibTime_t ms) override { nowUs += ms * 1000; }
    void delayMicroseconds(RadioLibTime_t us) override { nowUs += us; }
    // Advances on every read, so a RadioLib wait loop always reaches its timeout instead of spinning.
    RadioLibTime_t millis() override { return (nowUs += 1000) / 1000; }
    RadioLibTime_t micros() override { return nowUs += 1000; }
    long pulseIn(uint32_t, uint32_t, RadioLibTime_t) override { return 0; }
    int16_t spiBegin() override { return RADIOLIB_ERR_NONE; }
    void spiBeginTransaction() override {}
    void spiEndTransaction() override {}
    int16_t spiEnd() override { return RADIOLIB_ERR_NONE; }

    // int16_t since RadioLib 8.0. The modelled bus never fails: a chip that refuses a command answers
    // with a status byte, which is what the Check/Reply machinery below is for.
    int16_t spiTransfer(uint8_t *out, size_t len, uint8_t *in) override
    {
        transactions.emplace_back(out, out + len);
        if (registerEcho) {
            echoRegisters(out, len, in);
            return RADIOLIB_ERR_NONE;
        }
        // A due deferred reply wins over a direct match, and the first due one wins over any other: each
        // targets one transaction, so two due together is a test bug. Copies, so reply() cannot invalidate one.
        Reply due{};
        const Reply *r = nullptr;
        for (auto it = pending.begin(); it != pending.end();) {
            if (--it->second == 0) {
                if (!r)
                    due = it->first, r = &due;
                it = pending.erase(it);
            } else {
                ++it;
            }
        }
        bool answered = false;
        for (auto &l : limited) {
            if (!answered && l.second > 0 && startsWith(out, len, l.first.prefix)) {
                l.second--;
                pending.emplace_back(l.first, l.first.after);
                answered = true;
            }
        }
        for (const auto &c : replies) {
            if (answered && c.after)
                continue;
            if (!startsWith(out, len, c.prefix))
                continue;
            if (c.after)
                pending.emplace_back(c, c.after);
            else if (!r)
                r = &c;
        }
        for (const auto &c : checks)
            if (startsWith(out, len, c.prefix) && !c.accepts(transactions.back()))
                pending.emplace_back(Reply{{}, 1, {c.status}, defaultFill}, 1);
        for (size_t i = 0; i < len; i++)
            in[i] = !r ? defaultFill : (i < r->head.size() ? r->head[i] : r->fill);
        return RADIOLIB_ERR_NONE;
    }

  private:
    uint8_t defaultFill;
    std::vector<std::pair<Reply, int>> limited;     // replyTimes(), uses left
    std::vector<std::pair<Reply, uint8_t>> pending; // deferred replies, transactions still to wait
    struct Check {
        std::vector<uint8_t> prefix;
        Accepts accepts;
        uint8_t status;
    };
    std::vector<Check> checks;
    RadioLibTime_t nowUs = 0;

    static bool startsWith(const uint8_t *data, size_t len, const std::vector<uint8_t> &prefix)
    {
        return len >= prefix.size() && std::equal(prefix.begin(), prefix.end(), data);
    }

    // SX127x framing: first byte is the address, bit 7 set for a write; the rest is the burst.
    void echoRegisters(const uint8_t *out, size_t len, uint8_t *in)
    {
        const uint8_t addr = out[0] & 0x7F;
        in[0] = 0;
        for (size_t i = 1; i < len; i++) {
            uint8_t &reg = registers[(addr + i - 1) & 0x7F];
            if (out[0] & 0x80)
                reg = out[i], in[i] = 0;
            else
                in[i] = reg;
        }
    }
};

// How many times an LRxxxx command following a refused one reaches the chip. Paranoid SPI reads the
// status after every write and stops at the refusal. Without it (the shipped config) the refusal comes
// back in the next command's own status byte, after that command has gone out.
static constexpr uint32_t SENT_AFTER_REFUSAL = RADIOLIB_SPI_PARANOID ? 0 : 1;

// Big-endian opcode bytes, for the 16-bit LRxxxx command set.
inline std::vector<uint8_t> op16(uint16_t opcode)
{
    return {static_cast<uint8_t>(opcode >> 8), static_cast<uint8_t>(opcode & 0xFF)};
}

// A failed TEST_ASSERT longjmps out of the test, skipping destructors, so a test-local HAL would leak
// its transaction log and LeakSanitizer would turn every assertion failure into a crash. One static
// instance, reset per test, stays reachable.
inline RecordingHal &freshHal()
{
    static RecordingHal hal;
    hal.reset();
    return hal;
}
