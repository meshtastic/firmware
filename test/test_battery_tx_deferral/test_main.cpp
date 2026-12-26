// Unit tests for batteryReadDeferralMs() in src/Power.cpp - the TX/post-TX gate on Power::runOnce().
//
// Power::runOnce() polls battery voltage every 20s while LoRa TX runs asynchronously in RadioLibInterface.
// Under PA load (especially high-power PAs like 1 W external stages), battery voltage sags across cell
// internal resistance and protection FETs; sampling during TX or immediately after drops ADC EMA or
// raw PMU/INA readings enough to emit spurious <= 20% low-battery warnings and false low-voltage ticks.
//
// The contract pinned:
// - Before any TX or once the post-TX settle window has elapsed, return 0 so Power samples immediately.
// - While TX is active, return txRetryMs; after TX ends, return remaining settle time until elapsed.
// - Continuous or back-to-back TX cannot starve battery reads past maxDeferMs; once reached, return 0
//   and clear isDeferring so the next deferral cycle starts a fresh budget.
// - All elapsed and remaining checks survive 32-bit millis() rollover and a TX that ends at tick 0.
//
// Regression guarded: sampling battery voltage during active TX / post-TX rebound, starving Power reads
// indefinitely under heavy TX traffic, or mis-handling tick 0 / wraparound in the settle check.
#include "Arduino.h"
#include "TestUtil.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include <cstdint>
#include <unity.h>

// Declared directly rather than via Power.h, which pulls in ADC and telemetry sensor headers.
// A signature change breaks the link rather than silently diverging from the definition.
uint32_t batteryReadDeferralMs(bool isTxActive, bool hasCompletedTx, uint32_t lastTxEndMs, bool &isDeferring,
                               uint32_t &deferredSinceMs, uint32_t settleMs, uint32_t txRetryMs, uint32_t maxDeferMs);

static constexpr uint32_t kSettleMs = 1000;
static constexpr uint32_t kTxRetryMs = 500;
static constexpr uint32_t kMaxDeferMs = 60 * 1000;

void setUp(void)
{
    Time::setTestMillis(0);
}

void tearDown(void)
{
    Time::useRealClock();
}

void test_idle_before_any_tx_reads_immediately(void)
{
    Time::setTestMillis(20000);
    bool isDeferring = false;
    uint32_t deferredSinceMs = 0;

    TEST_ASSERT_EQUAL_UINT32(
        0, batteryReadDeferralMs(false, false, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_FALSE(isDeferring);
}

void test_active_tx_defers_for_retry_interval(void)
{
    Time::setTestMillis(5000);
    bool isDeferring = false;
    uint32_t deferredSinceMs = 0;

    // First TX ever (hasCompletedTx == false) must still defer while active.
    TEST_ASSERT_EQUAL_UINT32(
        kTxRetryMs, batteryReadDeferralMs(true, false, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_TRUE(isDeferring);
    TEST_ASSERT_EQUAL_UINT32(5000, deferredSinceMs);

    // Subsequent poll while TX remains active keeps returning retry delay within budget.
    Time::advanceTestMillis(kTxRetryMs);
    TEST_ASSERT_EQUAL_UINT32(
        kTxRetryMs, batteryReadDeferralMs(true, true, 1000, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_TRUE(isDeferring);
}

void test_post_tx_settle_returns_remaining_window(void)
{
    Time::setTestMillis(10000);
    const uint32_t lastTxEndMs = 10000;
    bool isDeferring = false;
    uint32_t deferredSinceMs = 0;

    Time::advanceTestMillis(250);
    TEST_ASSERT_EQUAL_UINT32(
        750, batteryReadDeferralMs(false, true, lastTxEndMs, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_TRUE(isDeferring);

    Time::advanceTestMillis(749);
    TEST_ASSERT_EQUAL_UINT32(
        1, batteryReadDeferralMs(false, true, lastTxEndMs, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_TRUE(isDeferring);
}

void test_settle_boundary_is_inclusive_and_clears_deferral(void)
{
    Time::setTestMillis(10000);
    const uint32_t lastTxEndMs = 10000;
    bool isDeferring = true;
    uint32_t deferredSinceMs = 9500;

    Time::advanceTestMillis(kSettleMs);
    TEST_ASSERT_EQUAL_UINT32(
        0, batteryReadDeferralMs(false, true, lastTxEndMs, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_FALSE(isDeferring);
}

void test_zero_settle_disables_post_tx_window_only(void)
{
    Time::setTestMillis(5000);
    bool isDeferring = false;
    uint32_t deferredSinceMs = 0;

    TEST_ASSERT_EQUAL_UINT32(kTxRetryMs,
                             batteryReadDeferralMs(true, true, 4900, isDeferring, deferredSinceMs, 0, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_TRUE(isDeferring);

    // Once TX finishes, settleMs == 0 permits immediate sampling and clears deferral.
    TEST_ASSERT_EQUAL_UINT32(0,
                             batteryReadDeferralMs(false, true, 5000, isDeferring, deferredSinceMs, 0, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_FALSE(isDeferring);
}

void test_max_defer_caps_continuous_tx_starvation(void)
{
    constexpr uint32_t shortMaxDeferMs = 1200;
    Time::setTestMillis(1000);
    bool isDeferring = false;
    uint32_t deferredSinceMs = 0;

    // t = 1000: start deferring, wait 500 ms (remaining budget 1200).
    TEST_ASSERT_EQUAL_UINT32(
        kTxRetryMs, batteryReadDeferralMs(true, false, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, shortMaxDeferMs));
    // t = 1500: remaining budget 700 > 500, wait 500 ms.
    Time::advanceTestMillis(500);
    TEST_ASSERT_EQUAL_UINT32(
        kTxRetryMs, batteryReadDeferralMs(true, false, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, shortMaxDeferMs));
    // t = 2000: remaining budget is 200 < 500, clamp wait to 200 ms.
    Time::advanceTestMillis(500);
    TEST_ASSERT_EQUAL_UINT32(
        200, batteryReadDeferralMs(true, false, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, shortMaxDeferMs));
    TEST_ASSERT_TRUE(isDeferring);

    // t = 2200: maxDeferMs elapsed -> force a read and reset isDeferring.
    Time::advanceTestMillis(200);
    TEST_ASSERT_EQUAL_UINT32(
        0, batteryReadDeferralMs(true, false, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, shortMaxDeferMs));
    TEST_ASSERT_FALSE_MESSAGE(isDeferring, "forced read must reset deferral state for the next cycle");
}

void test_millis_wraparound_during_settle_and_max_defer(void)
{
    // Case 1: TX completes right on tick 0; settle window must still apply rather than treating 0 as unset.
    Time::setTestMillis(0);
    bool isDeferring = false;
    uint32_t deferredSinceMs = 0;
    TEST_ASSERT_EQUAL_UINT32(
        kSettleMs, batteryReadDeferralMs(false, true, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    Time::advanceTestMillis(400);
    TEST_ASSERT_EQUAL_UINT32(
        600, batteryReadDeferralMs(false, true, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    Time::advanceTestMillis(600);
    TEST_ASSERT_EQUAL_UINT32(
        0, batteryReadDeferralMs(false, true, 0, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));

    // Case 2: TX ends before 32-bit rollover and settle + maxDefer span across 0.
    const uint32_t endBeforeWrap = 0xFFFFFE00u; // 512 ms before wrap
    Time::setTestMillis(endBeforeWrap);
    isDeferring = false;
    deferredSinceMs = 0;

    Time::advanceTestMillis(256); // 0xFFFFFF00
    TEST_ASSERT_EQUAL_UINT32(
        744, batteryReadDeferralMs(false, true, endBeforeWrap, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    Time::advanceTestMillis(512); // wraps to 0x00000100 (768 ms elapsed since endBeforeWrap)
    TEST_ASSERT_EQUAL_UINT32(
        232, batteryReadDeferralMs(false, true, endBeforeWrap, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    Time::advanceTestMillis(232); // 1000 ms elapsed
    TEST_ASSERT_EQUAL_UINT32(
        0, batteryReadDeferralMs(false, true, endBeforeWrap, isDeferring, deferredSinceMs, kSettleMs, kTxRetryMs, kMaxDeferMs));
    TEST_ASSERT_FALSE(isDeferring);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_idle_before_any_tx_reads_immediately);
    RUN_TEST(test_active_tx_defers_for_retry_interval);
    RUN_TEST(test_post_tx_settle_returns_remaining_window);
    RUN_TEST(test_settle_boundary_is_inclusive_and_clears_deferral);
    RUN_TEST(test_zero_settle_disables_post_tx_window_only);
    RUN_TEST(test_max_defer_caps_continuous_tx_starvation);
    RUN_TEST(test_millis_wraparound_during_settle_and_max_defer);
    exit(UNITY_END());
}

void loop() {}
