#pragma once

// LR11x0Interface::init() and LR20x0Interface::init(), run whole against a modelled chip, for #12655: what a RadioLib bump
// breaks without a compile error to show for it. All pass on RadioLib before 8.0; on 8.0 and later they fail until the
// interfaces handle the change.
//
// RF switch: from jgromes/RadioLib@c5f30a1c5 setRfSwitchTable() only stores the table and begin() programs the DIOs. An
// interface that hands the table over after its last begin() comes up with the front-end switch unconfigured, and is deaf
// and mute. The tests look only at what the chip was sent since its last hardware reset, so they hold for either order.
//
// TCXO_OPTIONAL: before 8.0 findChip() takes a failed version read for a found chip, so begin() goes on to fail on the
// oscillator and the interface tries the other one. RadioLib 8.0 and later retries the read and then returns
// RADIOLIB_ERR_CHIP_NOT_FOUND, which the interfaces exclude from that fallback, so the radio stays down.
//
// LR11x0 oscillator: RadioLib 8.0 and later also drops from the TCXO to the crystal inside begin(). An interface that does not
// notice turns the TCXO back on afterwards, on a board that has none.

#include "RecordingHal.h"
#include "TestUtil.h"
#include "lr20x0_interface_tests.h"
#include "mesh/LR1121Interface.h"
#include "mesh/LR2021Interface.h"
#include "mesh/MeshService.h"
#include "platform/portduino/PortduinoGlue.h"

static constexpr uint32_t INIT_TEST_IRQ_PIN = 7;
static constexpr uint32_t INIT_TEST_RESET_PIN = 8;

// findChip() gives up after this many version reads, so refusing this many loses exactly one begin().
static constexpr int VERSION_READS_PER_BEGIN = 10;

// recoverChipStateLoss() is private in the interfaces but protected, and virtual, in their base. So is the driver.
struct RecoveryAccess : RadioLibInterface {
    static bool recover(RadioLibInterface &iface) { return (iface.*(&RecoveryAccess::recoverChipStateLoss))(); }
    static PhysicalLayer &driver(RadioLibInterface &iface) { return *(iface.*(&RecoveryAccess::iface)); }
};

// tearDown() calls this, so a failed assertion cannot leave its board config to the next test.
static void resetInitTestBoard()
{
    portduino_config.has_rfswitch_table = false;
    portduino_config.tcxo_optional = false;
    portduino_config.dio3_tcxo_voltage = 0;
    for (auto &dio : portduino_config.rfswitch_dio_num)
        dio = -1;
    for (auto &high : portduino_config.rfswitch_mode_high)
        high = 0;
}

static RecordingHal &initTestHal()
{
    RecordingHal &hal = freshHal();
    hal.irqPin = INIT_TEST_IRQ_PIN;
    hal.resetPin = INIT_TEST_RESET_PIN;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true; // without one the SF is 0, which every begin() refuses
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();
    if (!service)
        service = new MeshService();
    return hal;
}

// Never destroyed, as in lr20x0Interface(): each registers a worker thread and observers. One per test, because init()
// leaves driver state (the stored switch table, XOSC standby) that would hide a fault from the next test.
template <class Iface> static Iface &newInterface(RecordingHal &hal)
{
    static RecordingLockingHal lockingHal(hal);
    static std::vector<Iface *> keep; // reachable, for LeakSanitizer
    keep.push_back(new Iface(&lockingHal, 1, INIT_TEST_IRQ_PIN, INIT_TEST_RESET_PIN, RADIOLIB_NC));
    return *keep.back();
}

// Slot 0 is high in RX, slot 1 in TX.
static void boardHasRfSwitch(int8_t rxDio, int8_t txDio)
{
    portduino_config.has_rfswitch_table = true;
    portduino_config.rfswitch_dio_num[0] = rxDio;
    portduino_config.rfswitch_dio_num[1] = txDio;
    portduino_config.rfswitch_mode_high[RFSW_RX] = 1 << 0;
    portduino_config.rfswitch_mode_high[RFSW_TX] = 1 << 1;
}

static bool refuseAll(const std::vector<uint8_t> &)
{
    return false;
}

// --- LR11x0 ---

static RecordingHal &lr1121InitHal(int refusedVersionReads = 0)
{
    RecordingHal &hal = initTestHal();
    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
    hal.replyTimes(refusedVersionReads, op16(RADIOLIB_LR11X0_CMD_GET_VERSION), {RADIOLIB_LRXXXX_STAT_1_CMD_PERR});
    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_VERSION), 0x04, {0x04, 0x22, RADIOLIB_LR11X0_DEVICE_LR1121, 0x01, 0x03}, 1);
    return hal;
}

// LR11x0Interface::init() can return true after a begin() that failed part way, so check the chip got its modem settings.
static void assertLr11x0BeginCompleted(const RecordingHal &hal)
{
    const auto *t = hal.lastSinceReset(op16(RADIOLIB_LR11X0_CMD_SET_MODULATION_PARAMS));
    TEST_ASSERT_NOT_NULL_MESSAGE(t, "begin() failed before the modulation parameters");
    TEST_ASSERT_EQUAL_UINT8(11, (*t)[2]); // LongFast SF
}

static void assertLr11x0RfSwitchProgrammed(const RecordingHal &hal)
{
    assertLr11x0BeginCompleted(hal);
    const auto *t = hal.lastSinceReset(op16(RADIOLIB_LR11X0_CMD_SET_DIO_AS_RF_SWITCH));
    TEST_ASSERT_NOT_NULL_MESSAGE(t, "RF switch not programmed since the last chip reset: set the table before begin()");
    TEST_ASSERT_EQUAL_UINT32(10, t->size());         // opcode(2) + enable, stby, rx, tx, tx_hp, tx_hf, gnss, wifi
    const uint8_t want[] = {0x03, 0x00, 0x01, 0x02}; // DIO5 and DIO6 enabled, DIO5 high in RX, DIO6 in TX
    TEST_ASSERT_EQUAL_UINT8_ARRAY(want, t->data() + 2, sizeof(want));
}

static void test_lr11x0_init_leaves_the_rf_switch_programmed()
{
    RecordingHal &hal = lr1121InitHal();
    boardHasRfSwitch(5, 6);
    auto &iface = newInterface<LR1121Interface>(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertLr11x0RfSwitchProgrammed(hal);
}

static void test_lr11x0_recovery_leaves_the_rf_switch_programmed()
{
    RecordingHal &hal = lr1121InitHal();
    boardHasRfSwitch(5, 6);
    auto &iface = newInterface<LR1121Interface>(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    hal.resetAt = 0;
    TEST_ASSERT_TRUE(RecoveryAccess::recover(iface));
    assertLr11x0RfSwitchProgrammed(hal);
}

// A TCXO board: the chip refuses to calibrate until the TCXO is on. LR11x0Interface tries the crystal first.
static void test_lr11x0_tcxo_optional_falls_back_when_the_version_read_fails()
{
    RecordingHal &hal = lr1121InitHal(VERSION_READS_PER_BEGIN);
    portduino_config.tcxo_optional = true;
    hal.rejectUnless(
        op16(RADIOLIB_LR11X0_CMD_CALIBRATE),
        [&hal](const std::vector<uint8_t> &) {
            if (hal.lastSinceReset(op16(RADIOLIB_LR11X0_CMD_SET_TCXO_MODE)))
                return true;
            hal.endReplyTimes(); // before 8.0 begin() reads the version once and gets here: only that begin() is to lose it
            return false;
        },
        RADIOLIB_LRXXXX_STAT_1_CMD_PERR);
    auto &iface = newInterface<LR1121Interface>(hal);
    TEST_ASSERT_TRUE_MESSAGE(iface.init(), "no TCXO attempt after the crystal one failed: is CHIP_NOT_FOUND still excluded?");
    TEST_ASSERT_NOT_NULL(hal.lastSinceReset(op16(RADIOLIB_LR11X0_CMD_SET_TCXO_MODE)));
    assertLr11x0BeginCompleted(hal);
}

// A crystal board configured for a TCXO, which the chip refuses to turn on. Not modelled as a failed calibration: without
// paranoid SPI, as we build it, RadioLib sees that one too late to fall back. Either init() fails, as before
// RadioLib 8.0, or the radio is up on its crystal and the TCXO stays off.
static void test_lr11x0_init_leaves_the_tcxo_off_after_a_crystal_fallback()
{
    RecordingHal &hal = lr1121InitHal();
    portduino_config.dio3_tcxo_voltage = 1800;
    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_ERRORS), 0x04,
              {0x04, RADIOLIB_LR11X0_ERROR_STAT_HF_XOSC_START_ERR >> 8, RADIOLIB_LR11X0_ERROR_STAT_HF_XOSC_START_ERR & 0xFF}, 1);
    hal.rejectUnless(
        op16(RADIOLIB_LR11X0_CMD_SET_TCXO_MODE),
        [](const std::vector<uint8_t> &t) { return t.size() > 2 && t[2] == 0 && t.back() == 0; }, // (0, 0) turns it off
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    auto &iface = newInterface<LR1121Interface>(hal);
    const bool up = iface.init();
#if RADIOLIB_VERSION_MAJOR >= 8
    TEST_ASSERT_TRUE_MESSAGE(up, "begin() did not fall back to the crystal");
#else
    if (!up)
        return;
#endif
    assertLr11x0BeginCompleted(hal);
    TEST_ASSERT_NULL_MESSAGE(hal.lastSinceReset(op16(RADIOLIB_LR11X0_CMD_SET_TCXO_MODE)),
                             "begin() fell back to the crystal, then the interface turned the TCXO on again");
}

// Another LR11x0 part than the driver's: begin() stops before the modem settings, so the radio must not come up.
static void test_lr11x0_init_refuses_another_part()
{
    RecordingHal &hal = initTestHal();
    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_VERSION), 0x04, {0x04, 0x22, RADIOLIB_LR11X0_DEVICE_LR1120, 0x01, 0x03}, 1);
    auto &iface = newInterface<LR1121Interface>(hal);
    TEST_ASSERT_FALSE_MESSAGE(iface.init(), "begin() failed and init() reported a working radio");
}

// --- LR20x0 ---

static void lr2021RefuseVersionReads(RecordingHal &hal, int refused)
{
    hal.replyTimes(refused, op16(RADIOLIB_LR2021_CMD_GET_VERSION), {RADIOLIB_LRXXXX_STAT_1_CMD_PERR});
}

// begin() widens the status to two bytes, so data starts at the third here, not the second as in lr20x0Interface().
static RecordingHal &lr2021InitHal()
{
    RecordingHal &hal = initTestHal();
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x00, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
    hal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x00, 0x01, 0x18}, 1);
    return hal;
}

static void assertLr2021RfSwitchProgrammed(const RecordingHal &hal)
{
    const struct {
        uint8_t dio, modes; // SetDioRfSwitchConfig: bit 1 = RX LF, bit 2 = TX LF
    } want[] = {{6, 1 << 1}, {7, 1 << 2}};
    for (const auto &w : want) {
        auto function = op16(RADIOLIB_LR2021_CMD_SET_DIO_FUNCTION);
        function.push_back(w.dio);
        const auto *t = hal.lastSinceReset(function);
        TEST_ASSERT_NOT_NULL_MESSAGE(t, "RF switch not programmed since the last chip reset: set the table before begin()");
        TEST_ASSERT_EQUAL_HEX8(RADIOLIB_LR2021_DIO_FUNCTION_RF_SWITCH, (*t)[3] & 0xF0);

        auto modes = op16(RADIOLIB_LR2021_CMD_SET_DIO_RF_SWITCH_CONFIG);
        modes.push_back(w.dio);
        t = hal.lastSinceReset(modes);
        TEST_ASSERT_NOT_NULL(t);
        TEST_ASSERT_EQUAL_HEX8(w.modes, (*t)[3]);
    }
}

static void test_lr20x0_init_leaves_the_rf_switch_programmed()
{
    RecordingHal &hal = lr2021InitHal();
    boardHasRfSwitch(6, 7); // DIO5 is the default IRQ line
    auto &iface = newInterface<LR2021Interface>(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertLr2021RfSwitchProgrammed(hal);
}

static void test_lr20x0_recovery_leaves_the_rf_switch_programmed()
{
    RecordingHal &hal = lr2021InitHal();
    boardHasRfSwitch(6, 7);
    auto &iface = newInterface<LR2021Interface>(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    hal.resetAt = 0;
    TEST_ASSERT_TRUE(RecoveryAccess::recover(iface));
    assertLr2021RfSwitchProgrammed(hal);
}

// A crystal board, as the nRF52 ProMicro in #12655: the chip refuses SetTcxoMode. LR20x0Interface tries the TCXO first.
static void test_lr20x0_tcxo_optional_falls_back_when_the_version_read_fails()
{
    RecordingHal &hal = lr2021InitHal();
    lr2021RefuseVersionReads(hal, VERSION_READS_PER_BEGIN);
    portduino_config.tcxo_optional = true;
    hal.rejectUnless(op16(RADIOLIB_LR2021_CMD_SET_TCXO_MODE), refuseAll, RADIOLIB_LRXXXX_STAT_1_CMD_PERR);
    auto &iface = newInterface<LR2021Interface>(hal);
    TEST_ASSERT_TRUE_MESSAGE(iface.init(), "no crystal attempt after the TCXO one failed: is CHIP_NOT_FOUND still excluded?");
    TEST_ASSERT_NULL(hal.lastSinceReset(op16(RADIOLIB_LR2021_CMD_SET_TCXO_MODE)));
}

// The band-hop and recovery path, fullBegin(), has its own copy of the fallback.
static void test_lr20x0_recovery_falls_back_when_the_version_read_fails()
{
    RecordingHal &hal = lr2021InitHal();
    portduino_config.tcxo_optional = true;
    hal.rejectUnless(op16(RADIOLIB_LR2021_CMD_SET_TCXO_MODE), refuseAll, RADIOLIB_LRXXXX_STAT_1_CMD_PERR);
    auto &iface = newInterface<LR2021Interface>(hal);
    TEST_ASSERT_TRUE(iface.init());
    lr2021RefuseVersionReads(hal, VERSION_READS_PER_BEGIN);
    TEST_ASSERT_TRUE_MESSAGE(RecoveryAccess::recover(iface),
                             "no crystal attempt after the TCXO one failed: is CHIP_NOT_FOUND still excluded?");
    TEST_ASSERT_NULL(hal.lastSinceReset(op16(RADIOLIB_LR2021_CMD_SET_TCXO_MODE)));
}

// readData() on an interface of its own, after init(): reading the IRQ flags leaves the driver on two-byte statuses, which
// lr20x0Interface()'s replies are not. The flags come with a six-byte status read that has no opcode.
static int16_t lr2021ReadFrame(RecordingHal &hal, uint32_t irq)
{
    auto &iface = newInterface<LR2021Interface>(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    hal.reply({0, 0, 0, 0, 0, 0}, 0x04,
              {0x04, 0x04, (uint8_t)(irq >> 24), (uint8_t)(irq >> 16), (uint8_t)(irq >> 8), (uint8_t)irq});
    uint8_t data[4] = {};
    return RecoveryAccess::driver(iface).readData(data, sizeof(data));
}

// RadioLib from 8.0.0 leaves the FIFO clear out of readData(). The FIFO appends, so the next frame would be read from the
// remains of this one.
static void test_lr20x0_readData_empties_the_rx_fifo()
{
    RecordingHal &hal = lr2021InitHal();
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE,
                            lr2021ReadFrame(hal, RADIOLIB_LR2021_IRQ_RX_DONE | RADIOLIB_LR2021_IRQ_LORA_HEADER_VALID));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count(op16(RADIOLIB_LR2021_CMD_READ_RX_FIFO)));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, hal.count(op16(RADIOLIB_LR2021_CMD_CLEAR_RX_FIFO)), "frame read, RX FIFO not emptied");
}

// RadioLib from 8.0.0 has this check commented out (jgromes/RadioLib@24f23855), and takes such a frame for a good one.
static void test_lr20x0_readData_refuses_a_frame_without_a_valid_header()
{
    RecordingHal &hal = lr2021InitHal();
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_LORA_HEADER_DAMAGED, lr2021ReadFrame(hal, RADIOLIB_LR2021_IRQ_RX_DONE));
}

static void runRadioInitTests()
{
    RUN_TEST(test_lr11x0_init_leaves_the_rf_switch_programmed);
    RUN_TEST(test_lr11x0_recovery_leaves_the_rf_switch_programmed);
    RUN_TEST(test_lr11x0_tcxo_optional_falls_back_when_the_version_read_fails);
    RUN_TEST(test_lr11x0_init_leaves_the_tcxo_off_after_a_crystal_fallback);
    RUN_TEST(test_lr11x0_init_refuses_another_part);
    RUN_TEST(test_lr20x0_init_leaves_the_rf_switch_programmed);
    RUN_TEST(test_lr20x0_recovery_leaves_the_rf_switch_programmed);
    RUN_TEST(test_lr20x0_tcxo_optional_falls_back_when_the_version_read_fails);
    RUN_TEST(test_lr20x0_recovery_falls_back_when_the_version_read_fails);
    RUN_TEST(test_lr20x0_readData_empties_the_rx_fifo);
    RUN_TEST(test_lr20x0_readData_refuses_a_frame_without_a_valid_header);
}
