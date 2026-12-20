// Tests for the STM32WL main-loop idle wait: stm32wlIdle::wait() and its tick arithmetic in
// src/platform/stm32wl/idle-stm32wl.h, the logic behind InterruptableDelay::delay() (mainDelay) on STM32WL.
//
// Why it is required: mainDelay.delay() is where the main loop sleeps until the scheduler's next deadline or until an
// interrupt hands it work (concurrency::mainDelay.interrupt[FromISR]()). On STM32WL it used to be a busy delay() that
// ignored interrupt(), so a received LoRa frame waited out the whole delay and the core never slept. It now sleeps in
// WFI, or in Stop 0 timed by LPTIM1 on variants with STM32WL_STOP0_IDLE, where SysTick is stopped and millis() is
// advanced from the LPTIM count afterwards.
//
// The contract pinned here:
//   - a signal raised before or during the wait ends it at once and is consumed; one raised in the window between the
//     last check and the WFI is not slept through (the check runs with interrupts masked, so it stays pending);
//   - without a signal the wait ends on the first millis() tick at or past its deadline, across the millis() wrap;
//   - a Stop never ends after the deadline, and millis() tracks real time across any number of Stops: no drift from
//     tick-to-ms rounding, and no double counting of the time between a timer wake-up and the next Stop;
//   - a Stop that cannot be armed, or a wait too short for one, falls back to WFI and still behaves the same;
//   - a call made with interrupts masked keeps the old busy delay and leaves the mask as it found it.
//
// The regression guarded: a lost wake-up (a frame received just before sleeping handled only at the next deadline),
// a wait overrunning its deadline, millis() drifting or jumping after Stops, or interrupts being unmasked for a caller
// that had them masked.
//
// FakeHw below models the hardware the way the Cortex-M4 and LPTIM1 behave: time in 1/2,048,000 s units (1 ms =
// 2048, one LPTIM tick = 1000), SysTick raising a pending interrupt every 1 ms of running time, WFI returning at once
// while anything is pending, interrupts serviced only when unmasked, and Stop accounting done exactly as
// Hw::stop() in idle-stm32wl.cpp does it, with the production helpers. The oracle is the fake's real time.
#include "TestUtil.h"
#include "platform/stm32wl/idle-stm32wl.h"
#include <cmath>
#include <cstdint>
#include <random>
#include <unity.h>
#include <vector>

using namespace stm32wlIdle;

namespace
{
constexpr uint64_t UNITS_PER_MS = 2048;

// Deterministic per seed, so a failure replays exactly.
uint32_t r32(std::mt19937 &rng)
{
    return static_cast<uint32_t>(rng());
}
constexpr uint64_t UNITS_PER_TICK = 1000;

class FakeHw
{
  public:
    // Clock state
    uint64_t now = 0;      // real time
    uint32_t tick = 0;     // uwTick, i.e. millis()
    uint32_t tickBase = 0; // tick at real time 0
    uint64_t sysTickRun;   // running time not yet turned into a SysTick interrupt
    uint64_t lptimPhase;   // offset of the LPTIM tick grid against real time
    TickToMs tickToMs;     // the production converter, as Hw::stop() uses it
    volatile bool *signal; // what the "radio" interrupt handler raises

    // Interrupt state
    bool masked = false;
    uint32_t pendingSysTicks = 0;
    bool pendingSignal = false; // e.g. the radio IRQ, whose handler calls mainDelay.interruptFromISR()
    bool pendingQuiet = false;  // an interrupt that wakes but hands over no work (LPTIM match, UART byte)
    std::vector<uint64_t> signalAt;

    // Behaviour switches and counters
    bool stopEnabled = true;
    bool stopArms = true;
    bool raiseInEdgeWait = false;
    bool raiseOnClockRead = false;
    bool raiseBeforeMask = false;
    uint32_t sleeps = 0, stops = 0, earlyStops = 0, busyDelays = 0, longestStopTicks = 0;

    FakeHw(volatile bool &s, uint64_t phase, uint64_t sysTickPhase = 0) : sysTickRun(sysTickPhase), lptimPhase(phase), signal(&s)
    {
    }

    // --- the Hw interface used by wait() ---
    uint32_t millis()
    {
        if (raiseOnClockRead) { // lands after wait()'s signaled check, before its sleep
            raiseOnClockRead = false;
            raise();
        }
        return tick;
    }
    // An interrupt whose handler raises the signal: pending while masked, run at once otherwise.
    void raise()
    {
        if (masked)
            pendingSignal = true;
        else
            *signal = true;
    }
    bool irqsMasked() { return masked; }
    void maskIrqs()
    {
        if (raiseBeforeMask) { // lands just before wait() masks: its handler runs, so the check must follow the mask
            raiseBeforeMask = false;
            raise();
        }
        masked = true;
    }
    void unmaskIrqs()
    {
        masked = false;
        tick += pendingSysTicks;
        pendingSysTicks = 0;
        if (pendingSignal)
            *signal = true;
        pendingSignal = pendingQuiet = false;
    }
    void busyDelay(uint32_t msec)
    {
        busyDelays++;
        now += (uint64_t)msec * UNITS_PER_MS;
    }
    bool stopAllowed() { return stopEnabled; }

    void sleep() // WFI with SysTick running
    {
        sleeps++;
        if (anyPending())
            return;
        advance(std::min(now + (UNITS_PER_MS - sysTickRun), nextSignal()), true);
    }

    bool stop(uint32_t ticks) // mirrors Hw::stop() in idle-stm32wl.cpp
    {
        if (!stopArms || anyPending())
            return false;
        const uint64_t budgetEnd = now + (uint64_t)ticks * UNITS_PER_TICK;
        const uint32_t first = counter();
        // Edge wait, awake, SysTick running; an interrupt arriving meanwhile abandons the Stop.
        const uint64_t edge = (((now + lptimPhase) / UNITS_PER_TICK) + 1) * UNITS_PER_TICK - lptimPhase;
        if (raiseInEdgeWait)
            signalAt.push_back(now + 1);
        advance(std::min(edge, nextSignal()), true);
        if (anyPending())
            return false;
        const uint32_t before = counter();
        TEST_ASSERT_NOT_EQUAL_UINT32(first, before);
        const uint32_t cmp = stopCompare(before, ticks);

        stops++;
        longestStopTicks = std::max(longestStopTicks, ticks);
        if (!anyPending()) {
            const uint64_t lead = (cmp - before) & COUNTER_MASK;
            const uint64_t wakeAt = now + (lead ? lead : COUNTER_MASK + 1) * UNITS_PER_TICK;
            TEST_ASSERT_TRUE(wakeAt <= budgetEnd); // never past the deadline wait() derived `ticks` from
            const uint64_t next = std::min(wakeAt, nextSignal());
            advance(next, false); // SysTick stopped
            if (next == wakeAt)
                pendingQuiet = true;
        }
        earlyStops += ticksBetween(before, counter()) < ticksBetween(before, cmp);
        tick += stopMillis(tickToMs, before, cmp, counter());
        return true;
    }

    // --- helpers ---
    uint32_t counter() const { return (uint32_t)(((now + lptimPhase) / UNITS_PER_TICK) & COUNTER_MASK); }
    bool anyPending() const { return pendingSysTicks || pendingSignal || pendingQuiet; }
    uint64_t nextSignal() const
    {
        uint64_t next = UINT64_MAX;
        for (uint64_t t : signalAt)
            if (t > now && t < next)
                next = t;
        return next;
    }
    void advance(uint64_t to, bool sysTickRunning)
    {
        for (uint64_t t : signalAt)
            if (t > now && t <= to)
                pendingSignal = true;
        if (sysTickRunning) {
            sysTickRun += to - now;
            pendingSysTicks += (uint32_t)(sysTickRun / UNITS_PER_MS);
            sysTickRun %= UNITS_PER_MS;
        }
        now = to;
    }
    double realMs() const { return (double)now / UNITS_PER_MS; }
    // Time not yet credited to millis(): the SysTick's sub-ms progress and Stop rounding remainder.
    double millisError() const { return realMs() - (uint32_t)(tick - tickBase) - (double)sysTickRun / UNITS_PER_MS; }
};

volatile bool signaled;

} // namespace

void setUp(void)
{
    signaled = false;
}
void tearDown(void) {}

// ---- Tick arithmetic ----

static void test_stopTicksFor_shortWaitsSleepInstead()
{
    TEST_ASSERT_EQUAL_UINT32(0, stopTicksFor(0));
    TEST_ASSERT_EQUAL_UINT32(0, stopTicksFor(1)); // 2 ticks: below MIN_STOP_TICKS
    TEST_ASSERT_EQUAL_UINT32(MIN_STOP_TICKS, stopTicksFor(2));
}

static void test_stopTicksFor_neverEndsAfterTheDeadline()
{
    for (uint32_t ms = 0; ms < 200000; ms++) {
        const uint64_t ticks = stopTicksFor(ms);
        TEST_ASSERT_TRUE(ticks * 1000 <= (uint64_t)ms * TICK_HZ);
        if (ticks && ticks < MAX_STOP_TICKS) // and loses less than a tick to rounding
            TEST_ASSERT_TRUE((ticks + 1) * 1000 > (uint64_t)ms * TICK_HZ);
    }
}

static void test_stopTicksFor_clampsWithoutOverflow()
{
    TEST_ASSERT_EQUAL_UINT32(MAX_STOP_TICKS, stopTicksFor(UINT32_MAX));
    TEST_ASSERT_EQUAL_UINT32(MAX_STOP_TICKS, stopTicksFor(INT32_MAX)); // LONG_MAX from runOrDelay() with no threads
    TEST_ASSERT_TRUE(MAX_STOP_TICKS < COUNTER_MASK);                   // elapsed stays unambiguous modulo the wrap
}

static void test_ticksBetween_acrossCounterWrap()
{
    TEST_ASSERT_EQUAL_UINT32(10, ticksBetween(0xFFFA, 0x0004));
    TEST_ASSERT_EQUAL_UINT32(0, ticksBetween(0x1234, 0x1234));
    TEST_ASSERT_EQUAL_UINT32(COUNTER_MASK, ticksBetween(1, 0));
}

static void test_compareFor_staysBelowArr()
{
    for (uint32_t now = 0; now <= COUNTER_MASK; now++) {
        const uint32_t cmp = compareFor(now, MIN_STOP_TICKS);
        TEST_ASSERT_TRUE(cmp < COUNTER_MASK);
        const uint32_t lead = ticksBetween(now, cmp);
        TEST_ASSERT_TRUE(lead == MIN_STOP_TICKS || lead == MIN_STOP_TICKS - 1);
    }
}

// Every partial sum of converted milliseconds equals the exact conversion of the summed time: no drift, ever.
static void test_tickToMs_hasNoDriftOverRandomSequences()
{
    for (uint32_t seed = 1; seed <= 20; seed++) {
        std::mt19937 rng(seed);
        TickToMs conv;
        uint64_t halfTicks = 0, ms = 0;
        for (int i = 0; i < 20000; i++) {
            const uint32_t ticks = r32(rng) % (MAX_STOP_TICKS + 1);
            const bool partial = r32(rng) & 1;
            halfTicks += 2ull * ticks + partial;
            ms += conv.convert(ticks, partial);
            TEST_ASSERT_EQUAL_UINT64(halfTicks * 1000 / (2 * TICK_HZ), ms);
            TEST_ASSERT_TRUE(conv.remainder() < 2 * TICK_HZ);
        }
    }
}

// ---- The wait loop ----

static void test_wait_zeroDurationReturnsAtOnce()
{
    FakeHw hw(signaled, 0);
    TEST_ASSERT_FALSE(wait(hw, 0, signaled));
    TEST_ASSERT_EQUAL_UINT32(0, hw.sleeps + hw.stops);
    TEST_ASSERT_FALSE(hw.masked);
}

static void test_wait_signalRaisedBeforeIsConsumedWithoutSleeping()
{
    FakeHw hw(signaled, 0);
    signaled = true; // interrupt() while the loop was busy
    TEST_ASSERT_TRUE(wait(hw, 1000, signaled));
    TEST_ASSERT_FALSE(signaled);
    TEST_ASSERT_EQUAL_UINT32(0, hw.sleeps + hw.stops);
    TEST_ASSERT_FALSE(wait(hw, 5, signaled)); // and only once
}

static void test_wait_sleepOnlyEndsAtTheDeadline()
{
    for (uint32_t ms : {1u, 2u, 3u, 7u, 250u, 1000u}) {
        FakeHw hw(signaled, 0, 777);
        hw.stopEnabled = false; // no LSE / not opted in / debugger attached
        TEST_ASSERT_FALSE(wait(hw, ms, signaled));
        TEST_ASSERT_EQUAL_UINT32(ms, hw.tick);
        TEST_ASSERT_TRUE(hw.realMs() <= ms + 1.0); // ends on the SysTick that crosses the deadline
        TEST_ASSERT_EQUAL_UINT32(0, hw.stops);
        TEST_ASSERT_FALSE(hw.masked);
    }
}

static void test_wait_radioInterruptDuringSleepEndsIt()
{
    FakeHw hw(signaled, 0);
    hw.stopEnabled = false;
    hw.signalAt.push_back(123 * UNITS_PER_MS + 5);
    TEST_ASSERT_TRUE(wait(hw, 5000, signaled));
    TEST_ASSERT_TRUE(hw.realMs() < 124.0);
    TEST_ASSERT_FALSE(signaled);
}

static void test_wait_radioInterruptDuringStopEndsIt()
{
    FakeHw hw(signaled, 333);
    hw.signalAt.push_back(4321 * UNITS_PER_MS + 17);
    TEST_ASSERT_TRUE(wait(hw, 30000, signaled));
    TEST_ASSERT_TRUE(hw.stops >= 1);
    TEST_ASSERT_TRUE(hw.realMs() < 4322.0);
    TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= 1.0);
}

// The interrupt lands after the signaled check, before the WFI: it is pending under the mask, so the WFI or Stop
// returns at once and the next pass sees the signal. Checked unmasked, its handler would run before the WFI and the
// wait would sleep on to the deadline.
static void test_wait_interruptJustBeforeSleepIsNotLost()
{
    for (bool stop : {false, true}) {
        FakeHw hw(signaled, 500);
        hw.stopEnabled = stop;
        hw.raiseOnClockRead = true;
        TEST_ASSERT_TRUE(wait(hw, 10000, signaled));
        TEST_ASSERT_EQUAL_UINT64(0, hw.now);
        TEST_ASSERT_FALSE(signaled);
    }
}

// The same interrupt landing just before the mask: its handler has already run, so only a check made after masking
// sees it before sleeping.
static void test_wait_interruptJustBeforeMaskIsNotLost()
{
    for (bool stop : {false, true}) {
        FakeHw hw(signaled, 500);
        hw.stopEnabled = stop;
        hw.raiseBeforeMask = true;
        TEST_ASSERT_TRUE(wait(hw, 10000, signaled));
        TEST_ASSERT_EQUAL_UINT64(0, hw.now);
    }
}

static void test_wait_interruptDuringStopEntryAbandonsTheStop()
{
    FakeHw hw(signaled, 250);
    hw.raiseInEdgeWait = true;
    TEST_ASSERT_TRUE(wait(hw, 10000, signaled));
    TEST_ASSERT_EQUAL_UINT32(0, hw.stops);
    TEST_ASSERT_TRUE(hw.realMs() < 1.0);
}

static void test_wait_simultaneousTimerAndRadioWakeReportsTheSignal()
{
    FakeHw hw(signaled, 0);
    // The first Stop is armed from the first edge (t = 1 tick) for stopTicksFor(1000) - 1 ticks; land the radio on it.
    const uint64_t wakeAt = (1 + stopTicksFor(1000) - 1) * UNITS_PER_TICK;
    hw.signalAt.push_back(wakeAt);
    TEST_ASSERT_TRUE(wait(hw, 1000, signaled));
    TEST_ASSERT_EQUAL_UINT64(wakeAt, hw.now);
}

// A pending interrupt that hands over no work (a stale LPTIM match, a UART byte) only costs a pass round the loop.
static void test_wait_spuriousWakeupsDoNotEndTheWait()
{
    FakeHw hw(signaled, 0);
    hw.pendingQuiet = true;
    TEST_ASSERT_FALSE(wait(hw, 500, signaled));
    TEST_ASSERT_TRUE(hw.realMs() <= 501.0);
    TEST_ASSERT_TRUE(hw.tick >= 500);
}

static void test_wait_failedStopArmingFallsBackToSleep()
{
    FakeHw hw(signaled, 0);
    hw.stopArms = false;
    TEST_ASSERT_FALSE(wait(hw, 300, signaled));
    TEST_ASSERT_EQUAL_UINT32(300, hw.tick);
    TEST_ASSERT_EQUAL_UINT32(0, hw.stops);
    TEST_ASSERT_TRUE(hw.sleeps > 0);
}

static void test_wait_maskedCallerKeepsBusyDelayAndMask()
{
    FakeHw hw(signaled, 0);
    hw.masked = true;
    TEST_ASSERT_FALSE(wait(hw, 50, signaled));
    TEST_ASSERT_EQUAL_UINT32(1, hw.busyDelays);
    TEST_ASSERT_TRUE(hw.masked);
    TEST_ASSERT_EQUAL_UINT32(0, hw.sleeps + hw.stops);
}

// A long wait (runOrDelay() hands out INT32_MAX when nothing is scheduled) is split into Stops short enough for the
// 16-bit counter, ends on time, and keeps millis() on real time.
static void test_wait_longWaitIsSplitAndStaysOnTime()
{
    FakeHw hw(signaled, 999);
    const uint32_t ms = 10 * 60 * 1000;
    TEST_ASSERT_FALSE(wait(hw, ms, signaled));
    TEST_ASSERT_TRUE(hw.stops >= ms / (MAX_STOP_TICKS * 1000 / TICK_HZ));
    TEST_ASSERT_TRUE(hw.longestStopTicks <= MAX_STOP_TICKS);
    TEST_ASSERT_TRUE(hw.tick >= ms);
    TEST_ASSERT_TRUE(hw.realMs() <= ms + 1.0);
    TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= 1.0);
}

static void test_wait_acrossMillisWrap()
{
    FakeHw hw(signaled, 0);
    hw.tick = hw.tickBase = 0xFFFFFF00; // 256 ms before the wrap
    TEST_ASSERT_FALSE(wait(hw, 1000, signaled));
    TEST_ASSERT_TRUE(hw.tick >= 1000 - 256 && hw.tick <= 1000 - 256 + 1);
    TEST_ASSERT_TRUE(hw.realMs() <= 1001.0);
}

// Back-to-back waits ending on timer wake-ups, as an idle node does all day: millis() must not gain the awake time
// between a wake-up and the next Stop (counted by SysTick and, without the edge wait, by the LPTIM again).
static void test_wait_repeatedFullStopsDoNotDrift()
{
    for (uint32_t seed = 1; seed <= 5; seed++) {
        std::mt19937 rng(seed);
        FakeHw hw(signaled, r32(rng) % UNITS_PER_TICK, r32(rng) % UNITS_PER_MS);
        for (int i = 0; i < 20000; i++) {
            TEST_ASSERT_FALSE(wait(hw, 2 + r32(rng) % 400, signaled));
            hw.unmaskIrqs();
            hw.advance(hw.now + r32(rng) % 300, true); // the loop's own work between waits
            hw.unmaskIrqs();
        }
        TEST_ASSERT_EQUAL_UINT32(0, hw.earlyStops);
        TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= 1.0);
    }
}

// Many early wake-ups at random phases: each is credited half its partial tick, so the error stays a zero-mean
// random walk (sigma = tick/sqrt(12) per wake-up) instead of always running slow.
static void test_wait_repeatedEarlyWakeupsStayUnbiased()
{
    for (uint32_t seed = 1; seed <= 5; seed++) {
        std::mt19937 rng(seed);
        FakeHw hw(signaled, r32(rng) % UNITS_PER_TICK);
        for (int i = 0; i < 20000; i++) {
            hw.signalAt.assign(1, hw.now + 3 * UNITS_PER_MS + r32(rng) % (200 * UNITS_PER_MS));
            const uint64_t deadlineUnits = hw.now + 300 * UNITS_PER_MS;
            const bool r = wait(hw, 300, signaled);
            TEST_ASSERT_TRUE(r);
            TEST_ASSERT_TRUE(hw.now < deadlineUnits);
            hw.unmaskIrqs();
        }
        const double sigma = (1000.0 / TICK_HZ) / std::sqrt(12.0) * std::sqrt((double)hw.earlyStops);
        TEST_ASSERT_TRUE(hw.earlyStops > 10000);
        TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= 2.0 + 5 * sigma);
    }
}

// Random mixes of deadlines, radio interrupts and Stop availability against the real-time oracle.
static void test_wait_randomizedSequencesKeepTheContract()
{
    for (uint32_t seed = 1; seed <= 10; seed++) {
        std::mt19937 rng(seed);
        FakeHw hw(signaled, r32(rng) % UNITS_PER_TICK, r32(rng) % UNITS_PER_MS);
        hw.tick = hw.tickBase = r32(rng); // anywhere, including near the wrap
        for (int i = 0; i < 5000; i++) {
            const uint32_t ms = r32(rng) % 3 == 0 ? r32(rng) % 5 : r32(rng) % 70000;
            hw.stopEnabled = r32(rng) % 4 != 0;
            const bool radio = r32(rng) % 2;
            const uint64_t at = hw.now + 1 + (uint64_t)(r32(rng) % (ms + 5)) * UNITS_PER_MS;
            hw.signalAt.assign(radio ? 1 : 0, at);
            const uint32_t startTick = hw.tick;
            const uint64_t startUnits = hw.now;
            const bool r = wait(hw, ms, signaled);
            hw.unmaskIrqs();
            TEST_ASSERT_FALSE(hw.masked);
            if (r) {
                TEST_ASSERT_TRUE(radio);
                TEST_ASSERT_TRUE(hw.now >= at);
                TEST_ASSERT_TRUE(hw.now - at <= UNITS_PER_MS); // seen within a SysTick
            } else {
                TEST_ASSERT_TRUE(hw.tick - startTick >= ms);
                TEST_ASSERT_TRUE(hw.tick - startTick <= ms + 1);
                // In real time, later only by what millis() had not yet credited: SysTick phase and Stop remainder
                // (each under 1 ms) and at most one early wake-up's half tick.
                TEST_ASSERT_TRUE(hw.now - startUnits <= ((uint64_t)ms + 3) * UNITS_PER_MS);
                TEST_ASSERT_TRUE(!radio || at > hw.now - UNITS_PER_MS);
            }
            signaled = false;
            hw.pendingSignal = false;
        }
        const double sigma = (1000.0 / TICK_HZ) / std::sqrt(12.0) * std::sqrt((double)hw.earlyStops);
        TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= 2.0 + 5 * sigma);
    }
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_stopTicksFor_shortWaitsSleepInstead);
    RUN_TEST(test_stopTicksFor_neverEndsAfterTheDeadline);
    RUN_TEST(test_stopTicksFor_clampsWithoutOverflow);
    RUN_TEST(test_ticksBetween_acrossCounterWrap);
    RUN_TEST(test_compareFor_staysBelowArr);
    RUN_TEST(test_tickToMs_hasNoDriftOverRandomSequences);
    RUN_TEST(test_wait_zeroDurationReturnsAtOnce);
    RUN_TEST(test_wait_signalRaisedBeforeIsConsumedWithoutSleeping);
    RUN_TEST(test_wait_sleepOnlyEndsAtTheDeadline);
    RUN_TEST(test_wait_radioInterruptDuringSleepEndsIt);
    RUN_TEST(test_wait_radioInterruptDuringStopEndsIt);
    RUN_TEST(test_wait_interruptJustBeforeSleepIsNotLost);
    RUN_TEST(test_wait_interruptJustBeforeMaskIsNotLost);
    RUN_TEST(test_wait_interruptDuringStopEntryAbandonsTheStop);
    RUN_TEST(test_wait_simultaneousTimerAndRadioWakeReportsTheSignal);
    RUN_TEST(test_wait_spuriousWakeupsDoNotEndTheWait);
    RUN_TEST(test_wait_failedStopArmingFallsBackToSleep);
    RUN_TEST(test_wait_maskedCallerKeepsBusyDelayAndMask);
    RUN_TEST(test_wait_longWaitIsSplitAndStaysOnTime);
    RUN_TEST(test_wait_acrossMillisWrap);
    RUN_TEST(test_wait_repeatedFullStopsDoNotDrift);
    RUN_TEST(test_wait_repeatedEarlyWakeupsStayUnbiased);
    RUN_TEST(test_wait_randomizedSequencesKeepTheContract);
    exit(UNITY_END());
}

void loop() {}
