// Unit tests for the SY6970 helpers in src/power/SY6970.h - sy6970ChargeStateIsActive(),
// sy6970ChargeStateFromRegister() and sy6970BatteryVoltageMv() - which src/Power.cpp uses on the
// T-Deck Max path of LipoCharger::isCharging() and LipoCharger::getBattVoltage().
//
// Two vendor-driver behaviors are wrong for this board and must not come back:
//
// 1. XPowersLib's SY6970 isCharging() is `chargeStatus() != CHARGE_STATE_NO_CHARGE`, which is true
//    for CHARGE_STATE_DONE and for UNKNOWN (its read-failure state). Charge termination therefore
//    renders as an active charging bolt on a full pack. Only the pre-charge and fast-charge phases
//    mean current is flowing into the battery; DONE, NO_CHARGE, UNKNOWN and a failed read are all
//    "not charging".
//
// 2. The vendor getBattVoltage() masks REG0E with 0x7F *before* checking the read result, so a
//    failed I2C read (-1) becomes 0x7F and reports 4844 mV - a healthy-looking pack instead of
//    "no reading". The conversion itself (0x7F mask, 20 mV steps above a 2304 mV base, zero code
//    stays zero) is correct and is pinned here so the read-failure fix cannot drift it.
#include "Arduino.h"
#include "TestUtil.h"
#include "power/SY6970.h"
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

// REG0B[4:3] encodes the charge phase. These are that wire encoding, not the helper's enum members,
// so a reordering of the enum cannot make the tests agree with the code by accident.
static constexpr uint8_t kRegNoCharge = 0b000;
static constexpr uint8_t kRegPreCharge = 0b001;
static constexpr uint8_t kRegFastCharge = 0b010;
static constexpr uint8_t kRegDone = 0b011;

// 0x7F is the full-scale register code: 127 * 20 + 2304.
static constexpr uint16_t kFullScaleMv = 4844;

void test_an_active_charge_phase_counts_as_charging(void)
{
    TEST_ASSERT_TRUE_MESSAGE(sy6970ChargeStateIsActive(kRegPreCharge), "pre-charge is current into the battery");
    TEST_ASSERT_TRUE_MESSAGE(sy6970ChargeStateIsActive(kRegFastCharge), "fast charge is current into the battery");
}

void test_charge_done_is_not_charging(void)
{
    TEST_ASSERT_FALSE_MESSAGE(sy6970ChargeStateIsActive(kRegDone), "termination must not render as an active charging bolt");
}

void test_no_charge_is_not_charging(void)
{
    TEST_ASSERT_FALSE(sy6970ChargeStateIsActive(kRegNoCharge));
}

void test_unknown_charge_state_is_not_charging(void)
{
    TEST_ASSERT_FALSE(sy6970ChargeStateIsActive(SY6970_CHARGE_STATE_UNKNOWN));
}

void test_a_failed_register_read_decodes_as_unknown(void)
{
    TEST_ASSERT_EQUAL_UINT8(SY6970_CHARGE_STATE_UNKNOWN, sy6970ChargeStateFromRegister(-1));
    TEST_ASSERT_FALSE_MESSAGE(sy6970ChargeStateIsActive(sy6970ChargeStateFromRegister(-1)),
                              "a failed read is not evidence of charging");
}

void test_charge_phase_is_decoded_from_bits_4_3_only(void)
{
    // Low and high bits outside 4:3 must not shift the verdict; each value carries distractors.
    TEST_ASSERT_EQUAL_UINT8(SY6970_CHARGE_STATE_DONE, sy6970ChargeStateFromRegister(0x1B));
    TEST_ASSERT_EQUAL_UINT8(SY6970_CHARGE_STATE_FAST_CHARGE, sy6970ChargeStateFromRegister(0x17));
    TEST_ASSERT_EQUAL_UINT8(SY6970_CHARGE_STATE_PRE_CHARGE, sy6970ChargeStateFromRegister(0x0F));
    TEST_ASSERT_EQUAL_UINT8(SY6970_CHARGE_STATE_NO_CHARGE, sy6970ChargeStateFromRegister(0x04));
}

void test_a_zero_voltage_code_stays_zero(void)
{
    TEST_ASSERT_EQUAL_UINT16(0, sy6970BatteryVoltageMv(0));
}

void test_one_step_above_the_base_voltage(void)
{
    TEST_ASSERT_EQUAL_UINT16(2324, sy6970BatteryVoltageMv(1));
}

void test_full_scale_code_uses_the_20mv_step(void)
{
    TEST_ASSERT_EQUAL_UINT16(kFullScaleMv, sy6970BatteryVoltageMv(0x7F));
}

void test_the_conversion_masks_the_upper_bit(void)
{
    TEST_ASSERT_EQUAL_UINT16(2324, sy6970BatteryVoltageMv(0x81));
    TEST_ASSERT_EQUAL_UINT16(0, sy6970BatteryVoltageMv(0x80));
}

void test_a_failed_register_read_is_not_a_voltage(void)
{
    // The vendor conversion turns -1 into 0x7F and reports 4844 mV; a failed read must not read as
    // a healthy pack.
    TEST_ASSERT_EQUAL_UINT16(0, sy6970BatteryVoltageMv(-1));
    TEST_ASSERT_EQUAL_UINT16(0, sy6970BatteryVoltageMv(-2));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_an_active_charge_phase_counts_as_charging);
    RUN_TEST(test_charge_done_is_not_charging);
    RUN_TEST(test_no_charge_is_not_charging);
    RUN_TEST(test_unknown_charge_state_is_not_charging);
    RUN_TEST(test_a_failed_register_read_decodes_as_unknown);
    RUN_TEST(test_charge_phase_is_decoded_from_bits_4_3_only);
    RUN_TEST(test_a_zero_voltage_code_stays_zero);
    RUN_TEST(test_one_step_above_the_base_voltage);
    RUN_TEST(test_full_scale_code_uses_the_20mv_step);
    RUN_TEST(test_the_conversion_masks_the_upper_bit);
    RUN_TEST(test_a_failed_register_read_is_not_a_voltage);
    exit(UNITY_END());
}

void loop() {}
