// telemetrySleepDecision() lets several telemetry modules on a power-saving SENSOR share one deep sleep.
//
// Regression guarded (#12534): each module slept the node right after its own send, so the first one to
// send (Environment, by start delay) ended every wake and Air Quality never sent.

#include "TestUtil.h"
#include "modules/Telemetry/TelemetrySleep.h"
#include <Arduino.h>
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

// Environment has sent (300 s to go) while Air Quality is still due (0): the node stays awake.
void test_waits_while_another_module_is_due()
{
    const uint32_t untilSendMs[] = {300000, 0};
    uint32_t sleepMs = 1;
    TEST_ASSERT_FALSE(telemetrySleepDecision(untilSendMs, 2, false, 900000, sleepMs));
    TEST_ASSERT_EQUAL_UINT32(1, sleepMs);
}

// Both have sent: sleep until the earliest next send, not the interval of whichever module asked.
void test_sleeps_for_the_shortest_time_to_a_send()
{
    const uint32_t untilSendMs[] = {300000, 120000};
    uint32_t sleepMs = 0;
    TEST_ASSERT_TRUE(telemetrySleepDecision(untilSendMs, 2, false, 900000, sleepMs));
    TEST_ASSERT_EQUAL_UINT32(120000, sleepMs);
}

// A module that never manages to send (failed sensor, channel too busy) cannot keep the node awake past the cap.
void test_sleeps_after_the_max_wait_even_if_one_is_still_due()
{
    const uint32_t untilSendMs[] = {300000, 0};
    uint32_t sleepMs = 0;
    TEST_ASSERT_TRUE(telemetrySleepDecision(untilSendMs, 2, true, 900000, sleepMs));
    TEST_ASSERT_EQUAL_UINT32(300000, sleepMs);
}

// No module reports a time (none registered, or all still due at the cap): sleep for the caller's own interval.
void test_falls_back_to_the_callers_interval()
{
    const uint32_t untilSendMs[] = {0};
    uint32_t sleepMs = 0;
    TEST_ASSERT_TRUE(telemetrySleepDecision(untilSendMs, 0, false, 900000, sleepMs));
    TEST_ASSERT_EQUAL_UINT32(900000, sleepMs);
    TEST_ASSERT_TRUE(telemetrySleepDecision(untilSendMs, 1, true, 900000, sleepMs));
    TEST_ASSERT_EQUAL_UINT32(900000, sleepMs);
}

// A module that has requested sleep (sent, or its read failed) never counts as due again in this wake.
void test_requested_module_is_not_due()
{
    TEST_ASSERT_EQUAL_UINT32(300000, telemetrySleepEntry(true, 300000));
    TEST_ASSERT_EQUAL_UINT32(TELEMETRY_SLEEP_MIN_MS, telemetrySleepEntry(true, 0));
    TEST_ASSERT_EQUAL_UINT32(0, telemetrySleepEntry(false, 0));
}

// Regression guarded: Environment (30 s interval) requested sleep, then came due while Air Quality held the node
// awake. When Air Quality's cap ends the wait, the node must not sleep for Air Quality's 300 s: it sleeps briefly and
// Environment sends on the next wake.
void test_module_due_during_the_wait_bounds_the_sleep()
{
    const uint32_t untilSendMs[] = {telemetrySleepEntry(true, 0), telemetrySleepEntry(true, 240000)};
    uint32_t sleepMs = 0;
    TEST_ASSERT_TRUE(telemetrySleepDecision(untilSendMs, 2, false, 300000, sleepMs));
    TEST_ASSERT_EQUAL_UINT32(TELEMETRY_SLEEP_MIN_MS, sleepMs);
}

// Regression guarded: a sub-second entry from a module that has not requested sleep yet rounded to a 0 s sleep, which
// can leave an RP2040 without a wake source.
void test_sleep_is_never_shorter_than_the_minimum()
{
    const uint32_t untilSendMs[] = {300, 300000};
    uint32_t sleepMs = 0;
    TEST_ASSERT_TRUE(telemetrySleepDecision(untilSendMs, 2, false, 300000, sleepMs));
    TEST_ASSERT_EQUAL_UINT32(TELEMETRY_SLEEP_MIN_MS, sleepMs);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_waits_while_another_module_is_due);
    RUN_TEST(test_sleeps_for_the_shortest_time_to_a_send);
    RUN_TEST(test_sleeps_after_the_max_wait_even_if_one_is_still_due);
    RUN_TEST(test_falls_back_to_the_callers_interval);
    RUN_TEST(test_requested_module_is_not_due);
    RUN_TEST(test_module_due_during_the_wait_bounds_the_sleep);
    RUN_TEST(test_sleep_is_never_shorter_than_the_minimum);
    exit(UNITY_END());
}

void loop() {}
