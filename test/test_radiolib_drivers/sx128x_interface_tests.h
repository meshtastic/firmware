#pragma once

// SX128xInterface in src/mesh/SX128xInterface.cpp: a transmit power below the SX128x minimum of -18 dBm is raised to it.
// See InterfaceFixture.h for the regression.

#include "InterfaceFixture.h"
#include "RecordingHal.h"
#include "TestUtil.h"
#include "mesh/SX1280Interface.h"

static const std::vector<uint8_t> SX128X_READ_VERSION = {
    RADIOLIB_SX128X_CMD_READ_REGISTER, RADIOLIB_SX128X_REG_VERSION_STRING >> 8, RADIOLIB_SX128X_REG_VERSION_STRING & 0xFF};

// One interface for the whole suite, never destroyed: see lr20x0Interface().
static SX1280Interface &sx128xInterface(RecordingHal &hal)
{
    static RecordingLockingHal lockingHal(hal);
    static SX1280Interface *iface = new SX1280Interface(&lockingHal, 1, 7, RADIOLIB_NC, RADIOLIB_NC);
    hal.reply({RADIOLIB_SX128X_CMD_GET_PACKET_TYPE}, RADIOLIB_SX128X_PACKET_TYPE_LORA);
    hal.reply(SX128X_READ_VERSION, 0x00, {0x04, 0x04, 0x04, 0x04, 'S', 'X', '1', '2', '8', '0'});
    return *iface;
}

// SetTxParams carries dBm + 18.
static void assertSx128xTxPower(const RecordingHal &hal, int8_t dbm)
{
    const auto *tx = hal.last({RADIOLIB_SX128X_CMD_SET_TX_PARAMS});
    TEST_ASSERT_NOT_NULL_MESSAGE(tx, "no SetTxParams: RadioLib refused the power");
    TEST_ASSERT_EQUAL_INT(dbm, (int)(*tx)[1] - 18);
}

static void test_sx128x_init_raises_a_low_power_to_the_minimum()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, -128);
    RecordingHal &hal = freshHal();
    auto &iface = sx128xInterface(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertSx128xTxPower(hal, -18);
}

static void test_sx128x_reconfigure_raises_a_low_power_without_a_reinit()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, 5);
    RecordingHal &hal = freshHal();
    auto &iface = sx128xInterface(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    config.lora.tx_power = -128;
    TEST_ASSERT_TRUE(iface.reconfigure());
    assertSx128xTxPower(hal, -18);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count(SX128X_READ_VERSION), "went through begin()");
}

static void test_sx128x_a_power_in_range_is_unchanged()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_LORA_24, -17);
    RecordingHal &hal = freshHal();
    auto &iface = sx128xInterface(hal);
    TEST_ASSERT_TRUE(iface.init());
    assertSx128xTxPower(hal, -17);
}

static void runSx128xInterfaceTests()
{
    RUN_TEST(test_sx128x_init_raises_a_low_power_to_the_minimum);
    RUN_TEST(test_sx128x_reconfigure_raises_a_low_power_without_a_reinit);
    RUN_TEST(test_sx128x_a_power_in_range_is_unchanged);
}
