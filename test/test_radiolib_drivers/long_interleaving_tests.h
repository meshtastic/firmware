#pragma once

// Long interleaving in LR11x0Interface, LR20x0Interface and SX128xInterface, from init() to launchTransmit().
//
// RadioLib's begin() programs the coding rate without long interleaving. The interfaces used to ask for it only in
// reconfigure(), so a node sent without it from boot until its settings were next saved, and again after every reboot. An
// LR2021 also lost it on a hop between its bands. programCodingRate() must follow every begin(), and the chip must end
// init() on the coding rate reconfigure() gives it.
//
// Long interleaving with the CRC on carries at most 253 bytes, and Meshtastic's frames go up to 255. A longer one must go
// out without it, and the next one with it again. RadioLib checks that limit in transmit() but not in startTransmit(), the
// call the interfaces make, so nothing else would notice. Frames that need no switch must not cost any SPI between the
// channel scan and the TX. A refused switch must not be taken for a done one: without paranoid SPI, RadioLib returns success
// from the setter and the refusal shows up in the next command.
//
// The header tells the receiver which interleaving a frame has, so only what the chip is told before a TX matters here.

#include "RecordingHal.h"
#include "TestUtil.h"
#include "lr20x0_interface_tests.h"
#include "mesh/LR1121Interface.h"
#include "mesh/MeshService.h"
#include "mesh/SX1280Interface.h"

/// One interface type: how to answer its begin(), and where its SetModulationParams carries the coding rate
struct InterleavingChip {
    const char *name;
    meshtastic_Config_LoRaConfig_RegionCode region;
    void (*answer)(RecordingHal &);
    std::vector<uint8_t> setModulation;
    uint8_t (*codingRate)(const std::vector<uint8_t> &frame);
};

static const InterleavingChip kLr1121 = {
    "LR1121", meshtastic_Config_LoRaConfig_RegionCode_US,
    [](RecordingHal &hal) {
        hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
        hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_VERSION), 0x01, {0x04, 0x22, RADIOLIB_LR11X0_DEVICE_LR1121}, 1);
    },
    op16(RADIOLIB_LR11X0_CMD_SET_MODULATION_PARAMS), [](const std::vector<uint8_t> &t) { return t[4]; }};

static const InterleavingChip kLr2021 = {
    "LR2021", meshtastic_Config_LoRaConfig_RegionCode_US,
    [](RecordingHal &hal) {
        hal.reply(op16(RADIOLIB_LR2021_CMD_GET_PACKET_TYPE), 0x04, {0x04, 0x04, RADIOLIB_LR2021_PACKET_TYPE_LORA}, 1);
        hal.reply(op16(RADIOLIB_LR2021_CMD_GET_VERSION), 0x04, {0x04, 0x04, 0x01, 0x18}, 1);
    },
    op16(RADIOLIB_LR2021_CMD_SET_LORA_MODULATION_PARAMS), [](const std::vector<uint8_t> &t) { return (uint8_t)(t[3] >> 4); }};

static const InterleavingChip kSx1280 = {"SX1280",
                                         meshtastic_Config_LoRaConfig_RegionCode_LORA_24,
                                         [](RecordingHal &hal) {
                                             hal.reply({RADIOLIB_SX128X_CMD_GET_PACKET_TYPE}, RADIOLIB_SX128X_PACKET_TYPE_LORA);
                                             hal.reply({RADIOLIB_SX128X_CMD_READ_REGISTER,
                                                        RADIOLIB_SX128X_REG_VERSION_STRING >> 8,
                                                        RADIOLIB_SX128X_REG_VERSION_STRING & 0xFF},
                                                       0x00, {0x04, 0x04, 0x04, 0x04, 'S', 'X', '1', '2', '8', '0'});
                                         },
                                         {RADIOLIB_SX128X_CMD_SET_MODULATION_PARAMS},
                                         [](const std::vector<uint8_t> &t) { return t[3]; }};

// RadioLib's codes for a coding rate: 1 to 4 is 4/5 to 4/8 as usual, 5 to 7 is 4/5, 4/6 and 4/8 with long interleaving
static constexpr uint8_t CR_4_5 = 1, CR_4_7 = 3, CR_4_8 = 4, CR_4_5_LONG = 5, CR_4_8_LONG = 7;

template <class Driver> class InterleavingInterface : public Driver
{
  public:
    explicit InterleavingInterface(RecordingLockingHal *hal) : Driver(hal, 1, 7, RADIOLIB_NC, RADIOLIB_NC) {}
    using Driver::launchTransmit;
};

static void setInterleavingConfig(meshtastic_Config_LoRaConfig_RegionCode region, uint8_t codingRate)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    radioPathService.reset(); // or the LR2021 listens on the paths of the test before this one
#endif
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = region;
    config.lora.use_preset = false;
    config.lora.bandwidth = region == meshtastic_Config_LoRaConfig_RegionCode_LORA_24 ? 800 : 250;
    config.lora.spread_factor = 9;
    config.lora.coding_rate = codingRate;
    config.lora.tx_enabled = true;
    initRegion();
}

// One of each, never destroyed, for the reasons given at lr20x0Interface(); init() also observes `service`.
template <class Driver>
static InterleavingInterface<Driver> &startedInterface(const InterleavingChip &chip, RecordingHal &hal, uint8_t codingRate)
{
    static RecordingLockingHal lockingHal(hal);
    if (!service)
        service = new MeshService();
    setInterleavingConfig(chip.region, codingRate);
    static auto *iface = new InterleavingInterface<Driver>(&lockingHal);
    chip.answer(hal);
    TEST_ASSERT_TRUE_MESSAGE(iface->init(), chip.name);
    return *iface;
}

static uint8_t lastCodingRate(const InterleavingChip &chip, const RecordingHal &hal)
{
    const auto *t = hal.last(chip.setModulation);
    TEST_ASSERT_NOT_NULL_MESSAGE(t, chip.name);
    return chip.codingRate(*t);
}

template <class Driver> static void checkInitMatchesReconfigure(const InterleavingChip &chip, uint8_t codingRate, uint8_t code)
{
    RecordingHal &hal = freshHal();
    auto &iface = startedInterface<Driver>(chip, hal, codingRate);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(code, lastCodingRate(chip, hal), chip.name);
    hal.transactions.clear();
    TEST_ASSERT_TRUE_MESSAGE(iface.reconfigure(), chip.name);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(code, lastCodingRate(chip, hal), chip.name);
}

static void test_long_interleaving_is_on_after_init()
{
    checkInitMatchesReconfigure<LR1121Interface>(kLr1121, 5, CR_4_5_LONG);
    checkInitMatchesReconfigure<LR2021Interface>(kLr2021, 5, CR_4_5_LONG);
    checkInitMatchesReconfigure<SX1280Interface>(kSx1280, 5, CR_4_5_LONG);
    checkInitMatchesReconfigure<LR1121Interface>(kLr1121, 8, CR_4_8_LONG);
    checkInitMatchesReconfigure<LR2021Interface>(kLr2021, 8, CR_4_8_LONG);
    checkInitMatchesReconfigure<SX1280Interface>(kSx1280, 8, CR_4_8_LONG);
}

static void test_long_interleaving_stays_off_at_4_7()
{
    checkInitMatchesReconfigure<LR1121Interface>(kLr1121, 7, CR_4_7);
    checkInitMatchesReconfigure<LR2021Interface>(kLr2021, 7, CR_4_7);
    checkInitMatchesReconfigure<SX1280Interface>(kSx1280, 7, CR_4_7);
}

// A hop between its bands restarts the LR2021 with begin(), as recovering a chip that lost its settings does.
static void test_long_interleaving_survives_an_lr2021_band_hop()
{
    RecordingHal &hal = freshHal();
    auto &iface = startedInterface<LR2021Interface>(kLr2021, hal, 5);
    for (auto region : {meshtastic_Config_LoRaConfig_RegionCode_LORA_24, meshtastic_Config_LoRaConfig_RegionCode_US}) {
        setInterleavingConfig(region, 5);
        hal.transactions.clear();
        TEST_ASSERT_TRUE(iface.reconfigure());
        TEST_ASSERT_GREATER_THAN_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR2021_CMD_SET_PACKET_TYPE)), "no begin() on the hop");
        TEST_ASSERT_EQUAL_UINT8(CR_4_5_LONG, lastCodingRate(kLr2021, hal));
    }
}

template <class Driver>
static void checkLongFrames(const InterleavingChip &chip, uint8_t codingRate, uint8_t longCode, uint8_t shortCode)
{
    RecordingHal &hal = freshHal();
    auto &iface = startedInterface<Driver>(chip, hal, codingRate);
    struct Send {
        size_t numbytes;
        bool switches;
        uint8_t code;
    };
    const Send sends[] = {{253, false, longCode}, {254, true, shortCode}, {255, true, shortCode},
                          {253, true, longCode},  {16, false, longCode},  {255, true, shortCode}};
    for (const Send &send : sends) {
        hal.transactions.clear();
        TEST_ASSERT_EQUAL_INT16_MESSAGE(RADIOLIB_ERR_NONE, iface.launchTransmit(send.numbytes), chip.name);
        TEST_ASSERT_EQUAL_MESSAGE(send.switches, hal.count(chip.setModulation) > 0, chip.name);
        if (send.switches)
            TEST_ASSERT_EQUAL_UINT8_MESSAGE(send.code, lastCodingRate(chip, hal), chip.name);
    }
    // Saving settings after a long frame leaves the next long frame to switch for itself
    TEST_ASSERT_TRUE_MESSAGE(iface.reconfigure(), chip.name);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(longCode, lastCodingRate(chip, hal), chip.name);
    TEST_ASSERT_EQUAL_INT16_MESSAGE(RADIOLIB_ERR_NONE, iface.launchTransmit(255), chip.name);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(shortCode, lastCodingRate(chip, hal), chip.name);
}

static void test_frames_over_253_bytes_go_without_long_interleaving()
{
    checkLongFrames<LR1121Interface>(kLr1121, 5, CR_4_5_LONG, CR_4_5);
    checkLongFrames<LR2021Interface>(kLr2021, 5, CR_4_5_LONG, CR_4_5);
    checkLongFrames<SX1280Interface>(kSx1280, 5, CR_4_5_LONG, CR_4_5);
    checkLongFrames<LR1121Interface>(kLr1121, 8, CR_4_8_LONG, CR_4_8);
    checkLongFrames<LR2021Interface>(kLr2021, 8, CR_4_8_LONG, CR_4_8);
    checkLongFrames<SX1280Interface>(kSx1280, 8, CR_4_8_LONG, CR_4_8);
}

// The chip refuses the switch, so that frame is dropped and the chip still has long interleaving. The next long frame must
// try again rather than trust that it was done.
static void test_a_refused_switch_is_tried_again_for_the_next_long_frame()
{
    RecordingHal &hal = freshHal();
    auto &iface = startedInterface<LR1121Interface>(kLr1121, hal, 5);
    static bool refuse;
    refuse = true;
    hal.rejectUnless(
        kLr1121.setModulation, [](const std::vector<uint8_t> &) { return !refuse; }, RADIOLIB_LRXXXX_STAT_1_CMD_PERR);
    TEST_ASSERT_NOT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.launchTransmit(255));
    refuse = false;
    hal.transactions.clear();
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.launchTransmit(255));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, hal.count(kLr1121.setModulation), "sent without switching");
    TEST_ASSERT_EQUAL_UINT8(CR_4_5, lastCodingRate(kLr1121, hal));
}

// The same on the way back: the frame after the dropped one must ask for long interleaving again, not go out without it.
static void test_a_refused_switch_back_is_tried_again_for_the_next_frame()
{
    RecordingHal &hal = freshHal();
    auto &iface = startedInterface<LR1121Interface>(kLr1121, hal, 5);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.launchTransmit(255));
    static bool refuse;
    refuse = true;
    hal.rejectUnless(
        kLr1121.setModulation, [](const std::vector<uint8_t> &) { return !refuse; }, RADIOLIB_LRXXXX_STAT_1_CMD_PERR);
    TEST_ASSERT_NOT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.launchTransmit(16));
    refuse = false;
    hal.transactions.clear();
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.launchTransmit(16));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, hal.count(kLr1121.setModulation), "sent without switching");
    TEST_ASSERT_EQUAL_UINT8(CR_4_5_LONG, lastCodingRate(kLr1121, hal));
}

// An error from the setter itself leaves the chip's state unknown. Here the chip says it is not in LoRa mode.
static void test_an_error_from_the_switch_makes_the_next_frame_set_it()
{
    RecordingHal &hal = freshHal();
    auto &iface = startedInterface<LR1121Interface>(kLr1121, hal, 5);
    const auto packetType = [&hal](uint8_t type) {
        hal.replies.clear();
        hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, type}, 1);
    };
    packetType(RADIOLIB_LR11X0_PACKET_TYPE_GFSK);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_WRONG_MODEM, iface.launchTransmit(255));
    packetType(RADIOLIB_LR11X0_PACKET_TYPE_LORA);
    hal.transactions.clear();
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.launchTransmit(16));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, hal.count(kLr1121.setModulation), "trusted the state from before the error");
    TEST_ASSERT_EQUAL_UINT8(CR_4_5_LONG, lastCodingRate(kLr1121, hal));
}

static void runLongInterleavingTests()
{
    RUN_TEST(test_long_interleaving_is_on_after_init);
    RUN_TEST(test_long_interleaving_stays_off_at_4_7);
    RUN_TEST(test_long_interleaving_survives_an_lr2021_band_hop);
    RUN_TEST(test_frames_over_253_bytes_go_without_long_interleaving);
    RUN_TEST(test_a_refused_switch_is_tried_again_for_the_next_long_frame);
    RUN_TEST(test_a_refused_switch_back_is_tried_again_for_the_next_frame);
    RUN_TEST(test_an_error_from_the_switch_makes_the_next_frame_set_it);
}
