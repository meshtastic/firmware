#pragma once

// SX126x (SX1262): the calls SX126xInterface makes, minus begin().

#include "RecordingHal.h"
#include "Sx12xxModel.h"
#include "TestUtil.h"
#include "lr20x0_interface_tests.h" // RecordingLockingHal
#include "mesh/SX1262Interface.h"

// The LoRa setters ask the chip for its packet type first. 0x01 is LoRa, and as a status byte it
// matches no SX126x error code, so the whole reply can be 0x01.
static void sx126xAnswerLora(RecordingHal &hal)
{
    hal.reply({RADIOLIB_SX126X_CMD_GET_PACKET_TYPE}, RADIOLIB_SX126X_PACKET_TYPE_LORA);
}

// Exposes RadioLib's own status parser, which is protected in SX126x.
struct TestSX1262 : public SX1262 {
    using SX1262::SX1262;
    static int16_t parseStatus(uint8_t in) { return SPIparseStatus(in); }
};

// SX126x sets its SPI framing in begin() (modSetup()), not its constructor, and begin() cannot run
// without a chip. This is the same framing, as of RadioLib 7.8.0.
static void sx126xFraming(Module &mod)
{
    mod.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_ADDR] = Module::BITS_16;
    mod.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_CMD] = Module::BITS_8;
    mod.spiConfig.widths[RADIOLIB_MODULE_SPI_WIDTH_STATUS] = Module::BITS_8;
    mod.spiConfig.statusPos = 1;
    mod.spiConfig.cmds[RADIOLIB_MODULE_SPI_COMMAND_READ] = RADIOLIB_SX126X_CMD_READ_REGISTER;
    mod.spiConfig.cmds[RADIOLIB_MODULE_SPI_COMMAND_WRITE] = RADIOLIB_SX126X_CMD_WRITE_REGISTER;
    mod.spiConfig.cmds[RADIOLIB_MODULE_SPI_COMMAND_NOP] = RADIOLIB_SX126X_CMD_NOP;
    mod.spiConfig.cmds[RADIOLIB_MODULE_SPI_COMMAND_STATUS] = RADIOLIB_SX126X_CMD_GET_STATUS;
    mod.spiConfig.stream = true;
    mod.spiConfig.parseStatusCb = TestSX1262::parseStatus;
}

#define SX126X_RADIO(hal)                                                                                                        \
    RecordingHal &hal = freshHal();                                                                                              \
    sx126xAnswerLora(hal);                                                                                                       \
    Module mod(&hal, 1, RADIOLIB_NC, RADIOLIB_NC, 2);                                                                            \
    TestSX1262 radio(&mod);                                                                                                      \
    sx126xFraming(mod)

static void test_sx126x_setFrequency_sends_the_frf_word()
{
    SX126X_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setFrequency(915.0));
    // frf = 915 MHz * 2^25 / 32 MHz = 0x39300000
    const auto *t = hal.first({RADIOLIB_SX126X_CMD_SET_RF_FREQUENCY});
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQUAL_UINT32(5, t->size());
    const uint8_t frf[] = {0x39, 0x30, 0x00, 0x00};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(frf, t->data() + 1, 4);
}

static void test_sx126x_lora_modulation_setters_send_modulation_params()
{
    SX126X_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setSpreadingFactor(9));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setBandwidth(250.0));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setCodingRate(5));
    TEST_ASSERT_EQUAL_UINT32(3, hal.count({RADIOLIB_SX126X_CMD_SET_MODULATION_PARAMS}));
}

static void test_sx126x_packet_setters_send_packet_params()
{
    SX126X_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setPreambleLength(16));
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setCRC(2));
    TEST_ASSERT_EQUAL_UINT32(2, hal.count({RADIOLIB_SX126X_CMD_SET_PACKET_PARAMS}));
}

static void test_sx126x_setSyncWord_writes_a_register()
{
    SX126X_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setSyncWord(0x2B));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count({RADIOLIB_SX126X_CMD_WRITE_REGISTER}));
}

static void test_sx126x_setOutputPower_sends_pa_config_and_tx_params()
{
    SX126X_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(22));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count({RADIOLIB_SX126X_CMD_SET_PA_CONFIG}));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count({RADIOLIB_SX126X_CMD_SET_TX_PARAMS}));
}

static void test_sx126x_mode_commands_reach_the_chip()
{
    SX126X_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.standby());
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.startReceive());
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.sleep());
    // startReceive() stages RX through standby() as well, so the explicit call makes two.
    TEST_ASSERT_EQUAL_UINT32(2, hal.count({RADIOLIB_SX126X_CMD_SET_STANDBY}));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count({RADIOLIB_SX126X_CMD_SET_RX}));
    TEST_ASSERT_EQUAL_UINT32(1, hal.count({RADIOLIB_SX126X_CMD_SET_SLEEP}));
}

class TestSx1262Interface : public SX1262Interface
{
  public:
    explicit TestSx1262Interface(RecordingLockingHal *hal) : SX1262Interface(hal, 1, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC)
    {
        sx126xFraming(module);
    }
    using SX1262Interface::fastModemConfigLost;
    using SX1262Interface::isChannelActive;
    using SX1262Interface::startReceive;
    SX126x &chipDriver() { return SX126xInterface::lora; }
};

// Never destroyed, for the reasons given at lr20x0Interface().
static TestSx1262Interface &sx1262Interface(RecordingHal &hal)
{
    static RecordingLockingHal lockingHal(hal);
    static TestSx1262Interface *iface = [] {
        config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
        initRegion();
        return new TestSx1262Interface(&lockingHal);
    }();
    return *iface;
}

// SX126xInterface's own chip setup in src/mesh/SX126xInterface.cpp, run against a chip that remembers what it is told:
// reconfigure() on each GFSK preset, and back to LoRa. A wrong value here is a radio that hears nobody.
static Sx12xxModel &sx126xModel(RecordingHal &hal)
{
    static Sx12xxModel model({RADIOLIB_SX126X_CMD_GET_PACKET_TYPE, RADIOLIB_SX126X_CMD_READ_REGISTER,
                              RADIOLIB_SX126X_CMD_WRITE_REGISTER, RADIOLIB_SX126X_CMD_GET_RSSI_INST,
                              RADIOLIB_SX126X_CMD_GET_IRQ_STATUS, RADIOLIB_SX126X_REG_VERSION_STRING, "SX1261 V2D 2D02"});
    model.attach(hal);
    return model;
}

static void sx126xUsePreset(TestSx1262Interface &iface, meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = preset;
    config.lora.tx_power = 10;
    initRegion();
    TEST_ASSERT_TRUE(iface.reconfigure());
    TEST_ASSERT_EQUAL_MESSAGE(preset, config.lora.modem_preset, "preset was replaced");
}

static void assertSx126xGfskFrame(const RecordingHal &hal, Sx12xxModel &chip)
{
    TEST_ASSERT_EQUAL_UINT8(RADIOLIB_SX126X_PACKET_TYPE_GFSK, chip.packetType);
    TEST_ASSERT_TRUE(chip.read(RADIOLIB_SX126X_REG_SYNC_WORD_0, 4) == std::vector<uint8_t>({0x2D, 0x4B, 0xD4, 0x93}));
    // 32-bit preamble, 16-bit detector, 32-bit sync word, no address filter, variable length up to 255, CRC, whitening
    assertLastSent(hal, {RADIOLIB_SX126X_CMD_SET_PACKET_PARAMS, 0x00, 32, RADIOLIB_SX126X_GFSK_PREAMBLE_DETECT_16, 32, 0x00,
                         RADIOLIB_SX126X_GFSK_PACKET_VARIABLE, 0xFF, RADIOLIB_SX126X_GFSK_CRC_2_BYTE_INV,
                         RADIOLIB_SX126X_GFSK_WHITENING_ON});
    TEST_ASSERT_EQUAL_HEX8(0x38, chip.read(RADIOLIB_SX126X_REG_OCP_CONFIGURATION, 1)[0]); // 140 mA; beginFSK() sets 60
    // Flags on: RX done, sync word, header, header error, CRC error, timeout, and not the preamble, which noise sets off.
    // On the interrupt pin: RX done.
    assertLastSent(hal, {RADIOLIB_SX126X_CMD_SET_DIO_IRQ_PARAMS, 0x02, 0x7A, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00});
}

static void test_sx126x_interface_sets_the_chip_up_for_each_gfsk_preset()
{
    const struct {
        meshtastic_Config_LoRaConfig_ModemPreset preset;
        std::vector<uint8_t> modulation; // bit rate (32 * 32 MHz / b/s), shaping, receiver filter, deviation (Hz * 2^25 / 32 MHz)
    } cases[] = {
        {meshtastic_Config_LoRaConfig_ModemPreset_GFSK_TURBO, {0x8B, 0x00, 0x1A, 0xAA, 0x09, 0x0A, 0x00, 0x99, 0x99}},
        {meshtastic_Config_LoRaConfig_ModemPreset_GFSK_FAST, {0x8B, 0x00, 0x28, 0x00, 0x09, 0x0A, 0x00, 0xCC, 0xCC}},
        {meshtastic_Config_LoRaConfig_ModemPreset_GFSK_MEDIUM, {0x8B, 0x00, 0x50, 0x00, 0x09, 0x0B, 0x00, 0x66, 0x66}},
        {meshtastic_Config_LoRaConfig_ModemPreset_GFSK_LONG, {0x8B, 0x00, 0xA0, 0x00, 0x09, 0x0C, 0x00, 0x33, 0x33}},
    };
    const meshtastic_Config_LoRaConfig saved = config.lora;
    for (const auto &c : cases) {
        RecordingHal &hal = freshHal();
        auto &iface = sx1262Interface(hal);
        auto &chip = sx126xModel(hal);
        sx126xUsePreset(iface, c.preset);
        assertLastSent(hal, c.modulation);
        assertSx126xGfskFrame(hal, chip);
        TEST_ASSERT_FALSE_MESSAGE(iface.fastModemConfigLost(), "a chip just set up must pass the lost-settings check");
        TEST_ASSERT_NOT_NULL(hal.last({RADIOLIB_SX126X_CMD_SET_RX}));
    }
    config.lora = saved;
    initRegion();
}

static void test_sx126x_interface_goes_from_lora_to_gfsk_and_back()
{
    const meshtastic_Config_LoRaConfig saved = config.lora;
    RecordingHal &hal = freshHal();
    auto &iface = sx1262Interface(hal);
    auto &chip = sx126xModel(hal);
    sx126xUsePreset(iface, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    TEST_ASSERT_EQUAL_UINT8(RADIOLIB_SX126X_PACKET_TYPE_LORA, chip.packetType);
    const auto loraSync = chip.read(RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB, 2);
    const std::vector<uint8_t> loraModulation = *hal.last({RADIOLIB_SX126X_CMD_SET_MODULATION_PARAMS});
    const std::vector<uint8_t> loraPacket = *hal.last({RADIOLIB_SX126X_CMD_SET_PACKET_PARAMS});

    sx126xUsePreset(iface, meshtastic_Config_LoRaConfig_ModemPreset_GFSK_FAST);
    assertSx126xGfskFrame(hal, chip);

    sx126xUsePreset(iface, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    TEST_ASSERT_EQUAL_UINT8(RADIOLIB_SX126X_PACKET_TYPE_LORA, chip.packetType);
    TEST_ASSERT_TRUE(loraSync == chip.read(RADIOLIB_SX126X_REG_LORA_SYNC_WORD_MSB, 2));
    assertLastSent(hal, loraModulation);
    assertLastSent(hal, loraPacket);
    config.lora = saved;
    initRegion();
}

// RadioLib puts its own 32-bit detector back at every TX and RX staging, so what counts is the setting each time RX starts.
static void test_sx126x_interface_gfsk_listens_with_a_16_bit_detector_after_a_send()
{
    const meshtastic_Config_LoRaConfig saved = config.lora;
    RecordingHal &hal = freshHal();
    auto &iface = sx1262Interface(hal);
    auto &chip = sx126xModel(hal);
    sx126xUsePreset(iface, meshtastic_Config_LoRaConfig_ModemPreset_GFSK_FAST);
    uint8_t payload[20] = {};
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.chipDriver().startTransmit(payload, sizeof(payload)));
    iface.startReceive();
    assertSx126xGfskFrame(hal, chip);

    uint8_t detector = 0;
    int rxStarts = 0;
    for (const auto &t : hal.transactions) {
        if (t[0] == RADIOLIB_SX126X_CMD_SET_PACKET_PARAMS)
            detector = t[3];
        if (t[0] == RADIOLIB_SX126X_CMD_SET_RX) {
            TEST_ASSERT_EQUAL_HEX8(RADIOLIB_SX126X_GFSK_PREAMBLE_DETECT_16, detector);
            rxStarts++;
        }
    }
    TEST_ASSERT_GREATER_OR_EQUAL(2, rxStarts); // after setup, and after the send
    config.lora = saved;
    initRegion();
}

// The send check, real driver and real caller: a quiet channel is free, a strong signal is not, and a chip that silently
// reset is set up again before anything is sent on its defaults.
static void test_sx126x_interface_gfsk_send_check_finds_a_reset_chip()
{
    const meshtastic_Config_LoRaConfig saved = config.lora;
    RecordingHal &hal = freshHal();
    auto &iface = sx1262Interface(hal);
    auto &chip = sx126xModel(hal);
    sx126xUsePreset(iface, meshtastic_Config_LoRaConfig_ModemPreset_GFSK_FAST);
    TEST_ASSERT_FALSE(iface.isChannelActive());
    TEST_ASSERT_EQUAL_UINT32(0, hal.count({RADIOLIB_SX126X_CMD_SET_CAD})); // LoRa only
    chip.rssiRaw = 100;                                                    // -50 dBm
    TEST_ASSERT_TRUE(iface.isChannelActive());
    chip.rssiRaw = 240;

    chip.reset();
    TEST_ASSERT_TRUE(iface.fastModemConfigLost());
    hal.transactions.clear();
    TEST_ASSERT_TRUE_MESSAGE(iface.isChannelActive(), "a chip on its defaults was reported ready to send");
    assertSx126xGfskFrame(hal, chip);
    TEST_ASSERT_FALSE(iface.isChannelActive());
    config.lora = saved;
    initRegion();
}

// What the check reads back from the chip's sync word registers: ours, the datasheet's reset value, or a dead data line.
static void test_sx126x_fastModemConfigLost_reads_the_sync_word_back()
{
    const struct {
        std::vector<uint8_t> sync;
        bool lost;
    } cases[] = {{{0x2D, 0x4B, 0xD4, 0x93}, false},
                 {{0x97, 0x23, 0x52, 0x25}, true},
                 {{0x00, 0x00, 0x00, 0x00}, true},
                 {{0xFF, 0xFF, 0xFF, 0xFF}, true}};
    const meshtastic_Config_LoRaConfig saved = config.lora;
    {
        RecordingHal &hal = freshHal();
        auto &iface = sx1262Interface(hal);
        sx126xModel(hal);
        sx126xUsePreset(iface, meshtastic_Config_LoRaConfig_ModemPreset_GFSK_FAST); // without a finished setup it is always lost
    }
    for (const auto &c : cases) {
        RecordingHal &hal = freshHal();
        auto &iface = sx1262Interface(hal);
        std::vector<uint8_t> answer = {0x04, 0x04, 0x04, 0x04}; // opcode, address, status
        answer.insert(answer.end(), c.sync.begin(), c.sync.end());
        hal.reply({RADIOLIB_SX126X_CMD_READ_REGISTER, 0x06, 0xC0}, 0x04, answer);
        TEST_ASSERT_EQUAL(c.lost, iface.fastModemConfigLost());
        TEST_ASSERT_EQUAL_UINT32(c.lost ? 2 : 1, hal.transactions.size()); // a bad read is repeated before it counts
    }
    config.lora = saved;
    initRegion();
}

// The sync word goes in before the rest of the frame settings, so finding it does not show that they followed.
static void test_sx126x_interface_half_done_gfsk_setup_counts_as_lost()
{
    const meshtastic_Config_LoRaConfig saved = config.lora;
    RecordingHal &hal = freshHal();
    auto &iface = sx1262Interface(hal);
    auto &chip = sx126xModel(hal);
    sx126xUsePreset(iface, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
    chip.refuse = [](const uint8_t *out, size_t len) { // the settings that turn whitening on
        return out[0] == RADIOLIB_SX126X_CMD_SET_PACKET_PARAMS && len == 10 && out[9] == RADIOLIB_SX126X_GFSK_WHITENING_ON;
    };
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_GFSK_FAST;
    TEST_ASSERT_FALSE(iface.reconfigure());
    TEST_ASSERT_TRUE(chip.read(RADIOLIB_SX126X_REG_SYNC_WORD_0, 4) == std::vector<uint8_t>({0x2D, 0x4B, 0xD4, 0x93}));
    TEST_ASSERT_TRUE(iface.fastModemConfigLost());

    chip.refuse = nullptr;
    TEST_ASSERT_TRUE(iface.reconfigure());
    TEST_ASSERT_FALSE(iface.fastModemConfigLost());
    config.lora = saved;
    initRegion();
}

// Carrier sense listens in RX, but a send has to be set up from standby.
static void test_sx126x_interface_gfsk_sends_from_standby()
{
    const meshtastic_Config_LoRaConfig saved = config.lora;
    RecordingHal &hal = freshHal();
    auto &iface = sx1262Interface(hal);
    auto &chip = sx126xModel(hal);
    sx126xUsePreset(iface, meshtastic_Config_LoRaConfig_ModemPreset_GFSK_FAST);
    TEST_ASSERT_TRUE(chip.receiving);
    chip.commandsInRx = 0;
    TEST_ASSERT_FALSE(iface.isChannelActive());
    uint8_t payload[20] = {};
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, iface.chipDriver().startTransmit(payload, sizeof(payload)));
    TEST_ASSERT_EQUAL_INT(0, chip.commandsInRx);
    iface.startReceive();
    config.lora = saved;
    initRegion();
}

// Grows here - each needs replies scripted per opcode, not just a status byte:
//   begin(): version string check (SX126X_REG_VERSION_STRING)
//   readData() / getPacketLength(): a chip-reported length longer than the caller's buffer
//   getRSSI() / getSNR() / getPacketStatus(): decoding of known reply bytes
//   scanChannel(): the CAD parameters sent, per the part's symNum encoding
//   startReceiveDutyCycleAuto(): the RX and sleep periods derived from preamble length

static void runSx126xTests()
{
    RUN_TEST(test_sx126x_setFrequency_sends_the_frf_word);
    RUN_TEST(test_sx126x_fastModemConfigLost_reads_the_sync_word_back);
    RUN_TEST(test_sx126x_lora_modulation_setters_send_modulation_params);
    RUN_TEST(test_sx126x_packet_setters_send_packet_params);
    RUN_TEST(test_sx126x_setSyncWord_writes_a_register);
    RUN_TEST(test_sx126x_setOutputPower_sends_pa_config_and_tx_params);
    RUN_TEST(test_sx126x_mode_commands_reach_the_chip);
    RUN_TEST(test_sx126x_interface_sets_the_chip_up_for_each_gfsk_preset);
    RUN_TEST(test_sx126x_interface_goes_from_lora_to_gfsk_and_back);
    RUN_TEST(test_sx126x_interface_gfsk_listens_with_a_16_bit_detector_after_a_send);
    RUN_TEST(test_sx126x_interface_gfsk_send_check_finds_a_reset_chip);
    RUN_TEST(test_sx126x_interface_half_done_gfsk_setup_counts_as_lost);
    RUN_TEST(test_sx126x_interface_gfsk_sends_from_standby);
}
