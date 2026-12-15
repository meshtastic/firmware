// SGP40 VOC Index cadence bookkeeping.
//
// Why: Sensirion's algorithm is a fixed-interval EMA, so the failure mode in the field is not
// the vendor's math but our tick - a cadence that drifts with phone presence or channel load
// feeds the baseline two different quantities and emits a false excursion at every change.
// Regression guarded: the acceptance window, the long-gap reset, the conditioning gate, and
// never publishing the algorithm's blackout 0 as an index.

#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "modules/Telemetry/Sensor/Sgp40VocEstimator.h"
#include <cmath>
#include <cstdio>
#include <initializer_list>

// The vendor algorithm pulls in only stdlib, so this suite has no feature guard: it runs
// everywhere the native tests run.

namespace
{

constexpr uint32_t NOMINAL = Sgp40VocEstimator::SAMPLE_INTERVAL_MS;
constexpr uint16_t STEADY_SRAW = 30000; // a plausible mid-scale tick
constexpr uint32_t SAMPLES_TO_CONDITION = Sgp40VocEstimator::CONDITIONING_MS / NOMINAL;

/// Feed on-cadence steady air until the estimator publishes; returns the first index.
uint16_t makeConditioned(Sgp40VocEstimator &est, uint16_t sraw = STEADY_SRAW)
{
    uint16_t idx = 0;
    est.update(sraw, 0, &idx); // first sample
    for (uint32_t i = 1; i < SAMPLES_TO_CONDITION + 2; i++) {
        if (est.update(sraw, NOMINAL, &idx))
            return idx;
    }
    return 0;
}

void test_nothing_published_before_conditioning()
{
    Sgp40VocEstimator est;
    uint16_t idx = 0xFFFF;
    TEST_ASSERT_FALSE(est.update(STEADY_SRAW, 0, &idx));
    TEST_ASSERT_FALSE(est.conditioned());

    // One sample short of the gate, still silent.
    for (uint32_t i = 1; i < SAMPLES_TO_CONDITION - 1; i++)
        TEST_ASSERT_FALSE(est.update(STEADY_SRAW, NOMINAL, &idx));
    TEST_ASSERT_FALSE(est.conditioned());
}

void test_publishes_once_conditioned_and_never_zero()
{
    Sgp40VocEstimator est;
    const uint16_t idx = makeConditioned(est);
    TEST_ASSERT_TRUE(est.conditioned());
    // The algorithm returns 0 through its 45s blackout; 0 must never surface as an index.
    TEST_ASSERT_GREATER_THAN_UINT16(0, idx);
    TEST_ASSERT_LESS_OR_EQUAL_UINT16(500, idx);
}

void test_steady_air_settles_near_the_baseline()
{
    // Characterisation, not specification: 100 is where Sensirion maps the learned baseline,
    // so constant input must land near it. Fires if a renovate bump changes vendor behaviour.
    Sgp40VocEstimator est;
    uint16_t idx = makeConditioned(est);
    for (uint32_t i = 0; i < 200; i++)
        est.update(STEADY_SRAW, NOMINAL, &idx);
    TEST_ASSERT_UINT16_WITHIN(25, 100, idx);
}

void test_cadence_window_accepts_modest_jitter()
{
    Sgp40VocEstimator est;
    makeConditioned(est);
    const uint32_t before = est.conditionedForMs();
    uint16_t idx = 0;

    // Half to double nominal is accepted: OSThread wakes are not metronomic.
    TEST_ASSERT_TRUE(est.update(STEADY_SRAW, NOMINAL / 2, &idx));
    TEST_ASSERT_TRUE(est.update(STEADY_SRAW, NOMINAL * 2, &idx));
    TEST_ASSERT_TRUE(est.update(STEADY_SRAW, 7000, &idx));
    TEST_ASSERT_TRUE(est.update(STEADY_SRAW, 18000, &idx));
    TEST_ASSERT_EQUAL_UINT32(before, est.conditionedForMs()); // already capped at the gate
}

void test_off_cadence_samples_are_dropped_not_fed()
{
    Sgp40VocEstimator est;
    uint16_t idx = 0;
    est.update(STEADY_SRAW, 0, &idx);
    const uint32_t before = est.conditionedForMs();

    // Too fast and too slow both drop without advancing conditioning.
    TEST_ASSERT_FALSE(est.update(STEADY_SRAW, 3000, &idx));
    TEST_ASSERT_FALSE(est.update(STEADY_SRAW, 60000, &idx));
    TEST_ASSERT_EQUAL_UINT32(before, est.conditionedForMs());
}

void test_long_gap_discards_the_baseline()
{
    Sgp40VocEstimator est;
    makeConditioned(est);
    TEST_ASSERT_TRUE(est.conditioned());

    uint16_t idx = 0;
    // Past Sensirion's 600s resume window: start over rather than resume a stale baseline.
    TEST_ASSERT_FALSE(est.update(STEADY_SRAW, Sgp40VocEstimator::MAX_GAP_MS + 1, &idx));
    TEST_ASSERT_FALSE(est.conditioned());
    TEST_ASSERT_EQUAL_UINT32(Sgp40VocEstimator::SAMPLE_INTERVAL_MS, est.conditionedForMs());
}

void test_dropped_reads_count_toward_the_long_gap()
{
    Sgp40VocEstimator est;
    makeConditioned(est);
    uint16_t idx = 0;
    // A slow read is dropped, but its time still counts: the algorithm has not been fed for it.
    TEST_ASSERT_FALSE(est.update(STEADY_SRAW, Sgp40VocEstimator::MAX_GAP_MS, &idx));
    TEST_ASSERT_TRUE(est.conditioned());
    // The next on-cadence read takes the total past the resume window, so the baseline restarts.
    TEST_ASSERT_FALSE(est.update(STEADY_SRAW, NOMINAL, &idx));
    TEST_ASSERT_FALSE(est.conditioned());
    TEST_ASSERT_EQUAL_UINT32(Sgp40VocEstimator::SAMPLE_INTERVAL_MS, est.conditionedForMs());
}

void test_a_short_dropped_read_does_not_reset()
{
    Sgp40VocEstimator est;
    makeConditioned(est);
    uint16_t idx = 0;
    TEST_ASSERT_FALSE(est.update(STEADY_SRAW, 60000, &idx)); // dropped, well inside the window
    TEST_ASSERT_TRUE(est.update(STEADY_SRAW, NOMINAL, &idx));
    TEST_ASSERT_TRUE(est.conditioned());
}

void test_gap_inside_the_window_keeps_conditioning()
{
    Sgp40VocEstimator est;
    makeConditioned(est);
    uint16_t idx = 0;
    // 20s is inside the acceptance window AND inside the resume window.
    TEST_ASSERT_TRUE(est.update(STEADY_SRAW, NOMINAL * 2, &idx));
    TEST_ASSERT_TRUE(est.conditioned());
}

void test_reset_rearms_the_gate()
{
    Sgp40VocEstimator est;
    makeConditioned(est);
    est.reset();
    TEST_ASSERT_FALSE(est.conditioned());
    TEST_ASSERT_EQUAL_UINT32(0, est.conditionedForMs());
}

void test_saved_baseline_resumes_without_conditioning()
{
    Sgp40VocEstimator est;
    float mean = 0, stdDev = 0;
    TEST_ASSERT_FALSE(est.getState(&mean, &stdDev)); // nothing to save before conditioning
    makeConditioned(est);
    // Sensirion only allows exporting the state after 3 hours of continuous operation.
    TEST_ASSERT_FALSE(est.getState(&mean, &stdDev));
    uint16_t idx = 0;
    for (uint32_t i = 0; i < Sgp40VocEstimator::STATE_EXPORT_MS / NOMINAL; i++)
        est.update(STEADY_SRAW, NOMINAL, &idx);
    TEST_ASSERT_TRUE(est.getState(&mean, &stdDev));

    // A fresh estimator, as after a reboot, publishes once past the algorithm's 45 s blackout.
    Sgp40VocEstimator resumed;
    TEST_ASSERT_TRUE(resumed.resume(mean, stdDev));
    TEST_ASSERT_TRUE(resumed.conditioned());
    bool published = resumed.update(STEADY_SRAW, 0, &idx);
    for (int i = 0; i < 10 && !published; i++)
        published = resumed.update(STEADY_SRAW, NOMINAL, &idx);
    TEST_ASSERT_TRUE(published);
    TEST_ASSERT_GREATER_THAN_UINT16(0, idx);
}

void test_resume_rejects_a_bad_state()
{
    Sgp40VocEstimator est;
    TEST_ASSERT_FALSE(est.resume(NAN, 50.0f));
    TEST_ASSERT_FALSE(est.resume(30000.0f, 0.0f));
    TEST_ASSERT_FALSE(est.conditioned());
}

void test_compensation_ticks_defaults_and_range()
{
    uint16_t rh = 0, t = 0;

    // Sensirion's documented defaults.
    Sgp40VocEstimator::compensationTicks(50.0f, 25.0f, &rh, &t);
    TEST_ASSERT_UINT16_WITHIN(2, 0x8000, rh);
    TEST_ASSERT_UINT16_WITHIN(2, 0x6666, t);

    // Endpoints.
    Sgp40VocEstimator::compensationTicks(0.0f, -45.0f, &rh, &t);
    TEST_ASSERT_EQUAL_UINT16(0, rh);
    TEST_ASSERT_EQUAL_UINT16(0, t);
    Sgp40VocEstimator::compensationTicks(100.0f, 130.0f, &rh, &t);
    TEST_ASSERT_EQUAL_UINT16(0xFFFF, rh);
    TEST_ASSERT_EQUAL_UINT16(0xFFFF, t);

    // Each input is validated on its own range, so a value invalid for one is not assumed
    // invalid for the other: -1 is nonsense humidity but an ordinary temperature.
    for (float badRh : {NAN, -1.0f, 101.0f}) {
        Sgp40VocEstimator::compensationTicks(badRh, 25.0f, &rh, &t);
        TEST_ASSERT_UINT16_WITHIN(2, 0x8000, rh); // fell back
        TEST_ASSERT_UINT16_WITHIN(2, 0x6666, t);  // still honoured
    }
    for (float badT : {NAN, -46.0f, 131.0f}) {
        Sgp40VocEstimator::compensationTicks(50.0f, badT, &rh, &t);
        TEST_ASSERT_UINT16_WITHIN(2, 0x8000, rh);
        TEST_ASSERT_UINT16_WITHIN(2, 0x6666, t);
    }
    // A valid temperature survives an invalid humidity.
    Sgp40VocEstimator::compensationTicks(-1.0f, 0.0f, &rh, &t);
    TEST_ASSERT_UINT16_WITHIN(2, 0x8000, rh);
    TEST_ASSERT_UINT16_WITHIN(200, 16850, t); // 0 degC, not the 25 degC default
}

} // namespace

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();

    printf("\n=== SGP40 VOC estimator ===\n");
    RUN_TEST(test_nothing_published_before_conditioning);
    RUN_TEST(test_publishes_once_conditioned_and_never_zero);
    RUN_TEST(test_steady_air_settles_near_the_baseline);
    RUN_TEST(test_cadence_window_accepts_modest_jitter);
    RUN_TEST(test_off_cadence_samples_are_dropped_not_fed);
    RUN_TEST(test_long_gap_discards_the_baseline);
    RUN_TEST(test_dropped_reads_count_toward_the_long_gap);
    RUN_TEST(test_a_short_dropped_read_does_not_reset);
    RUN_TEST(test_gap_inside_the_window_keeps_conditioning);
    RUN_TEST(test_reset_rearms_the_gate);
    RUN_TEST(test_saved_baseline_resumes_without_conditioning);
    RUN_TEST(test_resume_rejects_a_bad_state);
    RUN_TEST(test_compensation_ticks_defaults_and_range);

    exit(UNITY_END());
}

void loop() {}
