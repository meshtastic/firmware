#pragma once

// LR11x0Interface in src/mesh/LR11x0Interface.cpp: a transmit power below the minimum of the PA in use is raised to it.
//
// RadioLib refuses a lower one (-13, INVALID_OUTPUT_POWER). init() went on without having set any power, and the next
// reconfigure() took the error for a chip that had lost its state, failed the re-init the same way, and returned without
// restarting RX. limitPower() recomputes the power on each path to the chip, so each is tested: begin() in init(),
// setOutputPower() in reconfigure(), and begin() in the re-init.

#include "RecordingHal.h"
#include "TestUtil.h"
#include "lr20x0_interface_tests.h" // RecordingLockingHal
#include "mesh/LR1121Interface.h"
#include "mesh/LR11x0Power.h"
#include "mesh/MeshRadio.h"
#include "mesh/NodeDB.h"
#include "platform/portduino/PortduinoGlue.h"
#include "support/MockMeshService.h"

static constexpr uint8_t LR11X0_PA_LOW_POWER = 0;
static constexpr uint8_t LR11X0_PA_HIGH_FREQUENCY = 2;

// Sets everything the power depends on, as a failed assertion skips any restore.
static void useLr11x0Config(meshtastic_Config_LoRaConfig_RegionCode region, int8_t txPower)
{
    static MockMeshService mockService; // init() observes it, so it outlives the interface
    service = &mockService;
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = region;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.tx_power = txPower;
    devicestate.owner.is_licensed = false;
    portduino_config.num_pa_points = 1;
    memset(portduino_config.tx_gain_lora, 0, sizeof(portduino_config.tx_gain_lora));
    initRegion();
}

// One interface for the whole suite, never destroyed: see lr20x0Interface().
static LR1121Interface &lr11x0Interface(RecordingHal &hal)
{
    static RecordingLockingHal lockingHal(hal);
    static LR1121Interface *iface = new LR1121Interface(&lockingHal, 1, 7, RADIOLIB_NC, RADIOLIB_NC);
    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_PACKET_TYPE), 0x04, {0x04, RADIOLIB_LR11X0_PACKET_TYPE_LORA}, 1);
    // Status, hardware, device, firmware major and minor
    hal.reply(op16(RADIOLIB_LR11X0_CMD_GET_VERSION), 0x04, {0x04, 0x22, RADIOLIB_LR11X0_DEVICE_LR1121, 0x01, 0x03}, 1);
    return *iface;
}

static void assertLr11x0TxPower(const RecordingHal &hal, int8_t dbm, uint8_t pa)
{
    const auto *tx = hal.last(op16(RADIOLIB_LR11X0_CMD_SET_TX_PARAMS));
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, "no SetTxParams: RadioLib refused the power");
    TEST_ASSERT_EQUAL_INT8(dbm, (int8_t)(*tx)[2]);
    const auto *paConfig = hal.last(op16(RADIOLIB_LR11X0_CMD_SET_PA_CONFIG));
    TEST_ASSERT_NOT_NULL(paConfig);
    TEST_ASSERT_EQUAL_UINT8(pa, (*paConfig)[2]);
}

static void test_lr11x0_minimum_power_follows_the_pa()
{
    TEST_ASSERT_EQUAL_INT8(-17, lr11x0MinPower(915.0f, false));
    TEST_ASSERT_EQUAL_INT8(-9, lr11x0MinPower(915.0f, true));
    TEST_ASSERT_EQUAL_INT8(-18, lr11x0MinPower(2450.0f, false));
    TEST_ASSERT_EQUAL_INT8(-18, lr11x0MinPower(2450.0f, true));
}

static void test_lr11x0_init_raises_a_low_power_to_the_minimum()
{
    useLr11x0Config(meshtastic_Config_LoRaConfig_RegionCode_US, -128);
    RecordingHal &hal = freshHal();
    auto &iface = lr11x0Interface(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertLr11x0TxPower(hal, -17, LR11X0_PA_LOW_POWER);
}

static void test_lr11x0_init_raises_a_low_power_to_the_minimum_on_2_4_ghz()
{
    useLr11x0Config(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, -128);
    RecordingHal &hal = freshHal();
    auto &iface = lr11x0Interface(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertLr11x0TxPower(hal, -18, LR11X0_PA_HIGH_FREQUENCY);
}

static void test_lr11x0_a_power_in_range_is_unchanged()
{
    useLr11x0Config(meshtastic_Config_LoRaConfig_RegionCode_US, -16);
    RecordingHal &hal = freshHal();
    auto &iface = lr11x0Interface(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertLr11x0TxPower(hal, -16, LR11X0_PA_LOW_POWER);
}

static void test_lr11x0_reconfigure_raises_a_low_power_without_a_reinit()
{
    useLr11x0Config(meshtastic_Config_LoRaConfig_RegionCode_US, 5);
    RecordingHal &hal = freshHal();
    auto &iface = lr11x0Interface(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    config.lora.tx_power = -128;
    TEST_ASSERT_TRUE_MESSAGE(iface.reconfigure(), "radio left down");
    assertLr11x0TxPower(hal, -17, LR11X0_PA_LOW_POWER);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR11X0_CMD_GET_VERSION)), "went through begin()");
}

// A setter the chip refuses once sends reconfigure() through reinitChip(), whose begin() needs the minimum too.
static void test_lr11x0_reinit_raises_a_low_power_to_the_minimum()
{
    useLr11x0Config(meshtastic_Config_LoRaConfig_RegionCode_US, 5);
    RecordingHal &hal = freshHal();
    auto &iface = lr11x0Interface(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    static bool refused;
    refused = false;
    hal.rejectUnless(
        op16(RADIOLIB_LR11X0_CMD_SET_MODULATION_PARAMS),
        [](const std::vector<uint8_t> &) {
            const bool accept = refused;
            refused = true;
            return accept;
        },
        RADIOLIB_LRXXXX_STAT_1_CMD_FAIL);
    config.lora.tx_power = -128;
    TEST_ASSERT_TRUE_MESSAGE(iface.reconfigure(), "radio left down");
    TEST_ASSERT_GREATER_THAN_UINT32_MESSAGE(0, hal.count(op16(RADIOLIB_LR11X0_CMD_GET_VERSION)), "no begin()");
    assertLr11x0TxPower(hal, -17, LR11X0_PA_LOW_POWER);
}

static void runLr11x0InterfaceTests()
{
    RUN_TEST(test_lr11x0_minimum_power_follows_the_pa);
    RUN_TEST(test_lr11x0_init_raises_a_low_power_to_the_minimum);
    RUN_TEST(test_lr11x0_init_raises_a_low_power_to_the_minimum_on_2_4_ghz);
    RUN_TEST(test_lr11x0_a_power_in_range_is_unchanged);
    RUN_TEST(test_lr11x0_reconfigure_raises_a_low_power_without_a_reinit);
    RUN_TEST(test_lr11x0_reinit_raises_a_low_power_to_the_minimum);
}
