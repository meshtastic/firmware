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
//
// The consumer side is pinned too: classifyBatterySample() and updateLowVoltageCounter() in
// src/Power.cpp are the decisions Power::readPowerStatus() makes from one battery sample. The
// regression guarded is the split-read poll, where battery presence came from one successful
// voltage read and the reported voltage from a second read that failed; the poll then published
// 0 mV / 0 % as if measured and let the low-voltage counter read that failure as a low pack. A
// failed sample must stay unknown, must not be published as 0, and must neither increment nor
// reset the counter, while the SY6970's valid zero code ("no battery") must remain a usable sample
// and a genuine below-cutoff sample must still reach shutdown.
#include "Arduino.h"
#include "Power.h"
#include "PowerStatus.h"
#include "TestUtil.h"
#include "power/SY6970.h"
#include <unity.h>

using namespace meshtastic;

// Declared here rather than via Power.h, which pulls in the ADC and telemetry sensor headers. A
// signature change breaks the link rather than silently diverging from the definition.
bool classifyBatterySample(bool sampleValid, uint16_t sampleMv, OptionalBool &hasBattery, int32_t &voltageMv);
bool updateLowVoltageCounter(uint8_t &counter, bool hasBattery, bool hasUsb, uint16_t battMv, uint16_t cutoffMv);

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

// The consumer's own numbers: the default LiIon cutoff (single cell), a healthy pack and one below
// the cutoff. LOW_VOLTAGE_READINGS_BEFORE_SHUTDOWN is spelled out so a change to it is a deliberate
// edit here too.
static constexpr uint16_t kCutoffMv = 3100;
static constexpr uint16_t kHealthyMv = 3904;
static constexpr uint16_t kLowMv = 3000;
static constexpr uint8_t kReadingsBeforeShutdown = 10;

// One poll of the sample-based battery path, in the order Power::readPowerStatus() applies it: turn
// the sample into presence/voltage, then count it. Returns readPowerStatus()'s shutdown verdict; a
// failed sample must leave the counter completely alone, exactly as the poll skips the update.
static bool pollBatterySample(uint8_t &counter, bool sampleValid, uint16_t sampleMv, OptionalBool &hasBattery, int32_t &voltageMv)
{
    if (!classifyBatterySample(sampleValid, sampleMv, hasBattery, voltageMv))
        return false;
    return updateLowVoltageCounter(counter, hasBattery == OptTrue, /*hasUsb=*/false, (uint16_t)voltageMv, kCutoffMv);
}

void test_a_valid_healthy_sample_is_present_and_reported(void)
{
    OptionalBool hasBattery = OptUnknown;
    int32_t voltageMv = -1;

    TEST_ASSERT_TRUE(classifyBatterySample(true, kHealthyMv, hasBattery, voltageMv));
    TEST_ASSERT_EQUAL_UINT8(OptTrue, hasBattery);
    TEST_ASSERT_EQUAL_INT32(kHealthyMv, voltageMv);
}

void test_a_valid_low_sample_stays_eligible_for_shutdown(void)
{
    uint8_t counter = 0;
    OptionalBool hasBattery = OptUnknown;
    int32_t voltageMv = -1;
    bool shutdown = false;

    for (uint8_t i = 0; i <= kReadingsBeforeShutdown; i++)
        shutdown = pollBatterySample(counter, true, kLowMv, hasBattery, voltageMv);

    TEST_ASSERT_TRUE_MESSAGE(shutdown, "a genuine below-cutoff sample must still reach shutdown");
    TEST_ASSERT_EQUAL_UINT8(OptTrue, hasBattery);
    TEST_ASSERT_EQUAL_INT32(kLowMv, voltageMv);
}

void test_an_invalid_sample_after_a_healthy_one_is_unknown_not_zero(void)
{
    OptionalBool hasBattery = OptUnknown;
    int32_t voltageMv = -1;
    TEST_ASSERT_TRUE(classifyBatterySample(true, kHealthyMv, hasBattery, voltageMv));

    // Same poll machinery one cycle later, this time with a failed read. The earlier success must
    // not leak into the report as 0 mV / no battery.
    TEST_ASSERT_FALSE_MESSAGE(classifyBatterySample(false, 0, hasBattery, voltageMv), "a failed read is not usable");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(OptUnknown, hasBattery, "presence is unknown, not a measured 0 mV pack");
    TEST_ASSERT_EQUAL_INT32_MESSAGE(-1, voltageMv, "unknown must not be published as 0 mV");
}

void test_a_valid_zero_sample_is_no_battery_not_a_failure(void)
{
    OptionalBool hasBattery = OptUnknown;
    int32_t voltageMv = 3904;

    TEST_ASSERT_TRUE_MESSAGE(classifyBatterySample(true, 0, hasBattery, voltageMv), "the zero code is a valid read");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(OptFalse, hasBattery, "valid zero means no battery");
    TEST_ASSERT_EQUAL_INT32(-1, voltageMv);
}

void test_an_invalid_poll_neither_increments_nor_resets_the_counter(void)
{
    OptionalBool hasBattery = OptUnknown;
    int32_t voltageMv = -1;

    uint8_t counting = 5;
    pollBatterySample(counting, false, 0, hasBattery, voltageMv);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(5, counting, "a failed poll must not reset an existing counter");

    uint8_t idle = 0;
    pollBatterySample(idle, false, 0, hasBattery, voltageMv);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, idle, "a failed poll must not count toward shutdown");
}

void test_a_valid_zero_sample_resets_the_counter(void)
{
    OptionalBool hasBattery = OptUnknown;
    int32_t voltageMv = -1;
    uint8_t counter = 5;

    pollBatterySample(counter, true, 0, hasBattery, voltageMv);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, counter, "a valid 'no battery' sample is a reading and clears the run");
}

// Drives the production Power::readPowerStatus() poll with a scripted sample. The override counts
// calls so the test can pin the one-sample-per-poll invariant, not just the decision helpers.
class TestPower : public Power
{
  public:
    OptionalBool nextSample = OptUnknown;
    uint16_t nextMv = 0;
    int sampleCalls = 0;

    void setCounter(uint8_t value) { testSetLowVoltageCounter(value); }
    uint8_t counter() const { return testLowVoltageCounter(); }
    OptionalBool hasBattery() const { return testHasBattery; }
    int32_t voltageMv() const { return testVoltageMv; }

  protected:
    OptionalBool sampleLipoBattVoltage(uint16_t &mv) override
    {
        ++sampleCalls;
        mv = nextMv;
        return nextSample;
    }
};

void test_production_poll_uses_one_validated_sample(void)
{
    TestPower power;
    power.nextSample = OptTrue;
    power.nextMv = 3904;
    power.readPowerStatus();
    TEST_ASSERT_EQUAL_INT(1, power.sampleCalls);
    TEST_ASSERT_EQUAL(OptTrue, power.hasBattery());
    TEST_ASSERT_EQUAL_INT32(3904, power.voltageMv());
    TEST_ASSERT_EQUAL_UINT8(0, power.counter());
}

void test_production_poll_invalid_sample_keeps_counter(void)
{
    TestPower power;
    power.setCounter(5);
    power.nextSample = OptFalse;
    power.nextMv = 0;
    power.readPowerStatus();
    TEST_ASSERT_EQUAL_INT(1, power.sampleCalls);
    TEST_ASSERT_EQUAL(OptUnknown, power.hasBattery());
    TEST_ASSERT_EQUAL_INT32(-1, power.voltageMv());
    TEST_ASSERT_EQUAL_UINT8(5, power.counter());
}

void test_production_poll_valid_zero_resets_counter(void)
{
    TestPower power;
    power.setCounter(5);
    power.nextSample = OptTrue;
    power.nextMv = 0;
    power.readPowerStatus();
    TEST_ASSERT_EQUAL(OptFalse, power.hasBattery());
    TEST_ASSERT_EQUAL_UINT8(0, power.counter());
}

void test_production_poll_low_samples_reach_shutdown(void)
{
    TestPower power;
    power.nextSample = OptTrue;
    power.nextMv = 3000;
    bool shutdown = false;
    for (int i = 0; i < kReadingsBeforeShutdown; ++i) {
        power.readPowerStatus();
        shutdown = power.isLowBattery();
    }
    TEST_ASSERT_TRUE(shutdown);
    TEST_ASSERT_EQUAL_INT(kReadingsBeforeShutdown, power.sampleCalls);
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
    RUN_TEST(test_a_valid_healthy_sample_is_present_and_reported);
    RUN_TEST(test_a_valid_low_sample_stays_eligible_for_shutdown);
    RUN_TEST(test_an_invalid_sample_after_a_healthy_one_is_unknown_not_zero);
    RUN_TEST(test_a_valid_zero_sample_is_no_battery_not_a_failure);
    RUN_TEST(test_an_invalid_poll_neither_increments_nor_resets_the_counter);
    RUN_TEST(test_a_valid_zero_sample_resets_the_counter);
    RUN_TEST(test_production_poll_uses_one_validated_sample);
    RUN_TEST(test_production_poll_invalid_sample_keeps_counter);
    RUN_TEST(test_production_poll_valid_zero_resets_counter);
    RUN_TEST(test_production_poll_low_samples_reach_shutdown);
    exit(UNITY_END());
}

void loop() {}
