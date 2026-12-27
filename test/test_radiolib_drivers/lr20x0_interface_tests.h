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
//
// Transmit power below the chip's minimum: see InterfaceFixture.h. The LR2021 has one minimum per band, and RadioLib picks
// the band by frequency, so the region alone must not decide it.

#include "InterfaceFixture.h"
#include "RecordingHal.h"
#include "TestUtil.h"
#include "lr2021_tests.h"
#include "mesh/LR2021Interface.h"
#include "mesh/MeshRadio.h"
#include "mesh/NodeDB.h"

static constexpr uint32_t LR20X0_TEST_IRQ_PIN = 7;

class TestLr2021Interface : public LR2021Interface
{
  public:
    explicit TestLr2021Interface(RecordingLockingHal *hal)
        : LR2021Interface(hal, 1, LR20X0_TEST_IRQ_PIN, RADIOLIB_NC, RADIOLIB_NC)
    {
    }

    using LR20x0Interface<LR2021>::applyRegulator;
    using LR20x0Interface<LR2021>::isChannelActive;
    using LR20x0Interface<LR2021>::launchTransmit;
    using LR20x0Interface<LR2021>::startReceive;

    // The plain chip command: setStandbyXOSC() would also latch XOSC standby into the suite's shared driver.
    int16_t chipStandby(uint8_t mode) { return lora.standby(mode); }
    int16_t setCrc() { return lora.setCRC(2); }

    // init() would set the SF via begin(); RadioLib's default det_peak lookup needs one (see lr2021SetSf).
    void setSpreadingFactor(uint8_t sf) { TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, lora.setSpreadingFactor(sf)); }

    // begin() also tunes before it writes the SF, and that ordering is load-bearing: the SF write ends
    // in the DC-DC workaround's closing setFrequency(freqMHz), so without a frequency it fails with
    // INVALID_FREQUENCY (see lr2021Tune).
    void tune(RecordingHal &hal) { lr2021Tune(hal, lora); }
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
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    lr2021ModelCadExitCheck(hal);
    hal.irqPin = LR20X0_TEST_IRQ_PIN;
    iface->tune(hal);
    iface->setSpreadingFactor(9);
    hal.transactions.clear();
    return *iface;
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

// Re-arming a running RX clears the FIFO between the standby that stops it and the SetRx that restarts it.
static void test_lr20x0_startReceive_clears_a_cut_off_frame_from_the_rx_fifo()
{
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0Interface(hal);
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

// A second interface for the tests that run init(): begin() leaves the driver on 16-bit status framing, which the
// replies scripted for the shared one above do not fit. The packet type is repeated so it parses with either width.
static TestLr2021Interface &lr20x0PowerInterface(RecordingHal &hal)
{
    static RecordingLockingHal lockingHal(hal);
    static TestLr2021Interface *iface = new TestLr2021Interface(&lockingHal);
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x04, 0x01, 0x18}, 1);
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04,
              {0x04, RADIOLIB_LR2021_PACKET_TYPE_LORA, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    hal.reply({0, 0, 0, 0, 0, 0}, 0x00, {0x04, 0x04}); // no IRQ pending, or startReceive() queues a phantom RX_DONE
    return *iface;
}

// SetTxParams carries a PA table value, not dBm: 0x08 is the sub-GHz table's -9 dBm entry, 0xDA the 2.4 GHz table's -19.
static void assertLr20x0TxPower(const RecordingHal &hal, uint8_t paVal, bool highBand)
{
    const auto *tx = hal.last(op16(RADIOLIB_LR2021_CMD_SET_TX_PARAMS));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, "no SetTxParams: RadioLib refused the power");
    TEST_ASSERT_EQUAL_HEX8(paVal, (*tx)[2]);
    const auto *pa = hal.last(op16(RADIOLIB_LR2021_CMD_SET_PA_CONFIG));
    TEST_ASSERT_NOT_NULL(pa);
    TEST_ASSERT_EQUAL_HEX8(highBand ? 0x80 : 0x00, (*pa)[2] & 0x80);
}

static void test_lr20x0_init_raises_a_low_power_to_the_sub_ghz_minimum()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_US, -128);
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0PowerInterface(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertLr20x0TxPower(hal, 0x08, false);
}

static void test_lr20x0_init_raises_a_low_power_to_the_2g4_minimum()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, -128);
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0PowerInterface(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertLr20x0TxPower(hal, 0xDA, true);
}

// The 2.4 GHz region tuned below 1.5 GHz uses the sub-GHz PA, which refuses the 2.4 GHz minimum.
static void test_lr20x0_minimum_follows_the_frequency_not_the_region()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, -128);
    config.lora.override_frequency = 915.0f;
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0PowerInterface(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertLr20x0TxPower(hal, 0x08, false);
}

static void test_lr20x0_reconfigure_raises_a_low_power_without_a_reinit()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_US, 10);
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0PowerInterface(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    config.lora.tx_power = -128;
    TEST_ASSERT_TRUE(iface.reconfigure());
    assertLr20x0TxPower(hal, 0x08, false);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_GET_VERSION)), "went through begin()");
}

static void test_lr20x0_band_hop_raises_a_low_power_to_the_new_bands_minimum()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_US, 10);
    RecordingHal &hal = freshHal();
    auto &iface = lr20x0PowerInterface(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, -128);
    TEST_ASSERT_TRUE(iface.reconfigure());
    assertLr20x0TxPower(hal, 0xDA, true);
}

static void runLr20x0InterfaceTests()
{
    RUN_TEST(test_lr20x0_isChannelActive_starts_a_cad_the_chip_accepts);
    RUN_TEST(test_lr20x0_isChannelActive_reports_a_detected_preamble_busy);
    RUN_TEST(test_lr20x0_isChannelActive_reports_cad_done_free);
    RUN_TEST(test_lr20x0_launchTransmit_reports_a_refused_settx);
    RUN_TEST(test_lr20x0_isChannelActive_reports_a_refused_cad_free);
    RUN_TEST(test_lr20x0_applyRegulator_sends_SetRegMode_from_standby_rc);
    RUN_TEST(test_lr20x0_applyRegulator_keeps_a_refused_SetRegMode_to_itself);
    RUN_TEST(test_lr20x0_startReceive_clears_a_cut_off_frame_from_the_rx_fifo);
    RUN_TEST(test_lr20x0_init_raises_a_low_power_to_the_sub_ghz_minimum);
    RUN_TEST(test_lr20x0_init_raises_a_low_power_to_the_2g4_minimum);
    RUN_TEST(test_lr20x0_minimum_follows_the_frequency_not_the_region);
    RUN_TEST(test_lr20x0_reconfigure_raises_a_low_power_without_a_reinit);
    RUN_TEST(test_lr20x0_band_hop_raises_a_low_power_to_the_new_bands_minimum);
}
