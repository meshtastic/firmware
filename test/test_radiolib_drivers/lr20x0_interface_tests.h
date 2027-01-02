#pragma once

// LR20x0Interface::isChannelActive() in src/mesh/LR20x0Interface.cpp, run against the modelled LR2021
// in lr2021_tests.h. The tests there pin what RadioLib sends for a given config; these pin the config
// the firmware builds. A detected preamble must be reported busy, and that needs a CAD the chip
// accepts. develop sends exit byte 0x01 from its own local CAD_EXIT_MODE_RX and is fine; an interface
// that sent RadioLib's RADIOLIB_LR2021_CAD_EXIT_MODE_RX (0x02) instead would have its scan refused
// (-706), read the error as a free channel, and transmit over live frames - 16/16 on the bench, and
// 539 scans without a busy verdict on a Mesh-Tracker X1. These tests fail on that change.
//
// applyRegulator() in the same file must send SetRegMode from STBY_RC, the only mode the LR2021 takes it in, and read
// the verdict itself so a refusal cannot fail the next command: a Mesh-Tracker X1 failed init() that way and booted
// with no radio interface.
//
// Leaving RX with standby must empty the RX FIFO: it appends, so what a cut-off frame left there is read out
// as the start of the next frame, which then fails to decode.

#include "RecordingHal.h"
#include "TestUtil.h"
#include "lr2021_tests.h"
#include "mesh/Channels.h"
#include "mesh/LR2021Interface.h"
#include "mesh/MeshRadio.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioPathService.h"
#include <string>

// A LockingArduinoHal, as the interface requires, that forwards everything to the suite's RecordingHal.
// spiBeginTransaction() skips the base class, which takes spiLock: nothing here shares the bus.
class RecordingLockingHal : public LockingArduinoHal
{
  public:
    explicit RecordingLockingHal(RecordingHal &rec) : LockingArduinoHal(SPI, SPISettings()), rec(rec) {}

    void init() override {}
    void term() override {}
    void pinMode(uint32_t pin, uint32_t mode) override { rec.pinMode(pin, mode); }
    void digitalWrite(uint32_t pin, uint32_t value) override { rec.digitalWrite(pin, value); }
    uint32_t digitalRead(uint32_t pin) override { return rec.digitalRead(pin); }
    void attachInterrupt(uint32_t num, void (*cb)(void), uint32_t mode) override { rec.attachInterrupt(num, cb, mode); }
    void detachInterrupt(uint32_t num) override { rec.detachInterrupt(num); }
    void delay(RadioLibTime_t ms) override { rec.delay(ms); }
    void delayMicroseconds(RadioLibTime_t us) override { rec.delayMicroseconds(us); }
    RadioLibTime_t millis() override { return rec.millis(); }
    RadioLibTime_t micros() override { return rec.micros(); }
    long pulseIn(uint32_t pin, uint32_t state, RadioLibTime_t timeout) override { return rec.pulseIn(pin, state, timeout); }
    void spiBegin() override {}
    void spiBeginTransaction() override {}
    void spiTransfer(uint8_t *out, size_t len, uint8_t *in) override { rec.spiTransfer(out, len, in); }
    void spiEndTransaction() override {}
    void spiEnd() override {}
    void yield() override {}
    uint32_t pinToInterrupt(uint32_t pin) override { return pin; }

  private:
    RecordingHal &rec;
};

static constexpr uint32_t LR20X0_TEST_IRQ_PIN = 7;

class LogTextSink : public Print
{
  public:
    std::string text;

    size_t write(uint8_t c) override
    {
        text.push_back((char)c);
        return 1;
    }

    size_t write(const uint8_t *buf, size_t size) override
    {
        text.append((const char *)buf, size);
        return size;
    }
};

struct Lr2021Status : public LR2021Patched { // the parser is protected
    static int16_t parse(uint8_t in) { return SPIparseStatus(in); }
};

class TestLr2021Interface : public LR2021Interface
{
  public:
    explicit TestLr2021Interface(RecordingLockingHal *hal)
        : LR2021Interface(hal, 1, LR20X0_TEST_IRQ_PIN, RADIOLIB_NC, RADIOLIB_NC)
    {
    }

    using LR20x0Interface<LR2021Patched>::applyRegulator;
    using LR20x0Interface<LR2021Patched>::isChannelActive;
    using LR20x0Interface<LR2021Patched>::launchTransmit;
    using LR20x0Interface<LR2021Patched>::startReceive;

    const RadioPath &currentPath() const { return getResolvedPath(); }
    uint32_t packetTime(uint32_t pl) { return getPacketTime(pl, false); }
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    uint8_t armedPaths(RadioPath *out, uint8_t maxCount) const { return armedReceivePaths(out, maxCount); }
#endif

    // The plain chip command: setStandbyXOSC() would also latch XOSC standby into the suite's shared driver.
    int16_t chipStandby(uint8_t mode) { return lora.standby(mode); }
    int16_t setCrc() { return lora.setCRC(2); }

    // init() would set the SF via begin(); RadioLib's default det_peak lookup needs one (see lr2021SetSf).
    void setSpreadingFactor(uint8_t sf) { TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, lora.setSpreadingFactor(sf)); }

    // begin() also tunes before it writes the SF, and that ordering is load-bearing: the SF write ends
    // in the DC-DC workaround's closing setFrequency(freqMHz), so without a frequency it fails with
    // INVALID_FREQUENCY (see lr2021Tune).
    void tune(RecordingHal &hal) { lr2021Tune(hal, lora); }
    // begin()/modSetup() leaves the shared Module at 24-bit address, 16-bit status and the
    // firmware's busy timeout; restore the constructor defaults for the suite's 8-bit status replies.
    void resetModuleSpiDefaults()
    {
        module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_ADDR] = Module::BITS_8;
        module.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_STATUS] = Module::BITS_8;
        module.spiConfig.timeout = 1000;
    }
    void decodeStatus() { module.spiConfig.parseStatusCb = Lr2021Status::parse; } // as begin() would
    bool receiving() const { return isReceiving; }
    bool rxOfflineNow() const { return rxOffline; }
    bool disabledNow() const { return disabled; }
    void standbyForTest() { setStandby(); }
    void setDisabledForTest(bool d) { disabled = d; }
    using RadioLibInterface::rearmReceive;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    // What the radio thread does when a scan on a packet's own path hands off to RX, and when that RX is over.
    void handOffOnTxPath()
    {
        noteCadHandoffToRx();
        pathRestorePending = radioPathService.txAttemptSwitched(*this);
        rearmReceive();
    }
    void endHandoff()
    {
        cadHandoffRxStart = 0;
        rearmReceive();
    }
#endif
    bool maybeRecoverChipStateLossForTest() { return maybeRecoverChipStateLoss(); }
    void resetChipRecoveryForTest()
    {
        lastChipRecoveryMs = 0;
        chipRecoveryFailures = 0;
        rxOffline = false;
    }
};

// One interface for the whole suite, never destroyed: the constructor registers a worker thread and
// sets RadioLibInterface::instance, and a failed assertion would skip a test-local destructor anyway.
// Each test gets the shared HAL reset, the chip modelled, and its IRQ line high so scanChannel()
// returns.
static TestLr2021Interface &lr20x0Interface(RecordingHal &hal)
{
    static RecordingLockingHal lockingHal(hal);
    // RadioInterface's constructor computes the slot time from myRegion, which nothing else here sets.
    static TestLr2021Interface *iface = [] {
        config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
        initRegion();
        return new TestLr2021Interface(&lockingHal);
    }();
    iface->resetModuleSpiDefaults();
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ModelCadExitCheck(hal);
    hal.irqPin = LR20X0_TEST_IRQ_PIN;
    iface->tune(hal);
    iface->setSpreadingFactor(9);
    hal.transactions.clear();
    return *iface;
}

// The default fill reads as RX_DONE on a 1028-byte frame, so each re-arm would handle a frame nobody sent.
// The IRQ read is six NOPs, answered status(2) then irq(4); a deferred reply still wins over this one.
static void lr2021ScriptNoPendingIrq(RecordingHal &hal)
{
    hal.reply({0, 0, 0, 0, 0, 0}, 0x00, {0x04, 0x04});
}

// The exit byte the interface sends is one the chip takes, and the CAD it asks for actually starts.
static void test_lr20x0_isChannelActive_starts_a_cad_the_chip_accepts()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DONE);
    (void)iface.isChannelActive();
    const auto &t = lr2021CadParams(hal);
    TEST_ASSERT_TRUE_MESSAGE(lr2021AcceptsLoraCadExit(t[4]), "SetLoraCadParams exit byte the LR2021 refuses (0x02 -> -706)");
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_CAD)));
    TEST_ASSERT_EQUAL_UINT32(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_CAD)));
}

// The bench failure as a test: a preamble on the air must read as busy, so the caller defers.
static void test_lr20x0_isChannelActive_reports_a_detected_preamble_busy()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DETECTED | RADIOLIB_LR2021_IRQ_CAD_DONE);
    TEST_ASSERT_TRUE_MESSAGE(iface.isChannelActive(), "CAD detected a preamble, interface reported the channel free");
}

// The chip answers over SPI, but its IRQ pin is not connected. The scan must end, and its verdict still counts.
static void test_lr20x0_scanEndsWithoutAnInterrupt()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    hal.irqPin = RADIOLIB_NC;
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DETECTED | RADIOLIB_LR2021_IRQ_CAD_DONE);
    TEST_ASSERT_TRUE(iface.isChannelActive());
}

#if MESHTASTIC_MAX_RADIOS > 1
// A chip that no longer answers standby asserts on radio 0. Radio 1 is only given up, as the node can go on without it.
static void test_lr20x0_radio1WithoutStandbyIsOffline()
{
    RecordingHal &hal = freshHal();
    (void)lr20x0Interface(hal); // sets myRegion
    RadioLibInterface *const savedInstance = RadioLibInterface::instance;
    bool offline;
    {
        RecordingLockingHal lockingHal(hal);
        TestLr2021Interface radio(&lockingHal);
        radio.setRadioIndex(1);
        RadioLibInterface::instance = savedInstance;
        radio.decodeStatus();
        hal.reply(op16(RADIOLIB_LR2021_CMD_SET_STANDBY), 0xFF);
        radio.standbyForTest();
        offline = radio.rxOfflineNow() && !radio.receiving();
    }
    TEST_ASSERT_TRUE_MESSAGE(offline, "periodicRadioMaintenance() must find it to recover, or to give up");
}
#endif

static void test_lr20x0_isChannelActive_reports_cad_done_free()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DONE);
    TEST_ASSERT_FALSE(iface.isChannelActive());
}

// A SetTx the chip refuses must fail the launch, so startSend() takes its error path at once instead of
// waiting for a TX_DONE that never comes. Without paranoid SPI, only launchTransmit()'s status read finds it.
static void test_lr20x0_launchTransmit_reports_a_refused_settx()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    hal.rejectUnless(op16(RADIOLIB_LR2021_CMD_SET_TX), [](const std::vector<uint8_t> &) { return false; }, 0x02);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_SPI_CMD_INVALID, iface.launchTransmit(8));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_TX)));
}

// develop's verdict on a failed scan: a CAD the chip refuses (-706) reads as a free channel, after one
// attempt. #12038 replaces this with ChannelScan::Failed; update this test there.
static void test_lr20x0_isChannelActive_reports_a_refused_cad_free()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_CAD), [](const std::vector<uint8_t> &) { return false; },
        RADIOLIB_LRXXXX_STAT_1_CMD_PERR);
    // A preamble on the air: if the refusal were ignored, the scan would report busy and fail this.
    lr2021AnswerIrq(hal, RADIOLIB_LR2021_IRQ_CAD_DETECTED | RADIOLIB_LR2021_IRQ_CAD_DONE);
    TEST_ASSERT_FALSE(iface.isChannelActive());
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_CAD)));
}

// The standby mode of the last SetStandby before the transaction being checked, which is transactions.back().
static uint8_t lr2021StandbyModeBeforeLast(const RecordingHal &hal)
{
    const auto &t = hal.transactions;
    const auto op = op16(RADIOLIB_LR2021_CMD_SET_STANDBY);
    for (size_t i = t.size() - 1; i-- > 0;)
        if (t[i].size() > 2 && std::equal(op.begin(), op.end(), t[i].begin()))
            return t[i][2];
    return 0xFF;
}

// The LR2021 takes SetRegMode only in STBY_RC (DS 6.3.18) and reports a refusal in the next command's status. init()
// moves a TCXO board to STBY_XOSC before it sets the regulator, so on a Mesh-Tracker X1 the refusal failed setCRC(2),
// init() returned false, and the node booted with no radio interface. applyRegulator() must leave STBY_XOSC first.
static void test_lr20x0_applyRegulator_sends_SetRegMode_from_standby_rc()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.chipStandby(RADIOLIB_LR2021_STANDBY_XOSC)); // where init() leaves it
    static bool fromRc;
    fromRc = false;
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_REG_MODE),
        [&hal](const std::vector<uint8_t> &) { return fromRc = lr2021StandbyModeBeforeLast(hal) == RADIOLIB_LR2021_STANDBY_RC; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    iface.applyRegulator();
    TEST_ASSERT_TRUE_MESSAGE(fromRc, "SetRegMode sent outside STBY_RC, which the LR2021 refuses");
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.setCrc());
}

// applyRegulator() is warn-only, but a refusal lands on whatever command comes next. It must read the verdict itself,
// or a regulator the chip will not take fails the next step of init() instead.
static void test_lr20x0_applyRegulator_keeps_a_refused_SetRegMode_to_itself()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_REG_MODE), [](const std::vector<uint8_t> &) { return false; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    iface.applyRegulator();
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_REG_MODE)));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.setCrc());
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
static void configureEu868WithBeaconTarget()
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.channel_num = 1;
    config.lora.tx_power = 10;
    config.lora.tx_enabled = true;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(ch.settings.name, "testchan", sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    bt.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    bt.has_frequency_slot = true;
    bt.frequency_slot = 1;
    channels.onConfigChanged();
    initRegion();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, radioPathService.publishedPathCount(), "home plus saved beacon target");
}
#endif

// Boot with a saved mesh_beacon target (MEDIUM_FAST, slot 1). Pin the whole boot-time call chain: NodeDB settings ->
// RadioPathService rebuild -> LR2021Interface::init -> LR20x0Interface::init -> LR2021Interface::reconfigure -> buildListenSet
// -> applySideDetectors. A saved target that shares the home RF with a faster SF makes the target
// the main detector and the lead path a side detector. RecordingHal advances millis, so a
// wait loop here cannot spin forever; an init that refuses or misses the side detector fails below.
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
static void test_lr20x0_interface_boots_with_saved_beacon_target()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal); // constructs the shared interface once

    configureEu868WithBeaconTarget();
    RadioPath lead;
    TEST_ASSERT_TRUE(radioPathService.resolve(radioPathService.refFor(0), lead));

    RecordingHal &bootHal = freshHal();
    // begin() -> modSetup() sets the LR2021 status width to 16 bits before these reads, so each
    // reply starts with two status bytes and then the data bytes.
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ScriptNoPendingIrq(bootHal);

    TEST_ASSERT_TRUE_MESSAGE(iface.init(), "LR2021 init must return with a saved MEDIUM_FAST beacon target");
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.singlePath(), "the saved target was placed as an RX detector");
    const auto *side = bootHal.last(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG));
    TEST_ASSERT_NOT_NULL_MESSAGE(side, "boot must program the saved target's listen set");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(3, side->size(), "opcode plus one side detector config byte");
    const uint8_t sideByte = (uint8_t)((lead.spreadFactor << 4) | ((lead.flags & RADIO_PATH_FLAG_LDRO) ? (1u << 2) : 0));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(sideByte, (*side)[2], "home SF11 is the side detector beside target SF9 main");
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, iface.armedPaths(armed, LR2021_MAX_DETECTORS),
                                    "armed receive paths follow the programmed detectors");
    TEST_ASSERT_EQUAL_UINT8(9, armed[0].spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(11, armed[1].spreadFactor);
}
#endif

static void configureSinglePathEu868()
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.channel_num = 1;
    config.lora.tx_power = 10;
    config.lora.tx_enabled = true;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(ch.settings.name, "testchan", sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
    initRegion();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8(1, radioPathService.publishedPathCount());
    TEST_ASSERT_TRUE(radioPathService.singlePath());
}

// Single-path regression: a one-detector LR2021 boot and ordinary config commit should not
// issue RC standby or zero-length side-detector clear commands. Model XTAL fallback (the TCXO
// attempt is refused) and a chip that rejects zero-length side-detector commands; if those commands
// are sent at all the rejection lands on the next command and the commit fails.
static void test_lr20x0_interface_single_path_boot_and_commit_skip_side_detector_commands()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    configureSinglePathEu868();

    const bool savedTcxoOptional = portduino_config.tcxo_optional;
    const int savedDio3Voltage = portduino_config.dio3_tcxo_voltage;
    portduino_config.tcxo_optional = true;
    portduino_config.dio3_tcxo_voltage = 0;

    RecordingHal &bootHal = freshHal();
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ScriptNoPendingIrq(bootHal);
    bootHal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_TCXO_MODE), [](const std::vector<uint8_t> &) { return false; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    auto rejectZeroLength = [](const std::vector<uint8_t> &t) { return t.size() > 2; };
    bootHal.rejectUnless(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG), rejectZeroLength, RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    bootHal.rejectUnless(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_SYNCWORD), rejectZeroLength, RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);

    TEST_ASSERT_TRUE_MESSAGE(iface.init(), "single-path LR2021 init must succeed after XTAL fallback");
    TEST_ASSERT_GREATER_THAN_UINT32(0, bootHal.count(op16(RADIOLIB_LR2021_CMD_SET_TCXO_MODE)));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, bootHal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG)),
                                     "single-path boot must not send side-detector clears");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, bootHal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_SYNCWORD)),
                                     "single-path boot must not send side-detector syncword clears");
    TEST_ASSERT_TRUE_MESSAGE(iface.receiving(), "single-path init must arm RX");
    TEST_ASSERT_FALSE(iface.rxOfflineNow());
    TEST_ASSERT_FALSE(iface.disabledNow());
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    TEST_ASSERT_TRUE(iface.appliedPathForDetector(0).valid());
#endif

    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = 0xAAAA0001;
    p->to = NODENUM_BROADCAST;
    p->id = 0x7A000001;
    p->rx_snr = 1.0f; // non-zero SNR keeps setTransmitDelay() off getTxDelayMsec()'s airTime fixture
    p->rx_rssi = -50;
    p->has_rx_rssi = true;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    const ErrorCode sent = iface.send(p);
    TEST_ASSERT_EQUAL_INT_MESSAGE(ERRNO_OK, sent, "TX must be admitted on the single-path radio");
    (void)iface.cancelSending(p->from, p->id);

    // A later ordinary single-path settings commit must also skip side-detector clears and arm RX.
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_TRUE_MESSAGE(iface.reconfigure(), "single-path config commit must succeed");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, bootHal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG)),
                                     "single-path commit must not send side-detector clears");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, bootHal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_SYNCWORD)),
                                     "single-path commit must not send side-detector syncword clears");
    TEST_ASSERT_TRUE(iface.receiving());
    TEST_ASSERT_FALSE(iface.rxOfflineNow());
    TEST_ASSERT_FALSE(iface.disabledNow());

    portduino_config.tcxo_optional = savedTcxoOptional;
    portduino_config.dio3_tcxo_voltage = savedDio3Voltage;
}

// A chip that is there but refuses RX at boot is still our radio: maintenance arms it later. Failing init() would leave
// the node without a radio until the next reboot.
static void test_lr20x0_interface_keeps_the_radio_when_rx_cannot_be_armed_at_boot()
{
    auto &iface = lr20x0Interface(freshHal());
    configureSinglePathEu868();
    const bool savedTcxoOptional = portduino_config.tcxo_optional;
    const int savedDio3Voltage = portduino_config.dio3_tcxo_voltage;
    portduino_config.tcxo_optional = false;
    portduino_config.dio3_tcxo_voltage = 0;
    const auto scriptBoot = [](RecordingHal &hal) {
        hal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
        hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
        lr2021ScriptNoPendingIrq(hal);
    };

    // A good boot, then one more RX arm, tells how many of the boot's packet parameter writes come before its RX arm
    RecordingHal &goodHal = freshHal();
    scriptBoot(goodHal);
    TEST_ASSERT_TRUE(iface.init());
    const size_t bootWrites = goodHal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_PACKET_PARAMS));
    iface.startReceive();
    const size_t armWrites = goodHal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_PACKET_PARAMS)) - bootWrites;
    TEST_ASSERT_GREATER_THAN_size_t(0, armWrites);
    TEST_ASSERT_GREATER_THAN_size_t(armWrites, bootWrites);

    static size_t writesLeft;
    writesLeft = bootWrites - armWrites;
    RecordingHal &badHal = freshHal();
    scriptBoot(badHal);
    badHal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_PACKET_PARAMS),
        [](const std::vector<uint8_t> &) { return writesLeft > 0 && writesLeft--; }, RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    const bool kept = iface.init();
    const bool offline = iface.rxOfflineNow();

    RecordingHal &laterHal = freshHal(); // the chip accepts commands again
    scriptBoot(laterHal);
    iface.startReceive();
    const bool receivingLater = iface.receiving() && !iface.rxOfflineNow();
    portduino_config.tcxo_optional = savedTcxoOptional;
    portduino_config.dio3_tcxo_voltage = savedDio3Voltage;

    TEST_ASSERT_TRUE_MESSAGE(offline, "RX was refused");
    TEST_ASSERT_TRUE_MESSAGE(kept, "the radio must still be used");
    TEST_ASSERT_TRUE_MESSAGE(receivingLater, "RX must come back when the chip accepts it");
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
// A rejected RX-arm command must not be reported as a successful listen-set reconfigure.
static void test_lr20x0_interface_reports_rejected_rx_arm()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    configureSinglePathEu868();

    const bool savedTcxoOptional = portduino_config.tcxo_optional;
    const int savedDio3Voltage = portduino_config.dio3_tcxo_voltage;
    portduino_config.tcxo_optional = false;
    portduino_config.dio3_tcxo_voltage = 0;

    RecordingHal &bootHal = freshHal();
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ScriptNoPendingIrq(bootHal);
    TEST_ASSERT_TRUE(iface.init());
    TEST_ASSERT_TRUE(iface.receiving());

    static int packetParamCalls;
    packetParamCalls = 0;
    // Accept the base reconfigure's preamble write; reject the RX arm's preamble write, whose
    // rejection lands on the following command inside startReceive().
    bootHal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_PACKET_PARAMS), [](const std::vector<uint8_t> &) { return ++packetParamCalls == 1; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    TEST_ASSERT_FALSE_MESSAGE(iface.reconfigure(), "failed RX arm must fail the reconfigure");
    TEST_ASSERT_TRUE_MESSAGE(iface.rxOfflineNow(), "failed RX arm must leave rxOffline set");
    TEST_ASSERT_FALSE(iface.receiving());
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    TEST_ASSERT_FALSE(iface.appliedPathForDetector(0).valid());
#endif

    portduino_config.tcxo_optional = savedTcxoOptional;
    portduino_config.dio3_tcxo_voltage = savedDio3Voltage;
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
// A chip that already runs the wanted PRAM patch must not be written over again: repeated
// begin/reconfigure must skip the load (writes/activate) instead of stalling PRAM with -705.
static void test_lr20x0_interface_skips_reload_of_running_pram_patch()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    configureSinglePathEu868();

    const bool savedTcxoOptional = portduino_config.tcxo_optional;
    const int savedDio3Voltage = portduino_config.dio3_tcxo_voltage;
    portduino_config.tcxo_optional = false;
    portduino_config.dio3_tcxo_voltage = 0;

    RecordingHal &bootHal = freshHal();
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ScriptNoPendingIrq(bootHal);
    const std::vector<uint8_t> pramStateRead = {static_cast<uint8_t>(RADIOLIB_LR2021_CMD_READ_REG_MEM_32 >> 8),
                                                static_cast<uint8_t>(RADIOLIB_LR2021_CMD_READ_REG_MEM_32 & 0xFF),
                                                0x80,
                                                0x0F,
                                                0xF8,
                                                0x02};
    bootHal.reply(pramStateRead, 0x04, {0x04, 0x00, 0x60, 0x0D, 0xB0, 0x02, 0x00, 0x03, 0x13, 0x04}, 1);

    TEST_ASSERT_TRUE_MESSAGE(iface.init(), "init with the wanted PRAM patch already running must succeed");
    TEST_ASSERT_GREATER_THAN_UINT32(0, bootHal.count(pramStateRead));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, bootHal.count(op16(RADIOLIB_LR2021_CMD_ACTIVATE_PRAM)),
                                     "a running wanted PRAM patch must not be reloaded or activated again");
    TEST_ASSERT_TRUE(iface.reconfigure());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, bootHal.count(op16(RADIOLIB_LR2021_CMD_ACTIVATE_PRAM)),
                                     "a later single-path commit must not reload PRAM");

    portduino_config.tcxo_optional = savedTcxoOptional;
    portduino_config.dio3_tcxo_voltage = savedDio3Voltage;
}
#endif

static void bootSinglePathLr2021(TestLr2021Interface &iface)
{
    const bool savedTcxoOptional = portduino_config.tcxo_optional;
    const int savedDio3Voltage = portduino_config.dio3_tcxo_voltage;
    portduino_config.tcxo_optional = false;
    portduino_config.dio3_tcxo_voltage = 0;
    RecordingHal &bootHal = freshHal();
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    bootHal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ScriptNoPendingIrq(bootHal);
    TEST_ASSERT_TRUE_MESSAGE(iface.init(), "single-path LR2021 boot");
    portduino_config.tcxo_optional = savedTcxoOptional;
    portduino_config.dio3_tcxo_voltage = savedDio3Voltage;
}

static void test_lr20x0_interface_reconfigure_ldroCommandCount()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    configureSinglePathEu868();
    bootSinglePathLr2021(iface);
    hal.transactions.clear();
    TEST_ASSERT_TRUE(iface.reconfigure());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(3, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_MODULATION_PARAMS)),
                                     "SF, BW and CR only; no forceLDRO write");
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
// With more than one path, init() programs the detectors after the base init() is already receiving. A radio whose init()
// fails is destroyed, so an interrupt left attached would call into freed memory.
static void test_lr20x0_failedStartLeavesNoInterrupt()
{
    class CannotListen : public LR2021Interface
    {
      public:
        bool *attachedBefore;
        size_t *standbysBefore;
        const RecordingHal &rec;
        CannotListen(LockingArduinoHal *hal, const RecordingHal &rec, bool *attachedBefore, size_t *standbysBefore)
            : LR2021Interface(hal, 1, LR20X0_TEST_IRQ_PIN, RADIOLIB_NC, RADIOLIB_NC), attachedBefore(attachedBefore),
              standbysBefore(standbysBefore), rec(rec)
        {
        }
        bool reconfigure() override
        {
            *attachedBefore = rec.interruptAttached;
            *standbysBefore = rec.count(op16(RADIOLIB_LR2021_CMD_SET_STANDBY));
            return false;
        }
    };
    RadioLibInterface *const savedInstance = RadioLibInterface::instance;
    lr20x0Interface(freshHal());
    configureEu868WithBeaconTarget();
    RecordingHal &hal = freshHal();
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ScriptNoPendingIrq(hal);
    RecordingLockingHal lockingHal(hal);
    bool attachedBefore = false;
    size_t standbysBefore = 0;
    bool ok;
    {
        CannotListen radio(&lockingHal, hal, &attachedBefore, &standbysBefore);
        ok = radio.init();
    }
    RadioLibInterface::instance = savedInstance;
    TEST_ASSERT_FALSE(ok);
    TEST_ASSERT_TRUE_MESSAGE(attachedBefore, "the base init() must have started receiving");
    TEST_ASSERT_FALSE(hal.interruptAttached);
    TEST_ASSERT_GREATER_THAN_UINT32_MESSAGE(standbysBefore, hal.count(op16(RADIOLIB_LR2021_CMD_SET_STANDBY)),
                                            "the chip must stop receiving");
}
#endif

// Only a hop between sub-GHz and 2.4 GHz needs a full begin(), which resets the chip. Each radio must judge that by its own
// last frequency: with one on each band and a shared value, every retune looks like a hop, or a real one doesn't.
static void test_lr20x0_bandHopIsJudgedPerRadio()
{
    RecordingHal &hal = freshHal();
    auto &subGhz = lr20x0Interface(hal);
    RadioLibInterface *const savedInstance = RadioLibInterface::instance;
    configureSinglePathEu868();
    bootSinglePathLr2021(subGhz);

    static RecordingLockingHal wideHal(hal);
    static TestLr2021Interface *const wide = new TestLr2021Interface(&wideHal); // never destroyed, as the shared one
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
    initRegion();
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
#endif
    bootSinglePathLr2021(*wide);
    const float wideFreq = wide->getFreq();
    RadioLibInterface::instance = savedInstance;

    configureSinglePathEu868();
    hal.transactions.clear();
    const bool ok = subGhz.reconfigure();
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_TRUE_MESSAGE(wideFreq > 2000.0f, "the other radio must be on 2.4 GHz");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_GET_VERSION)), "this radio never left its band");
}

// Re-arming a running RX clears the FIFO between the standby that stops it and the SetRx that restarts it.
static void test_lr20x0_startReceive_clears_a_cut_off_frame_from_the_rx_fifo()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    lr2021ScriptNoPendingIrq(hal);
    iface.startReceive();
    hal.transactions.clear();
    iface.startReceive();

    const auto lastIndexOf = [&hal](uint16_t opcode) {
        const std::vector<uint8_t> op = op16(opcode);
        int last = -1;
        for (size_t i = 0; i < hal.transactions.size(); i++) {
            const auto &t = hal.transactions[i];
            if (t.size() >= 2 && t[0] == op[0] && t[1] == op[1])
                last = (int)i;
        }
        return last;
    };
    const int standby = lastIndexOf(RADIOLIB_LR2021_CMD_SET_STANDBY);
    const int clear = lastIndexOf(RADIOLIB_LR2021_CMD_CLEAR_RX_FIFO);
    const int setRx = lastIndexOf(RADIOLIB_LR2021_CMD_SET_RX);
    TEST_ASSERT_GREATER_OR_EQUAL_INT_MESSAGE(0, standby, "no standby before the re-arm");
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(standby, clear, "RX FIFO not cleared after the standby");
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(clear, setRx, "RX FIFO cleared after RX was re-armed");
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static void test_lr2021_preparationConditionRejectsFailedCorrectionAndReboot()
{
    TEST_ASSERT_TRUE(shouldPrepareRadioPathsAfterDetection(true, false, false));
    TEST_ASSERT_FALSE_MESSAGE(shouldPrepareRadioPathsAfterDetection(false, false, false),
                              "a failed region correction must not arm paths");
    TEST_ASSERT_FALSE_MESSAGE(shouldPrepareRadioPathsAfterDetection(true, true, false),
                              "paths already rebuilt by correction must not be rebuilt again");
    TEST_ASSERT_FALSE_MESSAGE(shouldPrepareRadioPathsAfterDetection(true, false, true), "a pending reboot must not arm paths");
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static void bootSinglePathLr2021WithHal(RecordingHal &hal, TestLr2021Interface &iface)
{
    const bool savedTcxoOptional = portduino_config.tcxo_optional;
    const int savedDio3Voltage = portduino_config.dio3_tcxo_voltage;
    portduino_config.tcxo_optional = false;
    portduino_config.dio3_tcxo_voltage = 0;
    freshHal();
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ScriptNoPendingIrq(hal);
    TEST_ASSERT_TRUE_MESSAGE(iface.init(), "single-path LR2021 boot");
    TEST_ASSERT_TRUE(iface.receiving());
    portduino_config.tcxo_optional = savedTcxoOptional;
    portduino_config.dio3_tcxo_voltage = savedDio3Voltage;
}
#endif

#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static uint32_t countOccurrences(const std::string &text, const char *needle)
{
    uint32_t count = 0;
    const std::string pattern(needle);
    for (size_t pos = text.find(pattern); pos != std::string::npos; pos = text.find(pattern, pos + pattern.size()))
        count++;
    return count;
}

static void test_lr2021_coldBootAutoSidebandsAfterDetection()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    radioType = NO_RADIO;

    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.tx_power = 10;
    config.lora.tx_enabled = true;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
    initRegion();
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.rebuildFromSettings(), "boot path table builds before detection");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.publishedPathCount(), "boot table has only the lead path");

    bootSinglePathLr2021WithHal(hal, iface);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG)),
                                     "cold boot before detection programs no side detectors");

    radioType = LR2021_RADIO;
    hal.transactions.clear();
    const auto savedLogLevel = portduino_config.logoutputlevel;
    portduino_config.logoutputlevel = level_info;
    LogTextSink sink;
    console->setDestination(&sink);
    const bool prepared = prepareRadioPathsAfterDetection(&iface, false);
    console->setDestination(&Serial);
    portduino_config.logoutputlevel = savedLogLevel;

    TEST_ASSERT_TRUE_MESSAGE(prepared, "post-detection setup succeeds");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(4, radioPathService.publishedPathCount(), "LongFast EU868 adds three sidebands");
    const auto *side = hal.last(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG));
    TEST_ASSERT_NOT_NULL_MESSAGE(side, "post-detection setup programs the side detectors");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(5, side->size(), "opcode plus three side detector config bytes");
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(4, iface.armedPaths(armed, LR2021_MAX_DETECTORS), "four detectors are armed");
    const uint8_t expectedSf[] = {8, 9, 10, 11};
    for (uint8_t i = 0; i < 4; i++)
        TEST_ASSERT_EQUAL_UINT8(expectedSf[i], armed[i].spreadFactor);
    const char *line = "LR2021 listen set: lead SF11, main detector SF8, side detectors SF9 SF10 SF11";
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, countOccurrences(sink.text, line), "multi-detector listen set is logged at INFO once");
    radioType = savedType;
}

static void test_lr2021_coldBootAutoSidebandFailureFallsBackToLeadPath()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    radioType = NO_RADIO;

    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.tx_power = 10;
    config.lora.tx_enabled = true;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
    initRegion();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    bootSinglePathLr2021WithHal(hal, iface);

    radioType = LR2021_RADIO;
    hal.transactions.clear();
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG), [](const std::vector<uint8_t> &t) { return t.size() <= 2; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    const auto savedLogLevel = portduino_config.logoutputlevel;
    portduino_config.logoutputlevel = level_info;
    LogTextSink sink;
    console->setDestination(&sink);
    const bool prepared = prepareRadioPathsAfterDetection(&iface, false);
    console->setDestination(&Serial);
    portduino_config.logoutputlevel = savedLogLevel;

    TEST_ASSERT_TRUE_MESSAGE(prepared, "fallback leaves the radio usable on the lead path");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.publishedPathCount(), "fallback keeps only the lead path");
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.singlePath(), "fallback goes back to single-path mode");
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, iface.armedPaths(armed, LR2021_MAX_DETECTORS), "one detector is armed, for the lead path");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(11, armed[0].spreadFactor, "lead LongFast SF is restored");
    TEST_ASSERT_TRUE_MESSAGE(iface.receiving(), "fallback arms receive");
    TEST_ASSERT_FALSE_MESSAGE(iface.rxOfflineNow(), "fallback leaves RX online");
    TEST_ASSERT_FALSE_MESSAGE(iface.disabledNow(), "fallback does not disable the radio");
    TEST_ASSERT_TRUE_MESSAGE(sink.text.find("LR2021 automatic sideband setup failed") != std::string::npos, "failure is logged");
    TEST_ASSERT_TRUE_MESSAGE(sink.text.find("LR2021 listen set:") == std::string::npos, "single detector stays silent");
    radioType = savedType;
}

static void test_lr2021_regionCorrectionRebuildSkipsSecondSetup()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    radioType = NO_RADIO;
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.tx_power = 10;
    config.lora.tx_enabled = true;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
    initRegion();
    radioType = LR2021_RADIO;
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8(4, radioPathService.publishedPathCount());

    const bool savedTcxoOptional = portduino_config.tcxo_optional;
    const int savedDio3Voltage = portduino_config.dio3_tcxo_voltage;
    portduino_config.tcxo_optional = false;
    portduino_config.dio3_tcxo_voltage = 0;
    freshHal();
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ScriptNoPendingIrq(hal);
    TEST_ASSERT_TRUE(iface.init());
    portduino_config.tcxo_optional = savedTcxoOptional;
    portduino_config.dio3_tcxo_voltage = savedDio3Voltage;

    hal.transactions.clear();
    const uint32_t generation = radioPathService.generation();
    TEST_ASSERT_TRUE(prepareRadioPathsAfterDetection(&iface, true));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(generation, radioPathService.generation(), "already rebuilt paths are not rebuilt again");
    TEST_ASSERT_TRUE_MESSAGE(hal.transactions.empty(), "already programmed listen set is not reconfigured again");
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8(4, iface.armedPaths(armed, LR2021_MAX_DETECTORS));
    radioType = savedType;
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static void test_lr2021_singlePathRecoverySendsNoExtraCommands()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    radioType = NO_RADIO;
    configureSinglePathEu868();
    bootSinglePathLr2021WithHal(hal, iface);
    TEST_ASSERT_TRUE(iface.receiving());

    hal.transactions.clear();
    iface.resetChipRecoveryForTest();
    TEST_ASSERT_TRUE(iface.maybeRecoverChipStateLossForTest());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG)),
                                     "single-path recovery sends no side-detector config");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_SYNCWORD)),
                                     "single-path recovery sends no side-detector syncword");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_RX)),
                                     "single-path recovery leaves the caller to arm receive");
    TEST_ASSERT_EQUAL_UINT8(1, iface.appliedDetectorCountForTest());
    TEST_ASSERT_TRUE(iface.appliedValidForTest());
    TEST_ASSERT_TRUE(iface.appliedPathForDetector(0) == radioPathService.refFor(0));
    radioType = savedType;
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS) &&                                        \
    !(MESHTASTIC_EXCLUDE_RADIO_PATHS_BEACON_RX)
static void configureTwoDetectorBeaconFixture(RecordingHal &hal, TestLr2021Interface &iface)
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.channel_num = 1;
    config.lora.tx_power = 10;
    config.lora.tx_enabled = true;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    bt.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    bt.has_frequency_slot = true;
    bt.frequency_slot = 1;
    channels.onConfigChanged();
    initRegion();
    radioType = NO_RADIO;
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, radioPathService.publishedPathCount(), "home plus beacon target");
    bootSinglePathLr2021WithHal(hal, iface);
    TEST_ASSERT_TRUE(iface.receiving());
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8(2, iface.armedPaths(armed, LR2021_MAX_DETECTORS));
    TEST_ASSERT_EQUAL_UINT8(9, armed[0].spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(11, armed[1].spreadFactor);
}

static void test_lr2021_recoveryRestoresFullListenSet()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureTwoDetectorBeaconFixture(hal, iface);

    hal.transactions.clear();
    iface.resetChipRecoveryForTest();
    TEST_ASSERT_TRUE(iface.maybeRecoverChipStateLossForTest());
    TEST_ASSERT_TRUE_MESSAGE(iface.receiving(), "recovery arms receive");
    TEST_ASSERT_FALSE(iface.rxOfflineNow());
    TEST_ASSERT_EQUAL_UINT8(2, iface.appliedDetectorCountForTest());
    TEST_ASSERT_TRUE(iface.appliedValidForTest());
    TEST_ASSERT_TRUE(iface.appliedPathForDetector(0) == radioPathService.refFor(1));
    TEST_ASSERT_TRUE(iface.appliedPathForDetector(1) == radioPathService.refFor(0));
    TEST_ASSERT_TRUE(radioPathService.pathReceives(radioPathService.refFor(1)));
    const auto *side = hal.last(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG));
    TEST_ASSERT_NOT_NULL_MESSAGE(side, "recovery reprograms the side detector");
    TEST_ASSERT_EQUAL_UINT32(3, side->size());
    TEST_ASSERT_EQUAL_UINT8((uint8_t)((11u << 4) | 0u), (*side)[2]);
    radioType = savedType;
}

static void test_lr2021_recoveryProgramFailureUpdatesMap()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureTwoDetectorBeaconFixture(hal, iface);

    hal.transactions.clear();
    iface.resetChipRecoveryForTest();
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG), [](const std::vector<uint8_t> &t) { return t.size() <= 2; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    TEST_ASSERT_FALSE_MESSAGE(iface.maybeRecoverChipStateLossForTest(), "side-detector failure fails recovery");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, iface.appliedDetectorCountForTest(), "map describes the one programmed detector");
    TEST_ASSERT_FALSE_MESSAGE(iface.appliedValidForTest(), "unarmed recovery map is invalid");
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.pathReceives(radioPathService.refFor(1)),
                              "receive-placed mask does not claim the lost side detector");
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8(1, iface.armedPaths(armed, LR2021_MAX_DETECTORS));
    TEST_ASSERT_EQUAL_UINT8(9, armed[0].spreadFactor);
    const auto *side = hal.last(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG));
    TEST_ASSERT_NOT_NULL(side);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, side->size(), "failed program clears the side detectors");

    // The next recovery starts from here, on the beacon's SF9 alone. It must not take that for the node's own SF11 path.
    hal.acceptAll();
    iface.resetChipRecoveryForTest();
    TEST_ASSERT_TRUE(iface.maybeRecoverChipStateLossForTest());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, iface.armedPaths(armed, LR2021_MAX_DETECTORS), "both paths must be heard again");
    TEST_ASSERT_EQUAL_UINT8(9, armed[0].spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(11, armed[1].spreadFactor);
    TEST_ASSERT_TRUE(iface.appliedPathForDetector(1) == radioPathService.refFor(0));
    radioType = savedType;
}

static void test_lr2021_sideProgramFailureInReconfigureUpdatesMap()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureTwoDetectorBeaconFixture(hal, iface);

    hal.transactions.clear();
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG), [](const std::vector<uint8_t> &t) { return t.size() <= 2; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    TEST_ASSERT_FALSE_MESSAGE(iface.reconfigure(), "side-detector failure fails reconfigure");
    TEST_ASSERT_TRUE_MESSAGE(iface.receiving(), "main detector remains armed");
    TEST_ASSERT_FALSE(iface.rxOfflineNow());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, iface.appliedDetectorCountForTest(), "map describes the one armed detector");
    TEST_ASSERT_TRUE_MESSAGE(iface.appliedValidForTest(), "armed main detector map is valid");
    TEST_ASSERT_TRUE(iface.appliedPathForDetector(0) == radioPathService.refFor(1));
    TEST_ASSERT_FALSE(iface.appliedPathForDetector(1).valid());
    TEST_ASSERT_TRUE(radioPathService.pathReceives(radioPathService.refFor(1)));
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8(1, iface.armedPaths(armed, LR2021_MAX_DETECTORS));
    TEST_ASSERT_EQUAL_UINT8(9, armed[0].spreadFactor);
    radioType = savedType;
}

static void test_lr2021_recoveryFromArmReceiveRestoresFullListenSet()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureTwoDetectorBeaconFixture(hal, iface);

    hal.transactions.clear();
    iface.resetChipRecoveryForTest();
    static int packetParamsCalls;
    packetParamsCalls = 0;
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_PACKET_PARAMS), [](const std::vector<uint8_t> &) { return ++packetParamsCalls > 1; },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    iface.startReceive();
    TEST_ASSERT_TRUE_MESSAGE(iface.receiving(), "armReceive recovers and leaves RX armed");
    TEST_ASSERT_FALSE(iface.rxOfflineNow());
    TEST_ASSERT_EQUAL_UINT8(2, iface.appliedDetectorCountForTest());
    TEST_ASSERT_TRUE(iface.appliedValidForTest());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG)),
                                     "recovery programs the side detector once");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_SYNCWORD)),
                                     "recovery programs the side syncword once");
    radioType = savedType;
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
static void configureManualSidebandPaths(RecordingHal &hal, TestLr2021Interface &iface, uint8_t extraCount)
{
    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    memset(&channelFile, 0, sizeof(channelFile));
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.channel_num = 1;
    config.lora.tx_power = 10;
    config.lora.tx_enabled = true;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch = meshtastic_Channel_init_zero;
    ch.index = 0;
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
    initRegion();
    radioType = NO_RADIO;
    RadioPathResolution home;
    TEST_ASSERT_TRUE(resolveRadioPath(config.lora, "", RadioPathResolveOptions{}, true, home));
    RadioPath paths[5];
    const uint8_t sfs[] = {9, 8, 10, 7};
    const meshtastic_Config_LoRaConfig_ModemPreset presets[] = {
        meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW,
        meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST};
    paths[0] = home.path;
    for (uint8_t i = 0; i < extraCount && i < 4; i++) {
        paths[i + 1] = home.path;
        paths[i + 1].spreadFactor = sfs[i];
        paths[i + 1].preset = presets[i];
    }
    TEST_ASSERT_TRUE(radioPathService.publish(paths, extraCount + 1));
    bootSinglePathLr2021WithHal(hal, iface);
    TEST_ASSERT_TRUE(iface.receiving());
}

static meshtastic_MeshPacket *makeBoundPacket(PathRef ref, PacketId id)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->from = 0xAAAA0001;
    p->to = NODENUM_BROADCAST;
    p->id = id;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, ref, RADIO_PATH_CHANNEL_INVALID));
    return p;
}

// A path a transparent client only sends on must not take a detector from one it wants to hear.
static void test_lr2021_transmitOnlyPathTakesNoDetector()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    configureManualSidebandPaths(hal, iface, 2);
    RadioPath rows[MAX_RADIO_PATHS];
    PathRef refs[MAX_RADIO_PATHS];
    TEST_ASSERT_EQUAL_UINT8(3, radioPathService.copyPublishedPaths(rows, refs, MAX_RADIO_PATHS));
    for (const bool transmitOnly : {false, true}) {
        radioPathService.setClientPaths(rows, 3, transmitOnly ? 1u << 1 : 0);
        TEST_ASSERT_FALSE_MESSAGE(radioPathService.settingsMatchTable(), "asking for something else is a change");
        TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
        TEST_ASSERT_TRUE(radioPathService.settingsMatchTable());
        TEST_ASSERT_TRUE(iface.reconfigure());
        TEST_ASSERT_EQUAL(!transmitOnly, radioPathService.pathReceives(radioPathService.refFor(1)));
        TEST_ASSERT_TRUE(radioPathService.pathReceives(radioPathService.refFor(2)));
        RadioPath armed[LR2021_MAX_DETECTORS];
        TEST_ASSERT_EQUAL_UINT8(transmitOnly ? 2 : 3, iface.armedPaths(armed, LR2021_MAX_DETECTORS));
    }
    radioPathService.reset();
}

// The scan found a packet on the path we were about to send on, and the chip is receiving it. Going back to the listen
// paths at once would put the chip in standby and lose it.
static void test_lr2021_handoffOnTxPathFinishesBeforeListenSetReturns()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureManualSidebandPaths(hal, iface, 2);
    const uint8_t listening = iface.appliedDetectorCountForTest(); // automatic sidebands add a third
    TEST_ASSERT_GREATER_OR_EQUAL_UINT8(2, listening);
    meshtastic_MeshPacket *p = makeBoundPacket(radioPathService.refFor(0), 0x71002003);
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(iface, *p));
    TEST_ASSERT_TRUE(radioPathService.txAttemptSwitched(iface));

    hal.transactions.clear();
    iface.handOffOnTxPath();
    TEST_ASSERT_TRUE(iface.receiving());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_STANDBY)), "standby would drop the packet");
    TEST_ASSERT_EQUAL_UINT8(11, iface.getResolvedPath().spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(1, iface.appliedDetectorCountForTest());
    TEST_ASSERT_TRUE_MESSAGE(iface.appliedPathForDetector(0) == radioPathService.refFor(0), "it is heard on the TX path");

    iface.endHandoff();
    TEST_ASSERT_TRUE(iface.receiving());
    TEST_ASSERT_FALSE(radioPathService.txAttemptActive(iface));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(listening, iface.appliedDetectorCountForTest(), "every detector must be back");
    packetPool.release(p);
    radioType = savedType;
}

// A listen path that could not be restored puts the radio to sleep. Nothing after that may wake it again.
static void test_lr2021_rearmLeavesDisabledRadioAlone()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    iface.setDisabledForTest(true);
    hal.transactions.clear();
    iface.rearmReceive();
    const size_t sent = hal.transactions.size();
    iface.setDisabledForTest(false);
    TEST_ASSERT_EQUAL_size_t(0, sent);
}

static void test_lr2021_recoveryDuringTxScanKeepsTargetSf()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureManualSidebandPaths(hal, iface, 2);

    meshtastic_MeshPacket *p = makeBoundPacket(radioPathService.refFor(0), 0x71002001);
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(iface, *p));
    TEST_ASSERT_EQUAL_UINT8(11, iface.getResolvedPath().spreadFactor);
    hal.transactions.clear();
    iface.resetChipRecoveryForTest();
    TEST_ASSERT_TRUE(iface.maybeRecoverChipStateLossForTest());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(11, iface.getResolvedPath().spreadFactor, "recovery keeps the transmit target");
    const auto *mod = hal.last(op16(RADIOLIB_LR2021_CMD_SET_LORA_MODULATION_PARAMS));
    TEST_ASSERT_NOT_NULL(mod);
    TEST_ASSERT_GREATER_THAN_UINT32(2, mod->size());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(11, (*mod)[2] >> 4, "the last modulation programmed is the transmit target SF");
    TEST_ASSERT_EQUAL_UINT8(1, iface.appliedDetectorCountForTest());
    RadioPathHooks::finishTx(iface, *p, TxOutcome::Dropped);
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8(3, iface.armedPaths(armed, LR2021_MAX_DETECTORS));
    TEST_ASSERT_EQUAL_UINT8(8, armed[0].spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(9, armed[1].spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(11, armed[2].spreadFactor);
    radioType = savedType;
}

static void test_lr2021_recoveryDuringTxWithoutSwitchRestoresSidesAfterTx()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureManualSidebandPaths(hal, iface, 2);
    TEST_ASSERT_EQUAL_UINT8(8, iface.getResolvedPath().spreadFactor);

    meshtastic_MeshPacket *p = makeBoundPacket(radioPathService.refFor(2), 0x71002002);
    TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(iface, *p));
    hal.transactions.clear();
    iface.resetChipRecoveryForTest();
    TEST_ASSERT_TRUE(iface.maybeRecoverChipStateLossForTest());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, iface.appliedDetectorCountForTest(), "recovery during TX programs one detector");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG)),
                                     "recovery during TX does not program the listen set");
    hal.transactions.clear();
    RadioPathHooks::finishTx(iface, *p, TxOutcome::Dropped);
    TEST_ASSERT_GREATER_THAN_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG)),
                                            "finishTx restores the listen set");
    RadioPath armed[LR2021_MAX_DETECTORS];
    TEST_ASSERT_EQUAL_UINT8(3, iface.armedPaths(armed, LR2021_MAX_DETECTORS));
    TEST_ASSERT_EQUAL_UINT8(8, armed[0].spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(9, armed[1].spreadFactor);
    TEST_ASSERT_EQUAL_UINT8(11, armed[2].spreadFactor);
    TEST_ASSERT_TRUE(iface.appliedValidForTest());
    TEST_ASSERT_EQUAL_UINT8(3, iface.appliedDetectorCountForTest());
    radioType = savedType;
}

// SetLoraModulationParams turns the side detectors off. A frame too long for long interleaving needs one, even on the path the
// radio is listening on, where nothing else is reprogrammed: the other paths would go unheard after it.
static void test_lr2021_longFrameRestoresSidesAfterTx()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureManualSidebandPaths(hal, iface, 2);
    const auto setModulation = op16(RADIOLIB_LR2021_CMD_SET_LORA_MODULATION_PARAMS);
    const auto setSides = op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG);

    for (size_t numbytes : {253, 255, 253}) {
        const bool switches = numbytes > 253;
        meshtastic_MeshPacket *p = makeBoundPacket(radioPathService.refFor(2), 0x71002100 + numbytes);
        hal.transactions.clear();
        TEST_ASSERT_TRUE(RadioPathHooks::prepareTx(iface, *p));
        TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.launchTransmit(numbytes));
        TEST_ASSERT_EQUAL_MESSAGE(switches, hal.count(setModulation) > 0, "only the long frame reprograms the modulation");
        hal.transactions.clear();
        RadioPathHooks::finishTx(iface, *p, TxOutcome::Dropped);
        TEST_ASSERT_EQUAL_MESSAGE(switches, hal.count(setSides) > 0, "the side detectors come back after it, and only then");
        TEST_ASSERT_EQUAL_UINT8(3, iface.appliedDetectorCountForTest());
        TEST_ASSERT_TRUE(iface.appliedValidForTest());
    }
    radioType = savedType;
}

static void test_lr2021_targetOverrideLeavesReceiveMaskUnchanged()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureManualSidebandPaths(hal, iface, 2);
    const PathRef sideA = radioPathService.refFor(1);
    const PathRef sideB = radioPathService.refFor(2);
    TEST_ASSERT_TRUE(radioPathService.pathReceives(sideA));
    TEST_ASSERT_TRUE(radioPathService.pathReceives(sideB));
    TEST_ASSERT_FALSE(radioPathService.singlePath());

    RadioPath target;
    TEST_ASSERT_TRUE(radioPathService.resolve(radioPathService.refFor(0), target));
    TEST_ASSERT_TRUE(iface.reconfigureWithPath(target, radioPathService.refFor(0)));
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.pathReceives(sideA), "target override must not change the receive mask");
    TEST_ASSERT_TRUE(radioPathService.pathReceives(sideB));
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.singlePath(), "target override must not change single-path mode");
    TEST_ASSERT_EQUAL_UINT8(1, iface.appliedDetectorCountForTest());
    TEST_ASSERT_TRUE(iface.reconfigure());
    TEST_ASSERT_TRUE(radioPathService.pathReceives(sideA));
    TEST_ASSERT_TRUE(radioPathService.pathReceives(sideB));
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.singlePath(), "restore keeps the listening mask");
    radioType = savedType;
}

static void test_lr2021_targetOverrideFailureLeavesReceiveMaskUnchanged()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureManualSidebandPaths(hal, iface, 2);
    const PathRef sideA = radioPathService.refFor(1);
    const PathRef sideB = radioPathService.refFor(2);

    static bool rejected;
    rejected = false;
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG),
        [](const std::vector<uint8_t> &t) {
            if (t.size() <= 2 && !rejected) {
                rejected = true;
                return false;
            }
            return true;
        },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    RadioPath target;
    TEST_ASSERT_TRUE(radioPathService.resolve(radioPathService.refFor(0), target));
    TEST_ASSERT_FALSE_MESSAGE(iface.reconfigureWithPath(target, radioPathService.refFor(0)),
                              "failed target override returns false");
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.pathReceives(sideA), "failed override must not change the receive mask");
    TEST_ASSERT_TRUE(radioPathService.pathReceives(sideB));
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.singlePath(), "failed override must not change single-path mode");
    TEST_ASSERT_TRUE(iface.reconfigure());
    TEST_ASSERT_TRUE(radioPathService.pathReceives(sideA));
    TEST_ASSERT_TRUE(radioPathService.pathReceives(sideB));
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    radioType = savedType;
}

static void test_lr2021_targetOverrideTxOnlyPathLeavesReceiveMaskUnchanged()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
    const LoRaRadioType savedType = radioType;
    configureManualSidebandPaths(hal, iface, 4);
    const PathRef listedSide = radioPathService.refFor(1);
    const PathRef txOnly = radioPathService.refFor(4);
    TEST_ASSERT_TRUE(radioPathService.pathReceives(listedSide));
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.pathReceives(txOnly), "fifth path is receive-mask omitted");
    TEST_ASSERT_FALSE(radioPathService.singlePath());

    RadioPath target;
    TEST_ASSERT_TRUE(radioPathService.resolve(txOnly, target));
    TEST_ASSERT_TRUE(iface.reconfigureWithPath(target, txOnly));
    TEST_ASSERT_TRUE(radioPathService.pathReceives(listedSide));
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.pathReceives(txOnly), "TX-only target must not enter the receive mask");
    TEST_ASSERT_FALSE_MESSAGE(radioPathService.singlePath(), "TX-only target override must not change single-path mode");
    TEST_ASSERT_TRUE(iface.reconfigure());
    TEST_ASSERT_TRUE(radioPathService.pathReceives(listedSide));
    TEST_ASSERT_FALSE(radioPathService.pathReceives(txOnly));
    TEST_ASSERT_FALSE(radioPathService.singlePath());

    static bool rejected;
    rejected = false;
    hal.rejectUnless(
        op16(RADIOLIB_LR2021_CMD_SET_LORA_SIDE_DET_CONFIG),
        [](const std::vector<uint8_t> &t) {
            if (t.size() <= 2 && !rejected) {
                rejected = true;
                return false;
            }
            return true;
        },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    TEST_ASSERT_FALSE(iface.reconfigureWithPath(target, txOnly));
    TEST_ASSERT_TRUE(radioPathService.pathReceives(listedSide));
    TEST_ASSERT_FALSE(radioPathService.pathReceives(txOnly));
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    TEST_ASSERT_TRUE(iface.reconfigure());
    radioType = savedType;
}
#endif

static void runLr20x0InterfaceTests()
{
    RUN_TEST(test_lr20x0_isChannelActive_starts_a_cad_the_chip_accepts);
    RUN_TEST(test_lr20x0_isChannelActive_reports_a_detected_preamble_busy);
    RUN_TEST(test_lr20x0_isChannelActive_reports_cad_done_free);
    RUN_TEST(test_lr20x0_scanEndsWithoutAnInterrupt);
#if MESHTASTIC_MAX_RADIOS > 1
    RUN_TEST(test_lr20x0_radio1WithoutStandbyIsOffline);
#endif
    RUN_TEST(test_lr20x0_launchTransmit_reports_a_refused_settx);
    RUN_TEST(test_lr20x0_isChannelActive_reports_a_refused_cad_free);
    RUN_TEST(test_lr20x0_applyRegulator_sends_SetRegMode_from_standby_rc);
    RUN_TEST(test_lr20x0_applyRegulator_keeps_a_refused_SetRegMode_to_itself);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_lr20x0_interface_boots_with_saved_beacon_target);
#endif
    RUN_TEST(test_lr20x0_interface_single_path_boot_and_commit_skip_side_detector_commands);
    RUN_TEST(test_lr20x0_interface_keeps_the_radio_when_rx_cannot_be_armed_at_boot);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    RUN_TEST(test_lr20x0_interface_reports_rejected_rx_arm);
#endif
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_lr20x0_interface_skips_reload_of_running_pram_patch);
#endif
    RUN_TEST(test_lr20x0_interface_reconfigure_ldroCommandCount);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_lr20x0_failedStartLeavesNoInterrupt);
#endif
    RUN_TEST(test_lr20x0_bandHopIsJudgedPerRadio);
    RUN_TEST(test_lr20x0_startReceive_clears_a_cut_off_frame_from_the_rx_fifo);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    RUN_TEST(test_lr2021_preparationConditionRejectsFailedCorrectionAndReboot);
#endif
#if RADIO_PATHS_AUTO_SIDEBANDS && !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    RUN_TEST(test_lr2021_coldBootAutoSidebandsAfterDetection);
    RUN_TEST(test_lr2021_coldBootAutoSidebandFailureFallsBackToLeadPath);
    RUN_TEST(test_lr2021_regionCorrectionRebuildSkipsSecondSetup);
#endif
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS)
    RUN_TEST(test_lr2021_singlePathRecoverySendsNoExtraCommands);
    RUN_TEST(test_lr2021_transmitOnlyPathTakesNoDetector);
    RUN_TEST(test_lr2021_handoffOnTxPathFinishesBeforeListenSetReturns);
    RUN_TEST(test_lr2021_rearmLeavesDisabledRadioAlone);
    RUN_TEST(test_lr2021_recoveryDuringTxScanKeepsTargetSf);
    RUN_TEST(test_lr2021_recoveryDuringTxWithoutSwitchRestoresSidesAfterTx);
    RUN_TEST(test_lr2021_longFrameRestoresSidesAfterTx);
    RUN_TEST(test_lr2021_targetOverrideLeavesReceiveMaskUnchanged);
    RUN_TEST(test_lr2021_targetOverrideFailureLeavesReceiveMaskUnchanged);
    RUN_TEST(test_lr2021_targetOverrideTxOnlyPathLeavesReceiveMaskUnchanged);
#endif
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_LISTEN_SETS) &&                                        \
    !(MESHTASTIC_EXCLUDE_RADIO_PATHS_BEACON_RX)
    RUN_TEST(test_lr2021_recoveryRestoresFullListenSet);
    RUN_TEST(test_lr2021_recoveryProgramFailureUpdatesMap);
    RUN_TEST(test_lr2021_sideProgramFailureInReconfigureUpdatesMap);
    RUN_TEST(test_lr2021_recoveryFromArmReceiveRestoresFullListenSet);
#endif
}
