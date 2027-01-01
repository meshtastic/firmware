#pragma once

// RF95Interface in src/mesh/RF95Interface.cpp, and its limits in src/mesh/RF95Power.h: a transmit power below the SX127x
// minimum is raised to it. See InterfaceFixture.h for the regression.
//
// A started radio is not enough here. Below 2 dBm RadioLib leaves PA_BOOST for the RFO pin without an error, which a
// PA_BOOST board has not connected to its antenna. And it accepts -4 dBm on RFO but encodes it as +15 dBm, so the tests
// read RegPaConfig.

#include "InterfaceFixture.h"
#include "RecordingHal.h"
#include "TestUtil.h"
#include "mesh/RF95Interface.h"
#include "mesh/RF95Power.h"
#include "sx127x_tests.h"

static constexpr uint8_t RF95_PA_BOOST_2DBM = 0xF0; // bit 7 selects PA_BOOST, the low nibble is dBm - 2

// One interface for the whole suite, never destroyed: see lr20x0Interface().
static RF95Interface &rf95Interface(RecordingHal &hal)
{
    static RecordingLockingHal lockingHal(hal);
    static RF95Interface *iface = new RF95Interface(&lockingHal, 1, 7, RADIOLIB_NC, RADIOLIB_NC);
    hal.registerEcho = true;
    hal.registers[RADIOLIB_SX127X_REG_VERSION] = 0x12;
    return *iface;
}

static uint8_t rf95PaConfigAfterInit(int8_t txPower)
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_US, txPower);
    RecordingHal &hal = freshHal();
    auto &iface = rf95Interface(hal);
    TEST_ASSERT_TRUE(iface.init());
    return hal.registers[RADIOLIB_SX127X_REG_PA_CONFIG];
}

static void test_rf95_init_raises_a_low_power_to_the_minimum()
{
    TEST_ASSERT_EQUAL_HEX8(RF95_PA_BOOST_2DBM, rf95PaConfigAfterInit(-128));
}

static void test_rf95_init_keeps_1_dbm_on_pa_boost()
{
    TEST_ASSERT_EQUAL_HEX8(RF95_PA_BOOST_2DBM, rf95PaConfigAfterInit(1));
}

static void test_rf95_powers_in_range_are_unchanged()
{
    TEST_ASSERT_EQUAL_HEX8(0xF8, rf95PaConfigAfterInit(10));
    TEST_ASSERT_EQUAL_HEX8(0xFF, rf95PaConfigAfterInit(17));
    TEST_ASSERT_EQUAL_HEX8(0xFF, rf95PaConfigAfterInit(19)); // RadioLib refuses 18 and 19
}

// PA gain takes an ordinary request below the minimum: 5 dBm less 10 dB is -5.
static void test_rf95_init_with_pa_gain_raises_the_drive_to_the_minimum()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_US, 5);
    portduino_config.tx_gain_lora[0] = 10;
    RecordingHal &hal = freshHal();
    auto &iface = rf95Interface(hal);
    TEST_ASSERT_TRUE(iface.init());
    TEST_ASSERT_EQUAL_HEX8(RF95_PA_BOOST_2DBM, hal.registers[RADIOLIB_SX127X_REG_PA_CONFIG]);
}

static void test_rf95_reconfigure_raises_a_low_power_without_a_reinit()
{
    useLoraConfig(meshtastic_Config_LoRaConfig_RegionCode_US, 10);
    RecordingHal &hal = freshHal();
    auto &iface = rf95Interface(hal);
    TEST_ASSERT_TRUE(iface.init());
    hal.transactions.clear();
    config.lora.tx_power = -128;
    TEST_ASSERT_TRUE(iface.reconfigure());
    TEST_ASSERT_EQUAL_HEX8(RF95_PA_BOOST_2DBM, hal.registers[RADIOLIB_SX127X_REG_PA_CONFIG]);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, hal.count({RADIOLIB_SX127X_REG_VERSION}), "went through begin()");
}

// USE_RF95_RFO boards are not built natively, so their minimum is checked against RadioLib directly.
static void test_rf95_minimum_is_the_least_power_on_either_output()
{
    SX127X_RADIO(hal);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(rf95MinPower(false), false));
    TEST_ASSERT_EQUAL_HEX8(RF95_PA_BOOST_2DBM, hal.registers[RADIOLIB_SX127X_REG_PA_CONFIG]);
    TEST_ASSERT_EQUAL_INT16(RADIOLIB_ERR_NONE, radio.setOutputPower(rf95MinPower(true), true));
    // Bits 6-4 MaxPower 2 and bits 3-0 OutputPower 0, the lowest RadioLib encodes. 0x7F would be +15 dBm.
    TEST_ASSERT_EQUAL_HEX8(0x20, hal.registers[RADIOLIB_SX127X_REG_PA_CONFIG]);
}

static void runRf95InterfaceTests()
{
    RUN_TEST(test_rf95_init_raises_a_low_power_to_the_minimum);
    RUN_TEST(test_rf95_init_keeps_1_dbm_on_pa_boost);
    RUN_TEST(test_rf95_powers_in_range_are_unchanged);
    RUN_TEST(test_rf95_init_with_pa_gain_raises_the_drive_to_the_minimum);
    RUN_TEST(test_rf95_reconfigure_raises_a_low_power_without_a_reinit);
    RUN_TEST(test_rf95_minimum_is_the_least_power_on_either_output);
}
