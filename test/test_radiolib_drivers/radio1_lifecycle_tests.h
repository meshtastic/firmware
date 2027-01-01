#pragma once

// Radio 1 breaking at every point of its life, with the real drivers and radio 0 working beside it.
//
// One run takes a pair of radios through the stages in kStages: start, listen, a frame, its own packet, a packet on a path it
// only visits, waiting for radio 0's packet, upkeep, a settings change, and sleep and wake. The healthy run records every SPI
// transaction radio 1's driver makes. Each later run breaks radio 1's chip at one of them, in one of the ways in Fault, and
// then gives the firmware five minutes to sort itself out. Half of the runs stop after the stage that broke.
//
// What must hold after every run:
// - The node goes on: no reboot asked for, no assertion, no wait that never ends.
// - Radio 0 listens on the lead path and can send.
// - Radio 1 is honest: either it has been given up and its path moved, or its chip really is receiving.
// - A chip that stays dead is given up. One that only stumbled is not, unless it was starting.
// - Each radio that works reads the next frame, and nothing is sent before its channel scan has ended.
// - Radio 1 listens on the settings a healthy run ends with, and never sends without them, except for one packet if it
// resets in the middle of sending.
// - No single call takes longer than STALL_LIMIT_MS: the whole node waits for it.
// - Radio 1's trouble costs no airtime on paper, or one frame for a short fault: a channel that looks busy would keep radio 0
// from sending.
//
// Regressions guarded: a wait on an interrupt or on BUSY with no limit, an assertion or reboot for radio 1's fault, a start
// that fails part-way but counts as listening, radio 0 left silent by a packet of radio 1's that never ends, and a radio 1 that
// is given up in one place and still used in another.
//
// The clock is the test clock: a delay or one turn of a wait loop advances it, so a long stall costs no real time and can be
// measured. The table printed for each chip gives, per stage and fault, how runs ended and the longest the node stood still.
//
// Every step is broken in one or two of the ways, which takes seconds. LIFECYCLE_ALL=1 breaks each in all of them, which takes
// minutes: use it for a change to a driver or to how a radio recovers. LIFECYCLE_ONE runs one, with its log: see below.
//
// Not covered: the readout task, real interrupts and two tasks colliding, as native has none of them.

#include "RecordingHal.h"
#include "TestUtil.h"
#include "lr20x0_interface_tests.h"

#if MESHTASTIC_MAX_RADIOS > 1 && !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
#include "UptimeClock.h"
#include "airtime.h"
#include "main.h"
#include "mesh/LR1121Interface.h"
#include "mesh/MultiRadioInterface.h"
#include "mesh/PacketPool.h"
#include "mesh/SX1262Interface.h"
#include "mesh/SX1280Interface.h"
#include "platform/portduino/PortduinoGlue.h"
#include <csignal>
#include <map>
#include <unistd.h>

enum class Fault : uint8_t {
    Floating, // gone: every reply reads 0xFF
    Grounded, // gone: every reply reads 0x00
    Busy,     // hung: BUSY stays high
    Refuses,  // answers, but takes no command
    NoIrq,    // works, but its interrupt pin never rises
    Blip,     // gone for 20 transactions, then back with its settings lost
    Garbled,  // a loose wire: 3 transactions don't get through, so the chip may keep half of its settings
    Forgets,  // resets by itself once: answers, but has lost its settings
    IrqHigh,  // works, but its interrupt pin is stuck high, so it never rises
    Count
};
static const char *const kFaultNames[] = {"floating", "grounded", "BUSY high", "refuses",  "no IRQ",
                                          "blip",     "garbled",  "forgets",   "IRQ stuck"};
static bool faultIsForGood(Fault f)
{
    return f == Fault::Floating || f == Fault::Grounded || f == Fault::Busy || f == Fault::Refuses;
}

enum class Family : uint8_t { Sx126x, Sx128x, Lr11x0, Lr2021 };

/// Enough of each chip to run its driver: packet type, mode, interrupt flags and identity. Everything else is accepted.
class ModelChip : public LockingArduinoHal
{
  public:
    static constexpr uint32_t CS = 1, IRQ = 7, RST = 8, BUSY = 9;
    enum class Mode : uint8_t { Sleep, Standby, Rx, Tx };
    struct Transaction {
        uint8_t stage;
        uint16_t op;
    };

    ModelChip(Family family, uint32_t pinBase) : LockingArduinoHal(SPI, SPISettings()), family(family), pinBase(pinBase) {}

    Family family;
    uint32_t pinBase; // keeps the two chips' pins apart
    Mode mode = Mode::Standby;
    bool lora = false;
    uint32_t irq = 0;
    uint8_t rxLen = 0;
    uint32_t scanEndsMs = 0;
    int unscannedTransmissions = 0;                    // sent while the scan before it was still running
    int transmissions = 0, blindTransmissions = 0;     // blind: without a frequency, modulation or sync word set
    std::map<uint32_t, std::vector<uint8_t>> settings; // those three, as last accepted
    std::map<uint32_t, std::vector<uint8_t>> settingsAfterStart, settingsAfterChange;
    bool keepsStartSettings = true; // no settings change since its last reset
    void (*handler)() = nullptr;

    uint8_t stage = 0;
    std::vector<Transaction> log;
    size_t transactionCount = 0;
    Fault fault = Fault::Count;
    size_t faultAt = 0;

    bool broken() const
    {
        if (fault == Fault::Count || transactionCount < faultAt)
            return false;
        if (fault == Fault::Blip || fault == Fault::Garbled)
            return transactionCount < faultAt + (fault == Fault::Blip ? 20 : 3);
        return faultIsForGood(fault);
    }
    bool irqHigh()
    {
        finishScan();
        if (fault == Fault::IrqHigh && transactionCount >= faultAt)
            return true;
        return irq && !broken() && !(fault == Fault::NoIrq && transactionCount >= faultAt);
    }
    bool irqRises() { return irqHigh() && !(fault == Fault::IrqHigh && transactionCount >= faultAt); }
    bool holdsFrame() const { return irq & irqRxDone(); }
    void finishScan()
    {
        if (scanEndsMs && Time::getMillis() >= scanEndsMs) {
            scanEndsMs = 0;
            irq |= irqCadDone();
        }
    }
    void loseState()
    {
        mode = Mode::Standby;
        lora = false;
        irq = 0;
        scanEndsMs = 0;
        settings.clear();
        keepsStartSettings = true;
    }
    void frameArrives(uint8_t len)
    {
        if (mode != Mode::Rx || !lora)
            return;
        rxLen = len;
        irq |= irqRxDone();
    }

    void init() override {}
    void term() override {}
    void pinMode(uint32_t, uint32_t) override {}
    void digitalWrite(uint32_t pin, uint32_t value) override
    {
        if (pin == pinBase + RST && !value && !broken())
            loseState();
    }
    uint32_t digitalRead(uint32_t pin) override
    {
        if (pin == pinBase + BUSY)
            return limitBusyWait(pin, fault == Fault::Busy && broken());
        return pin == pinBase + IRQ && irqHigh();
    }
    void attachInterrupt(uint32_t, void (*cb)(void), uint32_t) override { handler = cb; }
    void detachInterrupt(uint32_t) override { handler = nullptr; }
    void delay(RadioLibTime_t ms) override { Time::advanceTestMillis(ms); }
    void delayMicroseconds(RadioLibTime_t) override {}
    void yield() override { Time::advanceTestMillis(1); }
    RadioLibTime_t millis() override
    {
        noteTimedWait();
        return Time::getMillis();
    }
    RadioLibTime_t micros() override { return (RadioLibTime_t)Time::getMillis() * 1000; }
    long pulseIn(uint32_t, uint32_t, RadioLibTime_t) override { return 0; }
    void spiBegin() override {}
    void spiBeginTransaction() override {}
    void spiEndTransaction() override {}
    void spiEnd() override {}
    uint32_t pinToInterrupt(uint32_t pin) override { return pin; }

    void spiTransfer(uint8_t *out, size_t len, uint8_t *in) override
    {
        const bool wide = family == Family::Lr11x0 || family == Family::Lr2021;
        const uint16_t op = wide ? (len > 1 ? (uint16_t)(out[0] << 8 | out[1]) : 0) : out[0];
        log.push_back({stage, op});
        transactionCount++;
        finishScan();
        if (transactionCount == faultAt && (fault == Fault::Forgets || fault == Fault::Blip))
            loseState();
        if (broken()) {
            static const uint8_t refusal[] = {0x0A, 0x14, 0x02, 0x02}; // each family's "command failed"
            memset(in,
                   fault == Fault::Refuses                                                       ? refusal[(int)family]
                   : fault == Fault::Floating || fault == Fault::Blip || fault == Fault::Garbled ? 0xFF
                                                                                                 : 0,
                   len);
            return;
        }
        if (wide)
            lrTransfer(op, out, len, in);
        else
            sxTransfer((uint8_t)op, out, len, in);
    }

  private:
    uint16_t lastOp = 0;

    uint32_t irqTxDone() const
    {
        static const uint32_t bits[] = {RADIOLIB_SX126X_IRQ_TX_DONE, RADIOLIB_SX128X_IRQ_TX_DONE, RADIOLIB_LR11X0_IRQ_TX_DONE,
                                        RADIOLIB_LR2021_IRQ_TX_DONE};
        return bits[(int)family];
    }
    uint32_t irqRxDone() const
    {
        static const uint32_t bits[] = {RADIOLIB_SX126X_IRQ_RX_DONE, RADIOLIB_SX128X_IRQ_RX_DONE, RADIOLIB_LR11X0_IRQ_RX_DONE,
                                        RADIOLIB_LR2021_IRQ_RX_DONE};
        return bits[(int)family];
    }
    uint32_t irqCadDone() const
    {
        static const uint32_t bits[] = {RADIOLIB_SX126X_IRQ_CAD_DONE, RADIOLIB_SX128X_IRQ_CAD_DONE, RADIOLIB_LR11X0_IRQ_CAD_DONE,
                                        RADIOLIB_LR2021_IRQ_CAD_DONE};
        return bits[(int)family];
    }
    void setTx()
    {
        mode = Mode::Standby; // over at once
        transmissions++;
        if (settings.size() < 3)
            blindTransmissions++;
        if (scanEndsMs)
            unscannedTransmissions++;
        scanEndsMs = 0;
        irq |= irqTxDone();
    }
    void fallAsleep(bool keepsSettings)
    {
        if (!keepsSettings)
            loseState();
        mode = Mode::Sleep;
    }
    void setCad()
    {
        mode = Mode::Standby;
        scanEndsMs = Time::getMillis() + 3;
    }

    static void put(uint8_t *in, size_t len, size_t at, uint8_t value)
    {
        if (at < len)
            in[at] = value;
    }

    void sxTransfer(uint8_t op, const uint8_t *out, size_t len, uint8_t *in)
    {
        const bool sx128 = family == Family::Sx128x;
        memset(in, 0, len);
        put(in, len, 0, 0x04); // success for both, in whichever byte the family reads it
        put(in, len, 1, 0x04);
        if (op == RADIOLIB_SX126X_CMD_SET_RF_FREQUENCY || op == RADIOLIB_SX126X_CMD_SET_MODULATION_PARAMS) // same on both
            settings[op].assign(out + 1, out + len);
        else if (op == (sx128 ? RADIOLIB_SX128X_CMD_WRITE_REGISTER : RADIOLIB_SX126X_CMD_WRITE_REGISTER) &&
                 (out[1] << 8 | out[2]) ==
                     (sx128 ? RADIOLIB_SX128X_REG_LORA_SYNC_WORD_MSB : RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB))
            settings[op].assign(out + 3, out + len);
        switch (op) {
        case RADIOLIB_SX126X_CMD_SET_SLEEP: // these five are the same on both
            fallAsleep(out[1] & (sx128 ? RADIOLIB_SX128X_SLEEP_DATA_RAM_RETAIN : RADIOLIB_SX126X_SLEEP_START_WARM));
            return;
        case RADIOLIB_SX126X_CMD_SET_STANDBY:
            mode = Mode::Standby;
            return;
        case RADIOLIB_SX126X_CMD_SET_RX:
            mode = Mode::Rx;
            return;
        case RADIOLIB_SX126X_CMD_SET_TX:
            setTx();
            return;
        case RADIOLIB_SX126X_CMD_SET_CAD:
            setCad();
            return;
        case RADIOLIB_SX126X_CMD_SET_PACKET_TYPE:
            lora = out[1] == RADIOLIB_SX126X_PACKET_TYPE_LORA; // the same value on both
            return;
        default:
            break;
        }
        if (op == (sx128 ? RADIOLIB_SX128X_CMD_GET_PACKET_TYPE : RADIOLIB_SX126X_CMD_GET_PACKET_TYPE)) {
            put(in, len, 2, lora ? RADIOLIB_SX126X_PACKET_TYPE_LORA : 0);
        } else if (op == (sx128 ? RADIOLIB_SX128X_CMD_GET_IRQ_STATUS : RADIOLIB_SX126X_CMD_GET_IRQ_STATUS)) {
            put(in, len, 2, (uint8_t)(irq >> 8));
            put(in, len, 3, (uint8_t)irq);
        } else if (op == (sx128 ? RADIOLIB_SX128X_CMD_CLEAR_IRQ_STATUS : RADIOLIB_SX126X_CMD_CLEAR_IRQ_STATUS)) {
            irq &= ~(uint32_t)(out[1] << 8 | out[2]);
        } else if (op == (sx128 ? RADIOLIB_SX128X_CMD_GET_RX_BUFFER_STATUS : RADIOLIB_SX126X_CMD_GET_RX_BUFFER_STATUS)) {
            put(in, len, 2, rxLen);
        } else if (op == (sx128 ? RADIOLIB_SX128X_CMD_READ_REGISTER : RADIOLIB_SX126X_CMD_READ_REGISTER)) {
            const uint16_t addr = (uint16_t)(out[1] << 8 | out[2]);
            if (addr == (sx128 ? RADIOLIB_SX128X_REG_VERSION_STRING : RADIOLIB_SX126X_REG_VERSION_STRING))
                for (size_t i = 0; i < 6; i++)
                    put(in, len, 4 + i, (uint8_t)(sx128 ? RADIOLIB_SX1280_CHIP_TYPE : RADIOLIB_SX1262_CHIP_TYPE)[i]);
        }
    }

    // A reply comes in the transfer after its command, behind one status byte (LR11x0) or two (LR2021). With nothing asked,
    // the same transfer reads the status and then the interrupt flags.
    void lrTransfer(uint16_t op, const uint8_t *out, size_t len, uint8_t *in)
    {
        const bool lr2021 = family == Family::Lr2021;
        static const uint8_t lr11Modes[] = {RADIOLIB_LR11X0_STAT_2_MODE_SLEEP, RADIOLIB_LR11X0_STAT_2_MODE_STBY_RC,
                                            RADIOLIB_LR11X0_STAT_2_MODE_RX, RADIOLIB_LR11X0_STAT_2_MODE_TX};
        static const uint8_t lr20Modes[] = {0, 1, 4, 5};
        memset(in, 0, len);
        put(in, len, 0, 0x04);
        put(in, len, 1, lr2021 ? lr20Modes[(int)mode] : lr11Modes[(int)mode]);
        const uint16_t asked = lastOp;
        lastOp = op;
        if (op == 0) {
            const size_t data = lr2021 ? 2 : 1;
            if (asked == RADIOLIB_LR2021_CMD_GET_VERSION) { // the same number on both
                if (!lr2021)
                    put(in, len, data, 0x22);
                put(in, len, data + (lr2021 ? 0 : 1), lr2021 ? 0x01 : RADIOLIB_LR11X0_DEVICE_LR1121);
                put(in, len, data + (lr2021 ? 1 : 2), lr2021 ? 0x18 : 0x01);
            } else if (asked == (lr2021 ? RADIOLIB_LR2021_CMD_GET_PACKET_TYPE : RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE)) {
                const uint8_t loraType = lr2021 ? RADIOLIB_LR2021_PACKET_TYPE_LORA : RADIOLIB_LR11X0_PACKET_TYPE_LORA;
                put(in, len, data, lora ? loraType : (uint8_t)(loraType + 1));
            } else if (asked == (lr2021 ? RADIOLIB_LR2021_CMD_GET_RX_PKT_LENGTH : RADIOLIB_LR11X0_CMD_GET_RX_BUFFER_STATUS)) {
                put(in, len, data + (lr2021 ? 1 : 0), rxLen);
            } else if (asked == RADIOLIB_LR2021_CMD_GET_RX_FIFO_LEVEL && lr2021) {
                put(in, len, data + 1, rxLen);
            } else if (len >= 6) {
                for (size_t i = 0; i < 4; i++)
                    in[2 + i] = (uint8_t)(irq >> (24 - 8 * i));
            }
            return;
        }
        if (op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_RF_FREQUENCY : RADIOLIB_LR11X0_CMD_SET_RF_FREQUENCY) ||
            op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_LORA_MODULATION_PARAMS : RADIOLIB_LR11X0_CMD_SET_MODULATION_PARAMS) ||
            op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_LORA_SYNCWORD : RADIOLIB_LR11X0_CMD_SET_LORA_SYNC_WORD))
            settings[op].assign(out + 2, out + len);
        if (op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_SLEEP : RADIOLIB_LR11X0_CMD_SET_SLEEP)) {
            fallAsleep(out[2] & (lr2021 ? RADIOLIB_LR2021_SLEEP_RETENTION_ENABLED : RADIOLIB_LR11X0_SLEEP_RETENTION_ENABLED));
        } else if (op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_STANDBY : RADIOLIB_LR11X0_CMD_SET_STANDBY)) {
            mode = Mode::Standby;
        } else if (op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_RX : RADIOLIB_LR11X0_CMD_SET_RX)) {
            mode = Mode::Rx;
        } else if (op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_TX : RADIOLIB_LR11X0_CMD_SET_TX)) {
            setTx();
        } else if (op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_LORA_CAD : RADIOLIB_LR11X0_CMD_SET_CAD)) {
            setCad();
        } else if (op == (lr2021 ? RADIOLIB_LR2021_CMD_SET_PACKET_TYPE : RADIOLIB_LR11X0_CMD_SET_PACKET_TYPE)) {
            lora = len > 2 && out[2] == (lr2021 ? RADIOLIB_LR2021_PACKET_TYPE_LORA : RADIOLIB_LR11X0_PACKET_TYPE_LORA);
        } else if (op == (lr2021 ? RADIOLIB_LR2021_CMD_CLEAR_IRQ : RADIOLIB_LR11X0_CMD_CLEAR_IRQ) && len >= 6) {
            irq &= ~((uint32_t)out[2] << 24 | (uint32_t)out[3] << 16 | (uint32_t)out[4] << 8 | out[5]);
        }
    }
};

/// What the main loop does for a radio, callable from a test
class LifeRadio
{
  public:
    virtual ~LifeRadio() = default;
    virtual void runThread() = 0;
    virtual bool believesReceiving() const = 0;
};

template <class Driver> class LifeDriver : public Driver, public LifeRadio
{
  public:
    explicit LifeDriver(ModelChip *chip)
        : Driver(chip, chip->pinBase + ModelChip::CS, chip->pinBase + ModelChip::IRQ, chip->pinBase + ModelChip::RST,
                 chip->pinBase + ModelChip::BUSY)
    {
    }
    void runThread() override { this->run(); }
    bool believesReceiving() const override { return this->isReceiving; }
};

struct LifeRun {
    ModelChip chip0, chip1;
    RadioLibInterface *radio0, *radio1;
    LifeRadio *life0, *life1;
    std::unique_ptr<MultiRadioInterface> node;
    uint32_t longestStall = 0, allStalls = 0;
    bool falselyHeard = false; // after upkeep, radio 1's path counted as heard with its receiver off
    PacketId nextId = 1;

    template <class Driver> static LifeRun *make(Family family)
    {
        auto *run = new LifeRun(family);
        auto *a = new LifeDriver<SX1262Interface>(&run->chip0);
        auto *b = new LifeDriver<Driver>(&run->chip1);
        run->radio0 = a, run->life0 = a;
        run->radio1 = b, run->life1 = b;
        a->setTransmitPeer(b, false);
        b->setTransmitPeer(a, false);
        run->node.reset(new MultiRadioInterface(std::unique_ptr<RadioInterface>(a), std::unique_ptr<RadioInterface>(b)));
        return run;
    }

    /// One call of the main loop: nothing else on the node runs until it returns
    template <class F> void step(F f)
    {
        const uint32_t before = Time::getMillis();
        f();
        const uint32_t took = Time::getMillis() - before;
        longestStall = std::max(longestStall, took);
        allStalls += took;
    }
    bool has1() const { return node->getRadio(1) != nullptr; }
    void threads()
    {
        for (int i = 0; i < 6; i++) {
            for (ModelChip *chip : {&chip0, &chip1})
                if (chip->irqRises() && chip->handler)
                    chip->handler();
            step([&] { life0->runThread(); });
            if (has1())
                step([&] { life1->runThread(); });
            Time::advanceTestMillis(500);
        }
    }
    void poll()
    {
        step([&] { radio0->pollMissedIrqs(); });
        if (has1())
            step([&] { radio1->pollMissedIrqs(); });
    }
    void upkeep()
    {
        for (RadioLibInterface *radio : {radio0, has1() ? radio1 : nullptr})
            if (radio) {
                step([&] { radio->updateNoiseFloor(); });
                step([&] { radio->periodicRadioMaintenance(); });
            }
    }
    void send(uint8_t pathId)
    {
        meshtastic_MeshPacket *p = packetPool.allocZeroed();
        TEST_ASSERT_NOT_NULL_MESSAGE(p, "a run leaked its packets");
        p->id = nextId++;
        p->from = 0x1234;
        p->to = NODENUM_BROADCAST;
        p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
        p->encrypted.size = 8;
        const PathRef path = radioPathService.refFor(pathId);
        TEST_ASSERT_TRUE(radioPathService.bindPacket(p, path, 0));
        step([&] { (void)node->send(p); });
        threads();
        poll();
        threads();
    }
    void idle(int minutes)
    {
        for (int i = 0; i < minutes; i++) {
            for (int j = 0; j < 2; j++) {
                Time::advanceTestMillis(30000);
                poll();
                threads();
            }
            upkeep();
            if (has1() && !radio1->isDisabled() && !life1->believesReceiving() &&
                radioPathService.pathReceives(radioPathService.refFor(1)))
                falselyHeard = true;
            threads();
        }
    }
    void changeSettings()
    {
        step([&] { node->dropPathWork(); });
        chip1.keepsStartSettings = false; // before it, as a reset in the middle of it starts afresh
        step([&] { (void)node->reconfigure(); });
        if (!chip1.keepsStartSettings)
            chip1.settingsAfterChange = chip1.settings;
        step([&] { node->resumePathWork(); });
        threads();
    }

  private:
    explicit LifeRun(Family family) : chip0(Family::Sx126x, 100), chip1(family, 200) {}
};

struct Stage {
    const char *name;
    void (*run)(LifeRun &);
};
static const Stage kStages[] = {
    {"start", [](LifeRun &r) { r.step([&] { (void)r.node->init(); }); }},
    {"listen",
     [](LifeRun &r) {
         r.threads();
         r.poll();
     }},
    {"frame in",
     [](LifeRun &r) {
         r.chip1.frameArrives(8); // shorter than a header, so it is read out and then dropped
         r.threads();
         r.poll();
         r.threads();
     }},
    {"send", [](LifeRun &r) { r.send(1); }},
    {"visit", [](LifeRun &r) { r.send(2); }},
    {"radio 0 sends", [](LifeRun &r) { r.send(0); }},
    {"upkeep",
     [](LifeRun &r) {
         Time::advanceTestMillis(61000);
         r.upkeep();
         r.poll();
         r.threads();
     }},
    {"settings", [](LifeRun &r) { r.changeSettings(); }},
    {"sleep, wake",
     [](LifeRun &r) {
         r.step([&] { r.node->dropPathWork(); });
         r.step([&] { (void)r.node->sleep(); });
         r.changeSettings();
     }},
    {"idle", [](LifeRun &r) { r.idle(1); }},
};
static constexpr size_t STAGE_COUNT = sizeof(kStages) / sizeof(kStages[0]);

class NoLog : public Print
{
  public:
    size_t write(uint8_t) override { return 1; }
    size_t write(const uint8_t *, size_t size) override { return size; }
};

static char lifeLabel[120]; // the run in progress, for an assertion in the driver to name
static void lifeAborted(int)
{
    (void)!write(STDOUT_FILENO, lifeLabel, strlen(lifeLabel));
    _exit(134);
}

static void configureLifecyclePaths(bool wide)
{
    configureEu868WithBeaconTarget();
    moduleConfig.mesh_beacon.broadcast_targets_count = 2;
    for (int i = 0; i < 2; i++) {
        auto &target = moduleConfig.mesh_beacon.broadcast_targets[i];
        target = meshtastic_ModuleConfig_MeshBeaconConfig_BroadcastTarget_init_zero;
        target.has_preset = true;
        target.preset =
            i ? meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST : meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
        target.region = wide ? meshtastic_Config_LoRaConfig_RegionCode_LORA_24 : meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    }
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8(3, radioPathService.publishedPathCount());
}

struct Cell {
    unsigned givenUp = 0, working = 0;
    uint32_t longestStall = 0, allStalls = 0;
};

/// One whole life. Returns why it is wrong, or an empty string.
/// All the time on the air that the node has recorded for frames it heard
static uint32_t heardAirtime()
{
    uint32_t total = 0;
    for (reportTypes type : {RX_LOG, RX_ALL_LOG}) {
        uint32_t hours[AirTime::getPeriodsToLog()] = {};
        TEST_ASSERT_TRUE(airTime->airtimeReport(type, hours, AirTime::getPeriodsToLog()));
        for (uint32_t ms : hours)
            total += ms;
    }
    return total;
}

static std::string checkLife(LifeRun &run, bool wide, unsigned stage, const ModelChip *healthy, uint32_t healthyAirtime,
                             bool &givenUp)
{
    RadioLibInterface *const radio1 = run.has1() ? run.radio1 : nullptr;
    givenUp = !radio1 || radio1->isDisabled();
    const int before = run.chip0.transmissions;
    run.send(0);
    if (rebootAtMsec)
        return "the node asked for a reboot";
    if (portduino_status.LoRa_in_error)
        return "every radio was asked to start again";
    if (run.chip0.mode != ModelChip::Mode::Rx || !run.life0->believesReceiving())
        return "radio 0 is not listening";
    if (run.chip0.transmissions != before + 1)
        return "radio 0 could not send";
    // A chip that is back in time for the read answers it, so a short fault may cost one frame
    const uint32_t allowed = healthyAirtime + (faultIsForGood(run.chip1.fault) ? 0 : 1000);
    if (healthy && heardAirtime() > allowed)
        return "airtime was recorded for frames that never came";
    if (faultIsForGood(run.chip1.fault) && !givenUp)
        return "a dead radio 1 was not given up";
    if (!faultIsForGood(run.chip1.fault) && givenUp && stage > 1)
        return "radio 1 stumbled once and was given up";
    // A settings change always sets long interleaving. Until then it depends on the driver, and on whether the chip has been
    // reset.
    if (!givenUp && healthy && run.chip1.settings != healthy->settingsAfterChange &&
        !(run.chip1.keepsStartSettings &&
          (run.chip1.settings == healthy->settingsAfterStart || run.chip1.settings == healthy->settings)))
        return "radio 1 is on the wrong settings";
    // A chip can still reset between the last check and the command to send
    const bool sending = stage == 4 || stage == 5; // "send" and "visit", counted from 1
    if (run.chip1.blindTransmissions > (sending && run.chip1.fault == Fault::Forgets ? 1 : 0))
        return "radio 1 sent without its settings";
    if (run.chip1.unscannedTransmissions || run.chip0.unscannedTransmissions)
        return "a packet was sent before the channel scan had ended";
    for (ModelChip *chip : {&run.chip0, givenUp ? nullptr : &run.chip1})
        if (chip) {
            chip->frameArrives(8);
            run.poll();
            run.threads();
            if (chip->holdsFrame())
                return chip == &run.chip0 ? "radio 0 did not read a frame" : "radio 1 works, but did not read a frame";
        }
    if (run.falselyHeard)
        return "radio 1's path counted as heard while it was not listening";
    if (!givenUp && !(run.chip1.mode == ModelChip::Mode::Rx && run.chip1.lora))
        return "radio 1 counts as working, but its chip is not receiving";
    if (!givenUp && !radioPathService.pathReceives(radioPathService.refFor(1)))
        return "radio 1 works, but its path counts as unheard";
    if (givenUp && radioPathService.pathReceives(radioPathService.refFor(1)))
        return "radio 1 is given up, but its path counts as heard";
    if (givenUp && !wide) {
        run.send(1);
        if (run.chip0.transmissions != before + 2)
            return "radio 0 did not take over radio 1's path";
    }
    return "";
}

/// The longest one call of the main loop may take because radio 1 is broken. Radio 0 hears nothing meanwhile, and the watchdog
/// restarts the node at 90 s. Up to four commands time out after 1 s each, in a wake. A start takes longer, as each command in it
/// has RadioLib's own limit of 1 s.
static constexpr uint32_t STALL_LIMIT_MS = 4000, START_STALL_LIMIT_MS = 10000;
/// A chip that answers chipAnswers() and then dies, or refuses everything, before RadioLib has read its version still gets
/// RadioLib's whole wait, 10 to 30 s. Those are its first commands in the start.
static constexpr size_t STEPS_BEFORE_IDENTITY = 5;

template <class Driver> struct Lifecycle {
    const char *name;
    Family family;
    std::shared_ptr<LifeRun> run;
    std::vector<ModelChip::Transaction> log;
    uint32_t longestStall = 0, allStalls = 0;
    bool givenUp = false;

    std::string live(Fault fault, size_t at, const ModelChip *healthy = nullptr, uint32_t healthyAirtime = 0,
                     bool stopEarly = false)
    {
        Time::setTestMillis(100000);
        rebootAtMsec = 0;
        portduino_status.LoRa_in_error = false;
        config.lora.override_duty_cycle = true;
        const bool wide = family == Family::Sx128x;
        configureLifecyclePaths(wide);
        delete airTime;
        airTime = new AirTime();
        run.reset(LifeRun::make<Driver>(family));
        run->chip1.fault = fault;
        run->chip1.faultAt = at;
        for (size_t s = 0; s < STAGE_COUNT; s++) {
            run->chip1.stage = (uint8_t)s;
            kStages[s].run(*run);
            if (s == 0)
                run->chip1.settingsAfterStart = run->chip1.settings;
            if (stopEarly && at && run->chip1.transactionCount >= at)
                break; // so that a later settings change can't put right what the fault left wrong
        }
        log = run->chip1.log;
        run->idle(5);
        const unsigned stage = at && at <= log.size() ? log[at - 1].stage + 1 : 0; // that it broke in
        const std::string wrong = checkLife(*run, wide, stage, healthy, healthyAirtime, givenUp);
        longestStall = run->longestStall;
        allStalls = run->allStalls;
        return wrong;
    }
};

template <class Driver> static void breakAtEveryStep(const char *name, Family family)
{
    RadioLibInterface *const savedInstance = RadioLibInterface::instance;
    AirTime *const savedAirTime = airTime;
    airTime = new AirTime();
    NoLog noLog;
    std::signal(SIGABRT, lifeAborted);

    // LIFECYCLE_ONE="SX1262,6,120" runs that chip's life with fault 6 at step 120 first, with its log; step 0 is the healthy one
    char oneName[16] = "";
    unsigned oneFault = 0, oneStep = 0;
    if (const char *one = getenv("LIFECYCLE_ONE"))
        (void)sscanf(one, "%15[^,],%u,%u", oneName, &oneFault, &oneStep);
    if (!strcmp(oneName, name)) {
        Lifecycle<Driver> life{name, family};
        Lifecycle<Driver> sound{name, family};
        (void)sound.live(Fault::Count, 0);
        const ModelChip expected = sound.run->chip1;
        const uint32_t airtime = heardAirtime();
        sound.run.reset();
        printf("LIFECYCLE_ONE begins\n");
        const std::string wrong = life.live(oneStep ? (Fault)oneFault : Fault::Count, oneStep, &expected, airtime);
        printf("LIFECYCLE_ONE %s: given up %d, stalls %u/%u ms, %s\n", getenv("LIFECYCLE_ONE"), life.givenUp, life.longestStall,
               life.allStalls, wrong.c_str());
    }
    console->setDestination(&noLog);

    Cell cells[STAGE_COUNT][(int)Fault::Count];
    snprintf(lifeLabel, sizeof(lifeLabel), "\nABORTED: %s, healthy\n", name);
    Lifecycle<Driver> healthyLife{name, family};
    std::string healthy = healthyLife.live(Fault::Count, 0);
    if (healthyLife.givenUp)
        healthy = "a healthy radio 1 was given up";
    const auto &log = healthyLife.log;
    const ModelChip healthyChip = healthyLife.run->chip1;
    const uint32_t healthyAirtime = heardAirtime();
    healthyLife.run.reset(); // its radios share globals with the next ones

    const bool everyLife = getenv("LIFECYCLE_ALL") != nullptr;
    unsigned runs = 0, failures = 0;
    std::string firstFailures;
    for (size_t i = 0; healthy.empty() && i < log.size(); i++) {
        if (i && log[i].op == log[i - 1].op && log[i].stage == log[i - 1].stage)
            continue; // the same command again, as in a firmware patch
        for (int f = 0; f < (int)Fault::Count; f++) {
            if (!everyLife && i % 7 != (size_t)f % 7)
                continue;
            char where[100];
            snprintf(where, sizeof(where), "%s, %s at step %u of %u (%s, command 0x%04x)", name, kFaultNames[f], (unsigned)i + 1,
                     (unsigned)log.size(), kStages[log[i].stage].name, log[i].op);
            snprintf(lifeLabel, sizeof(lifeLabel), "\nABORTED: %s\n", where);
            Lifecycle<Driver> life{name, family};
            std::string wrong = life.live((Fault)f, i + 1, &healthyChip, healthyAirtime, (i + f) & 1);
            runs++;
            Cell &cell = cells[log[i].stage][f];
            life.givenUp ? cell.givenUp++ : cell.working++;
            cell.longestStall = std::max(cell.longestStall, life.longestStall);
            cell.allStalls = std::max(cell.allStalls, life.allStalls);
            const uint32_t limit = log[i].stage ? STALL_LIMIT_MS : i < STEPS_BEFORE_IDENTITY ? 60000 : START_STALL_LIMIT_MS;
            if (wrong.empty() && life.longestStall > limit)
                wrong = "the node stood still for " + std::to_string(life.longestStall / 1000) + " s";
            if (!wrong.empty() && ++failures <= 25)
                firstFailures += std::string("\n  ") + where + ": " + wrong;
        }
    }

    console->setDestination(&Serial);
    std::signal(SIGABRT, SIG_DFL);
    Time::useTestClock = false;
    rebootAtMsec = 0;
    portduino_status.LoRa_in_error = false;
    delete airTime;
    airTime = savedAirTime;
    RadioLibInterface::instance = savedInstance;
    radioPathService.reset();

    printf("\n%s as radio 1: %u lives. Given up / still working, then the longest stall and the sum of them, in seconds.\n%-14s",
           name, runs, "broken during");
    for (const char *fault : kFaultNames)
        printf("%-19s", fault);
    for (size_t s = 0; s < STAGE_COUNT; s++) {
        printf("\n%-14s", kStages[s].name);
        for (const Cell &cell : cells[s]) {
            char text[40];
            snprintf(text, sizeof(text), "%u/%u %.1f %.0f", cell.givenUp, cell.working, cell.longestStall / 1000.0,
                     cell.allStalls / 1000.0);
            printf("%-19s", cell.givenUp + cell.working ? text : "-");
        }
    }
    printf("\n");
    TEST_ASSERT_TRUE_MESSAGE(healthy.empty(), healthy.c_str());
    char summary[40];
    snprintf(summary, sizeof(summary), "%u of %u lives went wrong:", failures, runs);
    TEST_ASSERT_TRUE_MESSAGE(failures == 0, (summary + firstFailures).c_str());
}

// Each radio's readout task runs commands in the middle of the other's wait for BUSY. Were the two waits kept as one, a hung
// chip would hold up the node for as long as the other radio has traffic. RadioLib's own timed waits must keep their own limit.
static void test_radioLib_busyWaitsOfTwoTasksEndApart()
{
    struct Waits : LockingArduinoHal {
        using LockingArduinoHal::limitBusyWait;
        using LockingArduinoHal::noteTimedWait;
    };
    const uint32_t pinA = 100 + ModelChip::BUSY, pinB = 200 + ModelChip::BUSY; // the two that the tests above have watched
    int taskA, taskB;
    Time::setTestMillis(100000);
    LockingArduinoHal::testTask = &taskA;
    TEST_ASSERT_EQUAL_UINT32(1, Waits::limitBusyWait(pinA, 1));
    Time::advanceTestMillis(600);
    LockingArduinoHal::testTask = &taskB;
    Waits::noteTimedWait();
    TEST_ASSERT_EQUAL_UINT32(1, Waits::limitBusyWait(pinB, 1));
    Time::advanceTestMillis(500);
    LockingArduinoHal::testTask = &taskA;
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, Waits::limitBusyWait(pinA, 1), "1.1 s after it began");
    Time::advanceTestMillis(600);
    LockingArduinoHal::testTask = &taskB;
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, Waits::limitBusyWait(pinB, 1), "1.1 s after it began");

    TEST_ASSERT_EQUAL_UINT32(1, Waits::limitBusyWait(pinB, 1));
    Time::advanceTestMillis(1100);
    Waits::noteTimedWait();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, Waits::limitBusyWait(pinB, 1), "RadioLib is timing this one itself");
    (void)Waits::limitBusyWait(pinB, 0);
    LockingArduinoHal::testTask = nullptr;
    Time::useTestClock = false;
}

static void test_lifecycle_sx1262_brokenAtEveryStep()
{
    breakAtEveryStep<SX1262Interface>("SX1262", Family::Sx126x);
}
static void test_lifecycle_sx1280_brokenAtEveryStep()
{
    breakAtEveryStep<SX1280Interface>("SX1280", Family::Sx128x);
}
static void test_lifecycle_lr1121_brokenAtEveryStep()
{
    breakAtEveryStep<LR1121Interface>("LR1121", Family::Lr11x0);
}
static void test_lifecycle_lr2021_brokenAtEveryStep()
{
    breakAtEveryStep<LR2021Interface>("LR2021", Family::Lr2021);
}
#endif

static void runRadio1LifecycleTests()
{
#if MESHTASTIC_MAX_RADIOS > 1 && !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_lifecycle_sx1262_brokenAtEveryStep);
    RUN_TEST(test_lifecycle_sx1280_brokenAtEveryStep);
    RUN_TEST(test_lifecycle_lr1121_brokenAtEveryStep);
    RUN_TEST(test_lifecycle_lr2021_brokenAtEveryStep);
    RUN_TEST(test_radioLib_busyWaitsOfTwoTasksEndApart);
#endif
}
