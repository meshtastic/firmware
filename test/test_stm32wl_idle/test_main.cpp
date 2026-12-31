// Tests for the STM32WL main-loop idle wait in src/platform/stm32wl/idle-stm32wl.h: wait(), stopOnce(),
// startStopTimer(), stopPermitted() and the tick arithmetic, i.e. what InterruptableDelay::delay() (mainDelay) does on
// STM32WL.
//
// Why it is required: mainDelay.delay() is where the main loop sleeps until the scheduler's next deadline or until an
// interrupt hands it work. On STM32WL it used to be a busy delay() that ignored interrupt(). It now sleeps in WFI, or
// in Stop 0 timed by LPTIM1 where built with STM32WL_STOP0_IDLE; in Stop SysTick is frozen and millis() is advanced
// afterwards from the LPTIM count.
//
// The contract pinned here:
//   - a signal raised before or during the wait ends it and is consumed; one raised between the last check and the
//     WFI/Stop, or just before the mask, is not slept through;
//   - without a signal the wait ends on the first millis() tick at or past its deadline, across the millis() wrap, and a
//     Stop never ends after it. In real time that is at most 2 ms late: millis() itself trails real time by the SysTick
//     phase and the Stop remainder it is still carrying, each under 1 ms and neither growing;
//   - a caller that cannot be woken (PRIMASK, FAULTMASK or BASEPRI set, or handler mode) returns at once and is never
//     left spinning on a millis() that cannot advance;
//   - millis() is credited the measured time of every Stop and nothing else: no guessed fractions, no time counted by
//     both SysTick and the LPTIM. The error per Stop is bounded by one counter-poll period (READ_COST below), whatever
//     the phase or pattern of the wake-ups, so a run of N Stops is off by at most N poll periods plus the sub-ms
//     remainder still being carried;
//   - every CMP write lands (CMPOK) before the next, and CMP is never 0 or ARR, whose match RM0461 does not define;
//   - any timer start-up failure leaves the timers released, and any runtime timer failure leaves SysTick running and
//     falls back to WFI; a Stop whose LSE dies is ended by the LSI backstop within BACKSTOP_MS; a core that cannot
//     restore its clock is reset, and Stop stays off after that reset until power-on;
//   - the timers are only started once the policy first allows a Stop, and a stale CMPM from the old CMP does not
//     cut the next Stop short;
//   - releasing gives back only what start-up took, whichever step failed and however often it runs: an LSI already
//     running (IWDG included), the radio's EXTI line, an LPTIM or NVIC line someone else uses are left as found;
//   - Stop is not allowed while the serial API is enabled (the console UART is not a wake-up source).
//
// The regressions guarded, each shown against the first version of this code: a masked caller spinning forever in
// delay(); half a tick credited for every early wake-up (4096 immediate wake-ups credited a whole second); CMP = 0
// being programmed; timer start-up failures leaving the console UART moved and the timer half configured; a failed clock
// restore continuing on the wrong clock; Stop allowed with the serial API enabled.
//
// FakeHw models the hardware as the Cortex-M4 and LPTIM1 behave, in 1/65,536,000 s units: SysTick raising a pending
// interrupt every 1 ms of running, unfrozen time; WFI returning at once while an interrupt it can take is pending;
// interrupts serviced only when unmasked; BASEPRI-masked interrupts neither serviced nor waking WFI; the LPTIM counter
// as a function of real time; CMP writes landing three kernel cycles after they are made; and every counter read
// costing time. The production sequences in idle-stm32wl.h run on top of it, and its real time is the oracle.
#include "TestUtil.h"
#include "platform/stm32wl/idle-stm32wl.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <string>
#include <unity.h>
#include <vector>

using namespace stm32wlIdle;

namespace
{
constexpr uint64_t UNITS_PER_S = 65536000;
constexpr uint64_t UNITS_PER_MS = UNITS_PER_S / 1000;
constexpr uint64_t UNITS_PER_TICK = UNITS_PER_S / TICK_HZ;
constexpr uint64_t KERNEL_CYCLE = UNITS_PER_S / 32768; // LPTIM kernel clock: the LSE
constexpr uint64_t READ_COST = 20;                     // one counter read, ~0.3 us
constexpr uint64_t RESTORE_COST = 200;                 // HSI16 -> MSI switch, ~3 us
constexpr uint64_t NEVER = UINT64_MAX;

uint32_t r32(std::mt19937 &rng)
{
    return static_cast<uint32_t>(rng());
}

struct Irq {
    uint64_t at;
    bool signals; // the radio: its handler raises the signal; otherwise a quiet interrupt (UART byte, LPTIM match)
};

class FakeHw
{
  public:
    uint64_t now = 0;
    uint32_t tick = 0, tickBase = 0;
    uint64_t sysTickRun, sysTickRunAtStart;
    bool sysTickFrozen = false;
    uint64_t phase; // LPTIM tick grid offset against real time
    volatile bool *signal;
    TickToMs toMs;

    bool primask = false, faultmask = false, basepri = false, handlerMode = false;
    uint32_t pendingSysTicks = 0;
    bool pendingRadio = false, pendingQuiet = false, pendingTimer = false;
    std::vector<Irq> irqs;

    // LPTIM1 and the rest of the timer path
    bool counterRuns = true;
    uint64_t counterStopsAt = NEVER; // the LSE failing
    uint32_t cmp = 1, prevCmp = 1;
    uint64_t cmpLandsAt = 0;
    bool backstopRunning = true; // LPTIM3 on the LSI: keeps running if the LSE dies
    uint64_t backstopPhase = 12345;
    bool timerReset = false, timerConfigured = false, timerWake = false, timerReleased = false;
    bool stopEnabled = true;
    bool inStop = false;

    // Fault injection and hooks
    int failReadAfter = -1; // the Nth counter read from now on fails
    bool failReadAfterWake = false;
    bool failReload = false, failCmpOk = false, failStart = false, failBackstop = false, failRestore = false;
    bool failLsi = false;
    uint32_t timerStarts = 0;

    // Register-level state touched by start-up and release. Defaults are a booted node whose radio driver
    // (HAL_SUBGHZ_Init) has already unmasked EXTI line 44 and on which nothing else uses LPTIM1/3 or the LSI.
    bool lptimClock[LPTIM_COUNT] = {};
    uint32_t lptimResets[LPTIM_COUNT] = {};
    bool nvicEnabled[LPTIM_COUNT] = {};
    uint32_t nvicClears[LPTIM_COUNT] = {};
    bool extiUnmasked[WAKE_COUNT] = {false, false, true};
    bool lsi = false, lsiReadyOnly = false; // lsiReadyOnly: forced on by a running IWDG, LSION clear
    TimerClaim claim;
    bool raiseOnArm = false, raiseBeforeMask = false;

    // Observations
    bool resetRequested = false, hung = false;
    uint32_t hangs = 0;
    uint32_t sleeps = 0, stops = 0, faults = 0;
    std::vector<std::string> violations;

    FakeHw(volatile bool &s, uint64_t lptimPhase = 0, uint64_t sysTickPhase = 0)
        : sysTickRun(sysTickPhase), sysTickRunAtStart(sysTickPhase), phase(lptimPhase), signal(&s)
    {
        // Most tests start from timers that startStopTimer() has already brought up.
        for (uint8_t t = 0; t < LPTIM_COUNT; t++)
            lptimClock[t] = nvicEnabled[t] = claim.lptim[t] = claim.irq[t] = true;
        extiUnmasked[WAKE_LPTIM1] = extiUnmasked[WAKE_LPTIM3] = claim.line[WAKE_LPTIM1] = claim.line[WAKE_LPTIM3] = true;
        lsi = claim.lsi = true;
        timerConfigured = timerWake = true;
    }

    /// Before startStopTimer(): nothing of ours running; the radio's EXTI line as HAL_SUBGHZ_Init() left it.
    void fresh()
    {
        for (uint8_t t = 0; t < LPTIM_COUNT; t++)
            lptimClock[t] = nvicEnabled[t] = false;
        extiUnmasked[WAKE_LPTIM1] = extiUnmasked[WAKE_LPTIM3] = false;
        lsi = false;
        claim = TimerClaim();
        timerConfigured = timerWake = backstopRunning = false;
    }

    // ---- interface used by wait(), stopOnce() and startStopTimer() ----
    uint32_t millis() { return tick; }
    bool canSleep() { return !primask && !faultmask && !basepri && !handlerMode; }
    void maskIrqs()
    {
        if (raiseBeforeMask) {
            raiseBeforeMask = false;
            raise(true);
        }
        primask = true;
    }
    void unmaskIrqs()
    {
        primask = false;
        service();
    }
    void sleep()
    {
        sleeps++;
        if (wfiWakes())
            return;
        if (basepri || faultmask) { // nothing that is pending or due can be taken: WFI never returns
            hang();
            return;
        }
        advance(std::min({sysTickFrozen ? NEVER : now + (UNITS_PER_MS - sysTickRun), nextIrq(), nextMatch(), nextBackstop()}),
                false);
    }
    bool stopAllowed() { return stopEnabled; }

    bool readCounter(uint32_t &cnt)
    {
        advance(now + READ_COST, false);
        if (failReadAfter == 0) {
            failReadAfter = -1;
            return false;
        }
        if (failReadAfter > 0)
            failReadAfter--;
        cnt = counter();
        return true;
    }
    bool interruptPending() { return pendingSysTicks || pendingRadio || pendingQuiet || pendingTimer; }
    void freezeSysTick() { sysTickFrozen = true; }
    void thawSysTick() { sysTickFrozen = false; }
    bool armCompare(uint32_t value)
    {
        writeCompare(value);
        if (failCmpOk)
            return false;
        advance(cmpLandsAt, false); // spin on CMPOK
        pendingTimer = false;       // clear CMPOK and any CMPM from the old CMP, then the NVIC bit
        return true;
    }
    void enterStop()
    {
        if (!sysTickFrozen)
            violations.push_back("Stop entered with SysTick running (ES0506 2.2.9)");
        stops++;
        if (wfiWakes())
            return;
        inStop = true;
        const uint64_t until = std::min({nextIrq(), nextMatch(), nextBackstop()});
        if (until == NEVER)
            hang(); // nothing left that could wake the core
        else
            advance(until, false);
        inStop = false;
        if (failReadAfterWake)
            failReadAfter = 0;
    }
    void restoreClock()
    {
        advance(now + RESTORE_COST, false);
        if (failRestore)
            resetRequested = true; // NVIC_SystemReset() in production
    }
    void addMillis(uint32_t ms) { tick += ms; }
    TickToMs &tickToMs() { return toMs; }
    void stopFault()
    {
        faults++;
        stopEnabled = false;
        releaseStopTimers(*this, claim);
    }

    TimerClaim &timerClaim() { return claim; }
    bool lptimClocked(Lptim t) { return lptimClock[t]; }
    void acquireLptim(Lptim t)
    {
        if (lptimClock[t])
            violations.push_back("took over an LPTIM clocked by someone else");
        lptimClock[t] = true;
        lptimResets[t]++;
        if (t == LPTIM_1) {
            timerReset = true;
            timerStarts++;
        } else if (!lsi && !lsiReadyOnly) {
            violations.push_back("LPTIM3 clocked from an LSI that is off");
        }
    }
    void releaseLptim(Lptim t)
    {
        if (!lptimClock[t])
            violations.push_back("released an LPTIM that was never clocked");
        lptimClock[t] = false;
        lptimResets[t]++;
        if (t == LPTIM_1) {
            timerReleased = true;
            timerConfigured = false;
        } else {
            backstopRunning = false;
        }
    }
    void configureTimer() { timerConfigured = true; }
    bool setReload() { return !failReload; }
    bool startCounting() { return !failStart; }
    bool lsiOn() { return lsi || lsiReadyOnly; }
    bool startLsi()
    {
        lsi = true;
        return !failLsi;
    }
    void stopLsi() { lsi = false; }
    bool startBackstop()
    {
        backstopRunning = !failBackstop;
        return !failBackstop;
    }
    bool irqEnabled(Lptim t) { return nvicEnabled[t]; }
    void enableIrq(Lptim t) { nvicEnabled[t] = true; }
    void disableIrq(Lptim t) { nvicEnabled[t] = false; }
    void clearPendingIrq(Lptim t)
    {
        nvicClears[t]++;
        if (t == LPTIM_1)
            pendingTimer = false;
    }
    bool wakeLineUnmasked(WakeLine l) { return extiUnmasked[l]; }
    void unmaskWakeLine(WakeLine l)
    {
        extiUnmasked[l] = true;
        if (l == WAKE_LPTIM1)
            timerWake = true;
    }
    void maskWakeLine(WakeLine l)
    {
        extiUnmasked[l] = false;
        if (l == WAKE_LPTIM1)
            timerWake = false;
    }

    // ---- the model ----
    // Records a core that would never wake, then lets an hour pass so the test can end and report it.
    void hang()
    {
        if (hung && ++hangs > 10)
            TEST_FAIL_MESSAGE("the core can never wake and the wait never ends");
        hung = true;
        advance(now + 3600 * 1000 * UNITS_PER_MS, false);
        sysTickRun += 3600 * 1000 * UNITS_PER_MS;
        pendingSysTicks += 3600 * 1000;
    }

    uint64_t counterTime() const { return std::min(now, counterStopsAt); }
    uint32_t counter() const { return (uint32_t)(((counterTime() + phase) / UNITS_PER_TICK) & COUNTER_MASK); }

    void writeCompare(uint32_t value)
    {
        if (cmpLandsAt > now)
            violations.push_back("CMP written before the previous write's CMPOK (RM0461 26.4.11)");
        if (value == 0 || value == COUNTER_MASK)
            violations.push_back("CMP = 0 or ARR, whose match RM0461 does not define");
        prevCmp = cmp;
        cmp = value;
        cmpLandsAt = now + 3 * KERNEL_CYCLE;
        if (raiseOnArm) { // lands after stopOnce()'s pending check, before the Stop
            raiseOnArm = false;
            raise(true);
        }
    }

    // Next time the counter steps onto CMP after the write has landed.
    uint64_t nextMatch() const
    {
        if (!timerWake && !inStop)
            return NEVER;
        const uint64_t from = std::max(now, cmpLandsAt);
        if (from >= counterStopsAt)
            return NEVER;
        const uint64_t n0 = (from + phase) / UNITS_PER_TICK;
        uint64_t n = n0 + ((cmp - n0) & COUNTER_MASK);
        if (n == n0)
            n += COUNTER_MASK + 1;
        const uint64_t at = n * UNITS_PER_TICK - phase;
        return at >= counterStopsAt ? NEVER : at;
    }
    // A match on the old CMP while the new one is still landing.
    uint64_t staleMatch() const
    {
        if (now >= cmpLandsAt)
            return NEVER;
        const uint64_t n0 = (now + phase) / UNITS_PER_TICK;
        const uint64_t n = n0 + 1 + ((prevCmp - n0 - 1) & COUNTER_MASK);
        const uint64_t at = n * UNITS_PER_TICK - phase;
        return at <= cmpLandsAt && at < counterStopsAt ? at : NEVER;
    }
    uint64_t nextBackstop() const
    {
        if (!backstopRunning)
            return NEVER;
        const uint64_t period = (uint64_t)BACKSTOP_MS * UNITS_PER_MS;
        return ((now + backstopPhase) / period + 1) * period - backstopPhase;
    }
    uint64_t nextIrq() const
    {
        uint64_t next = NEVER;
        for (const Irq &i : irqs)
            if (i.at > now && i.at < next)
                next = i.at;
        return next;
    }
    void raise(bool signals)
    {
        if (signals)
            pendingRadio = true;
        else
            pendingQuiet = true;
        if (!primask)
            service();
    }
    // Under PRIMASK a pending interrupt still ends WFI; under BASEPRI/FAULTMASK (as modelled: every source masked) not.
    bool wfiWakes() const { return !basepri && !faultmask && (pendingSysTicks || pendingRadio || pendingQuiet || pendingTimer); }
    void service()
    {
        if (basepri || faultmask)
            return;
        tick += pendingSysTicks;
        pendingSysTicks = 0;
        if (pendingRadio)
            *signal = true;
        pendingRadio = pendingQuiet = pendingTimer = false;
    }
    void advance(uint64_t to, bool serviceAsWeGo)
    {
        if (to <= now)
            return;
        for (const Irq &i : irqs)
            if (i.at > now && i.at <= to)
                (i.signals ? pendingRadio : pendingQuiet) = true;
        const uint64_t m = nextMatch();
        if (m != NEVER && m <= to)
            pendingTimer = true;
        const uint64_t st = staleMatch();
        if (st != NEVER && st <= to)
            pendingTimer = true;
        const uint64_t b = nextBackstop();
        if (b != NEVER && b <= to)
            pendingQuiet = true;
        if (!sysTickFrozen && !inStop) {
            sysTickRun += to - now;
            pendingSysTicks += (uint32_t)(sysTickRun / UNITS_PER_MS);
            sysTickRun %= UNITS_PER_MS;
        }
        now = to;
        if (serviceAsWeGo && !primask)
            service();
    }
    // Time real time has run ahead of millis(), net of what is legitimately still being carried: SysTick's sub-ms
    // progress and the Stop conversion remainder.
    double millisError() const
    {
        return ((double)now + (double)sysTickRunAtStart - (double)sysTickRun) / UNITS_PER_MS - (uint32_t)(tick - tickBase) -
               (double)toMs.remainder() / TICK_HZ;
    }
    double realMs() const { return (double)now / UNITS_PER_MS; }
};

volatile bool signaled;

// The per-Stop error bound the contract above states: the entry and the exit edge are each seen within one read.
double stopErrorBoundMs(uint32_t stops)
{
    return (double)stops * READ_COST / UNITS_PER_MS + 1e-9;
}

void assertNoViolations(const FakeHw &hw)
{
    if (!hw.violations.empty())
        TEST_FAIL_MESSAGE(hw.violations.front().c_str());
    TEST_ASSERT_FALSE_MESSAGE(hw.hung, "a wait could not end");
}

// A wait ended by a radio interrupt that lands `delay` units after it starts.
bool waitForRadio(FakeHw &hw, uint32_t ms, uint64_t delay)
{
    hw.irqs.assign(1, Irq{hw.now + delay, true});
    const bool r = wait(hw, ms, signaled);
    hw.unmaskIrqs();
    signaled = false;
    return r;
}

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
    TEST_ASSERT_EQUAL_UINT32(0, stopTicksFor(1));
    TEST_ASSERT_TRUE(stopTicksFor(2) >= MIN_STOP_TICKS); // the 2 ms threshold
}

static void test_stopTicksFor_neverEndsAfterTheDeadline()
{
    for (uint32_t ms = 0; ms < 200000; ms++) {
        const uint64_t ticks = stopTicksFor(ms);
        TEST_ASSERT_TRUE(ticks * 1000 <= (uint64_t)ms * TICK_HZ);
        if (ticks && ticks < MAX_STOP_TICKS)
            TEST_ASSERT_TRUE((ticks + 1) * 1000 > (uint64_t)ms * TICK_HZ);
    }
}

static void test_stopTicksFor_clampsWithoutOverflow()
{
    TEST_ASSERT_EQUAL_UINT32(MAX_STOP_TICKS, stopTicksFor(UINT32_MAX));
    TEST_ASSERT_EQUAL_UINT32(MAX_STOP_TICKS, stopTicksFor(INT32_MAX)); // runOrDelay() with nothing scheduled
    TEST_ASSERT_TRUE(MAX_STOP_TICKS < COUNTER_MASK);
    TEST_ASSERT_TRUE(MIN_STOP_TICKS > EDGE_TICKS + 2);
}

static void test_ticksBetween_acrossCounterWrap()
{
    TEST_ASSERT_EQUAL_UINT32(10, ticksBetween(0xFFFA, 0x0004));
    TEST_ASSERT_EQUAL_UINT32(0, ticksBetween(0x1234, 0x1234));
    TEST_ASSERT_EQUAL_UINT32(COUNTER_MASK, ticksBetween(1, 0));
}

// RM0461 defines a match only for 0 < CMP < ARR: every edge and lead must stay inside, and never be later than asked.
static void test_compareFor_neverZeroOrArrAndNeverLate()
{
    for (uint32_t lead : {MIN_STOP_TICKS - EDGE_TICKS, 1000u, MAX_STOP_TICKS - EDGE_TICKS}) {
        for (uint32_t edge = 0; edge <= COUNTER_MASK; edge++) {
            const uint32_t cmp = compareFor(edge, lead);
            TEST_ASSERT_TRUE(cmp != 0 && cmp != COUNTER_MASK);
            const uint32_t got = ticksBetween(edge, cmp);
            TEST_ASSERT_TRUE(got <= lead && got + 2 >= lead);
        }
    }
}

// Exact rational conversion: every partial sum equals floor(total ticks * 1000 / TICK_HZ).
static void test_tickToMs_isExactOverRandomSequences()
{
    for (uint32_t seed = 1; seed <= 20; seed++) {
        std::mt19937 rng(seed);
        TickToMs conv;
        uint64_t ticks = 0, ms = 0;
        for (int i = 0; i < 20000; i++) {
            const uint32_t t = r32(rng) % (MAX_STOP_TICKS + 1);
            ticks += t;
            ms += conv.convert(t);
            TEST_ASSERT_EQUAL_UINT64(ticks * 1000 / TICK_HZ, ms);
        }
    }
}

// ---- Stop policy ----

// The console UART does not wake the core, so a byte arriving in Stop is lost: Stop must stay off whenever the serial
// API would act on such a byte, whether or not a client is connected yet (Web Serial sends no wake-up bytes).
static void test_stopPermitted_onlyWithSerialApiDisabled()
{
    StopConditions ok = {false, false, false, false, false, true};
    TEST_ASSERT_TRUE(stopPermitted(ok));
    StopConditions c = ok;
    c.serialApiEnabled = true;
    TEST_ASSERT_FALSE(stopPermitted(c));
    c = ok, c.debuggerAttached = true;
    TEST_ASSERT_FALSE(stopPermitted(c));
    c = ok, c.serialModuleEnabled = true;
    TEST_ASSERT_FALSE(stopPermitted(c));
    c = ok, c.consoleBusy = true;
    TEST_ASSERT_FALSE(stopPermitted(c));
    c = ok, c.otherUartEnabled = true;
    TEST_ASSERT_FALSE(stopPermitted(c));
    c = ok, c.sysclkIsMsi = false;
    TEST_ASSERT_FALSE(stopPermitted(c));
}

// ---- Callers that cannot be woken ----

// PRIMASK set: SysTick cannot be serviced, so millis() is frozen. Any wait timed by millis() would never end.
static void test_wait_primaskCallerReturnsWithoutSpinning()
{
    FakeHw hw(signaled);
    hw.primask = true;
    TEST_ASSERT_FALSE(wait(hw, 50, signaled));
    TEST_ASSERT_FALSE(hw.hung);
    TEST_ASSERT_TRUE(hw.primask); // left as found
    TEST_ASSERT_EQUAL_UINT32(0, hw.sleeps + hw.stops);
}

// BASEPRI/FAULTMASK block SysTick too, and unlike PRIMASK stop pending interrupts from ending WFI; handler mode blocks
// SysTick when it runs at the same or higher priority.
static void test_wait_otherwiseMaskedCallersReturnWithoutSleeping()
{
    for (int which = 0; which < 3; which++) {
        FakeHw hw(signaled);
        hw.basepri = which == 0;
        hw.faultmask = which == 1;
        hw.handlerMode = which == 2;
        TEST_ASSERT_FALSE(wait(hw, 50, signaled));
        TEST_ASSERT_FALSE(hw.hung);
        TEST_ASSERT_FALSE(hw.primask);
        TEST_ASSERT_EQUAL_UINT32(0, hw.sleeps + hw.stops);
    }
}

// ---- The wait loop ----

static void test_wait_zeroDurationReturnsAtOnce()
{
    FakeHw hw(signaled);
    TEST_ASSERT_FALSE(wait(hw, 0, signaled));
    TEST_ASSERT_EQUAL_UINT32(0, hw.sleeps + hw.stops);
    TEST_ASSERT_FALSE(hw.primask);
}

static void test_wait_signalRaisedBeforeIsConsumedWithoutSleeping()
{
    FakeHw hw(signaled);
    signaled = true;
    TEST_ASSERT_TRUE(wait(hw, 1000, signaled));
    TEST_ASSERT_FALSE(signaled);
    TEST_ASSERT_EQUAL_UINT32(0, hw.sleeps + hw.stops);
}

static void test_wait_sleepOnlyEndsAtTheDeadline()
{
    for (uint32_t ms : {1u, 2u, 3u, 7u, 250u, 1000u}) {
        FakeHw hw(signaled, 0, 777);
        hw.stopEnabled = false;
        TEST_ASSERT_FALSE(wait(hw, ms, signaled));
        TEST_ASSERT_EQUAL_UINT32(ms, hw.tick);
        TEST_ASSERT_TRUE(hw.realMs() <= ms + 1.0);
        TEST_ASSERT_EQUAL_UINT32(0, hw.stops);
        assertNoViolations(hw);
    }
}

static void test_wait_radioDuringSleepOrStopEndsIt()
{
    for (bool stop : {false, true}) {
        FakeHw hw(signaled, 333);
        hw.stopEnabled = stop;
        TEST_ASSERT_TRUE(waitForRadio(hw, 5000, 4321 * UNITS_PER_MS + 17));
        TEST_ASSERT_TRUE(hw.realMs() < 4321.1);
        TEST_ASSERT_TRUE(stop == (hw.stops > 0));
        TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
        assertNoViolations(hw);
    }
}

// Raised after the signaled check (on the counter read before the Stop) or just before the mask: neither is lost.
static void test_wait_interruptsAroundTheCheckAreNotLost()
{
    for (bool stop : {false, true}) {
        FakeHw hw(signaled, 500);
        hw.stopEnabled = stop;
        hw.raiseBeforeMask = true;
        TEST_ASSERT_TRUE(wait(hw, 10000, signaled));
        TEST_ASSERT_TRUE(hw.realMs() < 0.01);

        FakeHw hw2(signaled, 500);
        hw2.stopEnabled = stop;
        hw2.irqs.assign(1, Irq{1, true}); // pending under the mask before the WFI/Stop
        signaled = false;
        TEST_ASSERT_TRUE(wait(hw2, 10000, signaled));
        TEST_ASSERT_TRUE(hw2.realMs() < 0.1);
        assertNoViolations(hw2);
    }
}

// The radio interrupt arriving after stopOnce()'s pending check, while the CMP write is landing: the Stop returns at
// once, and millis() is credited only the time that really passed.
static void test_stopOnce_interruptBeforeStopEntryCreditsOnlyRealTime()
{
    FakeHw hw(signaled, 1234);
    hw.raiseOnArm = true;
    TEST_ASSERT_TRUE(wait(hw, 10000, signaled));
    TEST_ASSERT_EQUAL_UINT32(1, hw.stops);
    TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(1));
    assertNoViolations(hw);
}

// Finding 2's case: 4096 wake-ups that come back before the counter has moved on. 4096 half ticks at 2048 Hz would be
// a whole second of time that never passed.
static void test_stopOnce_4096ImmediateWakeupsAddNoTime()
{
    FakeHw hw(signaled, 777);
    for (int i = 0; i < 4096; i++) {
        hw.raiseOnArm = true;
        TEST_ASSERT_TRUE(wait(hw, 10000, signaled));
        hw.unmaskIrqs();
        signaled = false;
    }
    TEST_ASSERT_EQUAL_UINT32(4096, hw.stops);
    TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
    assertNoViolations(hw);
}

static void test_stopOnce_100000ImmediateWakeupsAddNoTime()
{
    FakeHw hw(signaled, 3);
    for (int i = 0; i < 100000; i++) {
        hw.raiseOnArm = true;
        wait(hw, 10000, signaled);
        hw.unmaskIrqs();
        signaled = false;
    }
    TEST_ASSERT_EQUAL_UINT32(100000, hw.stops);
    TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
    assertNoViolations(hw);
}

// Radio interrupts at a fixed offset from a counter edge, each ending a Stop: the offsets an averaging scheme gets most
// wrong (just after an edge, just before one) must be exact too.
static void test_stopOnce_phaseLockedWakeupsDoNotDrift()
{
    for (uint64_t offset : {uint64_t(1), uint64_t(5), UNITS_PER_TICK / 2, UNITS_PER_TICK - 5, UNITS_PER_TICK - 1}) {
        FakeHw hw(signaled, 0);
        for (int i = 0; i < 5000; i++) {
            // The radio fires `offset` after an edge some 5-20 ms ahead.
            const uint64_t edgeAhead = ((hw.now / UNITS_PER_TICK) + 200 + (i % 500)) * UNITS_PER_TICK;
            TEST_ASSERT_TRUE(waitForRadio(hw, 30000, edgeAhead + offset - hw.now));
        }
        TEST_ASSERT_TRUE(hw.stops >= 5000);
        TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
        assertNoViolations(hw);
    }
}

// A radio interrupt with a period that is an exact multiple of the tick, as a synchronous transmitter would produce.
static void test_stopOnce_periodicRadioInterruptsDoNotDrift()
{
    FakeHw hw(signaled, 999);
    const uint64_t period = 3277 * UNITS_PER_TICK; // ~100 ms
    uint64_t next = period;
    for (int i = 0; i < 20000; i++) {
        hw.irqs.assign(1, Irq{next, true});
        TEST_ASSERT_TRUE(wait(hw, 60000, signaled));
        hw.unmaskIrqs();
        signaled = false;
        next += period;
    }
    TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
    assertNoViolations(hw);
}

static void test_stopOnce_alternatingEarlyAndFullWakeups()
{
    FakeHw hw(signaled, 42, 100);
    for (int i = 0; i < 20000; i++) {
        if (i % 2)
            TEST_ASSERT_FALSE(wait(hw, 50, signaled)); // runs to the timer
        else
            TEST_ASSERT_TRUE(waitForRadio(hw, 50, 20 * UNITS_PER_MS + 7));
        hw.unmaskIrqs();
    }
    TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
    assertNoViolations(hw);
}

// Back-to-back timer wake-ups for long enough to wrap the 16-bit counter many times over.
static void test_stopOnce_longRunAcrossManyCounterWraps()
{
    for (uint32_t seed = 1; seed <= 3; seed++) {
        std::mt19937 rng(seed);
        FakeHw hw(signaled, r32(rng) % UNITS_PER_TICK, r32(rng) % UNITS_PER_MS);
        for (int i = 0; i < 2000; i++) {
            TEST_ASSERT_FALSE(wait(hw, 2 + r32(rng) % 5000, signaled));
            hw.advance(hw.now + r32(rng) % (2 * UNITS_PER_MS), true); // the loop's own work between waits
        }
        TEST_ASSERT_TRUE(hw.realMs() > 50.0 * (COUNTER_MASK + 1) * 1000 / TICK_HZ); // at least 50 counter wraps
        TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
        assertNoViolations(hw);
    }
}

// From the call to the return - entry edge, CMPOK, Stop, clock restore and exit edge included - a Stop never takes
// longer than the ticks it was given, at any counter phase, so wait() never sleeps past its deadline.
static void test_stopOnce_neverOutlastsItsBudget()
{
    for (uint32_t ticks : {MIN_STOP_TICKS, 100u, 5000u, MAX_STOP_TICKS}) {
        for (uint64_t phase = 0; phase < UNITS_PER_TICK; phase += UNITS_PER_TICK / 16) {
            FakeHw hw(signaled, phase);
            hw.primask = true;
            const uint64_t start = hw.now;
            TEST_ASSERT_TRUE(stopOnce(hw, ticks));
            TEST_ASSERT_TRUE(hw.now - start <= (uint64_t)ticks * UNITS_PER_TICK);
            assertNoViolations(hw);
        }
    }
}

static void test_wait_longWaitIsSplitAndStaysOnTime()
{
    FakeHw hw(signaled, 999);
    const uint32_t ms = 10 * 60 * 1000;
    TEST_ASSERT_FALSE(wait(hw, ms, signaled));
    TEST_ASSERT_TRUE(hw.stops >= ms / (MAX_STOP_TICKS * 1000 / TICK_HZ));
    TEST_ASSERT_TRUE(hw.tick >= ms);
    TEST_ASSERT_TRUE(hw.realMs() <= ms + 2.0); // millis() carries < 1 ms of SysTick phase and < 1 ms of Stop remainder
    TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
    assertNoViolations(hw);
}

static void test_wait_acrossMillisWrap()
{
    FakeHw hw(signaled);
    hw.tick = hw.tickBase = 0xFFFFFF00;
    TEST_ASSERT_FALSE(wait(hw, 1000, signaled));
    TEST_ASSERT_TRUE(hw.tick >= 1000 - 256 && hw.tick <= 1000 - 256 + 1);
    TEST_ASSERT_TRUE(hw.realMs() <= 1001.0);
}

static void test_wait_spuriousWakeupsDoNotEndTheWait()
{
    FakeHw hw(signaled);
    for (uint64_t t = 1; t < 500; t += 37)
        hw.irqs.push_back(Irq{t * UNITS_PER_MS + 11, false});
    TEST_ASSERT_FALSE(wait(hw, 500, signaled));
    TEST_ASSERT_TRUE(hw.tick >= 500 && hw.realMs() <= 502.0);
    assertNoViolations(hw);
}

// Random mixes of deadlines, radio interrupts and Stop availability against the real-time oracle.
static void test_wait_randomizedSequencesKeepTheContract()
{
    for (uint32_t seed = 1; seed <= 10; seed++) {
        std::mt19937 rng(seed);
        FakeHw hw(signaled, r32(rng) % UNITS_PER_TICK, r32(rng) % UNITS_PER_MS);
        hw.tick = hw.tickBase = r32(rng);
        for (int i = 0; i < 3000; i++) {
            const uint32_t ms = r32(rng) % 3 == 0 ? r32(rng) % 5 : r32(rng) % 70000;
            hw.stopEnabled = r32(rng) % 4 != 0;
            const bool radio = r32(rng) % 2;
            const uint64_t at = hw.now + 1 + (uint64_t)(r32(rng) % (ms + 5)) * UNITS_PER_MS;
            hw.irqs.assign(radio ? 1 : 0, Irq{at, true});
            const uint32_t startTick = hw.tick;
            const uint64_t startUnits = hw.now;
            const bool r = wait(hw, ms, signaled);
            hw.unmaskIrqs();
            TEST_ASSERT_FALSE(hw.primask);
            if (r) {
                TEST_ASSERT_TRUE(radio && hw.now >= at && hw.now - at <= UNITS_PER_MS);
            } else {
                TEST_ASSERT_TRUE(hw.tick - startTick >= ms && hw.tick - startTick <= ms + 1);
                // Later in real time only by what millis() still carries: SysTick phase and Stop remainder, each < 1 ms.
                TEST_ASSERT_TRUE(hw.now - startUnits <= ((uint64_t)ms + 2) * UNITS_PER_MS);
                TEST_ASSERT_TRUE(!radio || at > hw.now - UNITS_PER_MS);
            }
            signaled = false;
        }
        TEST_ASSERT_TRUE(std::fabs(hw.millisError()) <= stopErrorBoundMs(hw.stops));
        assertNoViolations(hw);
    }
}

// ---- Timer start-up and failure paths ----

static void test_startStopTimer_failuresReleaseEverything()
{
    for (int failure = 0; failure < 4; failure++) {
        FakeHw hw(signaled);
        hw.fresh();
        hw.failReload = failure == 0;
        hw.failCmpOk = failure == 1;
        hw.failStart = failure == 2;
        hw.failBackstop = failure == 3;
        TEST_ASSERT_FALSE(startStopTimer(hw, hw.claim));
        TEST_ASSERT_TRUE(hw.timerReleased);
        TEST_ASSERT_FALSE(hw.timerWake);
        TEST_ASSERT_FALSE(hw.timerConfigured);
        TEST_ASSERT_FALSE(hw.backstopRunning);
    }
    FakeHw hw(signaled);
    hw.fresh();
    TEST_ASSERT_TRUE(startStopTimer(hw, hw.claim));
    TEST_ASSERT_TRUE(hw.timerWake && !hw.timerReleased);
}

// A counter read failing before or after a Stop, a CMP write that never lands, or the LSE stopping while asleep:
// SysTick is running again, the timer is released, Stop is off and the wait still ends on time in WFI.
static void test_stopOnce_runtimeFaultsFallBackToSleep()
{
    for (int failure = 0; failure < 4; failure++) {
        FakeHw hw(signaled, 77);
        if (failure == 0)
            hw.failReadAfter = 0; // the first read of the first Stop
        if (failure == 1)
            hw.failCmpOk = true;
        if (failure == 2)
            hw.failReadAfterWake = true;
        if (failure == 3)
            hw.counterStopsAt = 300 * UNITS_PER_MS; // the LSE dies mid-Stop and nothing else will wake the core
        TEST_ASSERT_FALSE(wait(hw, 1000, signaled));
        TEST_ASSERT_FALSE(hw.sysTickFrozen);
        TEST_ASSERT_EQUAL_UINT32(1, hw.faults);
        TEST_ASSERT_TRUE(hw.timerReleased && !hw.stopEnabled);
        TEST_ASSERT_TRUE(hw.sleeps > 0);
        TEST_ASSERT_TRUE(hw.tick >= 1000);
        // Ended by the LSI backstop at worst: the lost Stop is at most one backstop period.
        TEST_ASSERT_TRUE(hw.realMs() <= 1000.0 + BACKSTOP_MS + 10);
        assertNoViolations(hw);
    }
}

// A node whose policy never allows Stop (serial API on, the default) never starts the timers or the LSI; they start
// the first time the policy allows a Stop, and a start-up failure is final until reset.
static void test_stopAvailable_startsTimersOnlyWhenAllowed()
{
    StopConditions serialOn = {false, true, false, false, false, true};
    StopConditions serialOff = {false, false, false, false, false, true};
    FakeHw hw(signaled);
    hw.fresh();
    StopState state = StopState::NotStarted;
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_FALSE(stopAvailable(hw, state, serialOn));
    TEST_ASSERT_TRUE(state == StopState::NotStarted);
    TEST_ASSERT_EQUAL_UINT32(0, hw.timerStarts);
    TEST_ASSERT_FALSE(hw.timerConfigured || hw.backstopRunning);

    TEST_ASSERT_TRUE(stopAvailable(hw, state, serialOff));
    TEST_ASSERT_TRUE(state == StopState::Running && hw.timerWake && hw.backstopRunning);
    TEST_ASSERT_TRUE(stopAvailable(hw, state, serialOff));
    TEST_ASSERT_EQUAL_UINT32(1, hw.timerStarts);
    TEST_ASSERT_FALSE(stopAvailable(hw, state, serialOn)); // policy still rules once running

    FakeHw bad(signaled);
    bad.fresh();
    bad.failBackstop = true;
    StopState s2 = StopState::NotStarted;
    TEST_ASSERT_FALSE(stopAvailable(bad, s2, serialOff));
    TEST_ASSERT_TRUE(s2 == StopState::Released && bad.timerReleased);
    TEST_ASSERT_FALSE(stopAvailable(bad, s2, serialOff));
    TEST_ASSERT_EQUAL_UINT32(1, bad.timerStarts); // never retried

    StopState s3 = StopState::Unavailable;
    TEST_ASSERT_FALSE(stopAvailable(hw, s3, serialOff));
}

// After the reset that follows a failed clock restore, the next boots keep Stop off (no reset loop) until power-on.
static void test_initialStopState_clockFaultKeepsStopOff()
{
    TEST_ASSERT_TRUE(initialStopState(true, true, false) == StopState::NotStarted);
    TEST_ASSERT_TRUE(initialStopState(true, true, true) == StopState::Unavailable);
    TEST_ASSERT_TRUE(initialStopState(false, true, false) == StopState::Unavailable);
    TEST_ASSERT_TRUE(initialStopState(true, false, false) == StopState::Unavailable);
}

// The old CMP matching while the new one lands sets CMPM; armCompare() clears it, so the Stop is not cut short, and the
// new match still ends the Stop on time.
static void test_stopOnce_staleCompareMatchDuringProgrammingIsCleared()
{
    for (uint32_t ahead = 1; ahead <= 3; ahead++) {
        FakeHw hw(signaled, 500);
        hw.backstopRunning = false;
        hw.primask = true;
        // Put the old CMP just ahead of where the entry edge will be, inside the CMPOK window.
        const uint32_t entry = (hw.counter() + 1) & COUNTER_MASK;
        hw.cmp = (entry + ahead) & COUNTER_MASK;
        const uint64_t start = hw.now;
        TEST_ASSERT_TRUE(stopOnce(hw, 1000));
        TEST_ASSERT_TRUE(hw.now - start >= (uint64_t)(1000 - EDGE_TICKS - 2) * UNITS_PER_TICK); // not cut short
        TEST_ASSERT_TRUE(hw.now - start <= (uint64_t)1000 * UNITS_PER_TICK);
        assertNoViolations(hw);
    }
}

static void test_stopOnce_clockRestoreFailureResets()
{
    FakeHw hw(signaled);
    hw.failRestore = true;
    hw.irqs.push_back(Irq{5 * UNITS_PER_MS, true});
    wait(hw, 1000, signaled);
    TEST_ASSERT_TRUE(hw.resetRequested);
}

// ---- Resource ownership: release gives back only what start-up took ----

enum StartFailure { FAIL_NONE, FAIL_RELOAD, FAIL_COMPARE, FAIL_COUNTER, FAIL_LSI, FAIL_BACKSTOP };

static void injectStartFailure(FakeHw &hw, StartFailure f)
{
    hw.failReload = f == FAIL_RELOAD;
    hw.failCmpOk = f == FAIL_COMPARE;
    hw.failStart = f == FAIL_COUNTER;
    hw.failLsi = f == FAIL_LSI;
    hw.failBackstop = f == FAIL_BACKSTOP;
}

// Nothing of ours left behind: both timers unclocked, NVIC lines and LPTIM wake lines as before, no violations.
static void assertTimersReleased(const FakeHw &hw)
{
    TEST_ASSERT_FALSE(hw.lptimClock[LPTIM_1] || hw.lptimClock[LPTIM_3]);
    TEST_ASSERT_FALSE(hw.nvicEnabled[LPTIM_1] || hw.nvicEnabled[LPTIM_3]);
    TEST_ASSERT_FALSE(hw.extiUnmasked[WAKE_LPTIM1] || hw.extiUnmasked[WAKE_LPTIM3]);
    TEST_ASSERT_FALSE(hw.backstopRunning);
    assertNoViolations(hw);
}

// An LSI that was already running (another user, or IWDG forcing it with LSION clear) stays on whatever fails.
static void test_ownership_lsiAlreadyOnIsNeverStopped()
{
    for (int forced = 0; forced < 2; forced++) {
        for (int f = FAIL_NONE; f <= FAIL_BACKSTOP; f++) {
            if (f == FAIL_LSI)
                continue; // an LSI already on is not started
            FakeHw hw(signaled);
            hw.fresh();
            hw.lsi = !forced;
            hw.lsiReadyOnly = forced;
            injectStartFailure(hw, StartFailure(f));
            TEST_ASSERT_EQUAL(f == FAIL_NONE, startStopTimer(hw, hw.claim));
            if (f == FAIL_NONE)
                releaseStopTimers(hw, hw.claim);
            TEST_ASSERT_TRUE(hw.lsiOn());
            TEST_ASSERT_EQUAL(!forced, hw.lsi); // LSION untouched
            assertTimersReleased(hw);
        }
    }
}

// An LSI that was off is started for the backstop and stopped again on release, including when it never got ready.
static void test_ownership_lsiInitiallyOffIsStoppedAgain()
{
    for (int f = FAIL_NONE; f <= FAIL_BACKSTOP; f++) {
        FakeHw hw(signaled);
        hw.fresh();
        injectStartFailure(hw, StartFailure(f));
        const bool ok = startStopTimer(hw, hw.claim);
        TEST_ASSERT_EQUAL(f == FAIL_NONE, ok);
        if (ok) {
            TEST_ASSERT_TRUE(hw.lsi && hw.backstopRunning);
            releaseStopTimers(hw, hw.claim);
        }
        TEST_ASSERT_FALSE(hw.lsi);
        assertTimersReleased(hw);
    }
}

// Failures before the backstop: LPTIM3 is never clocked, reset or released, and its NVIC line is never touched.
static void test_ownership_earlyFailuresNeverTouchLptim3()
{
    const StartFailure early[] = {FAIL_RELOAD, FAIL_COMPARE, FAIL_COUNTER, FAIL_LSI};
    for (StartFailure f : early) {
        FakeHw hw(signaled);
        hw.fresh();
        hw.lsi = f != FAIL_LSI; // already on, except where its start is the failure
        injectStartFailure(hw, f);
        TEST_ASSERT_FALSE(startStopTimer(hw, hw.claim));
        TEST_ASSERT_EQUAL_UINT32(0, hw.lptimResets[LPTIM_3]);
        TEST_ASSERT_EQUAL_UINT32(0, hw.nvicClears[LPTIM_3]);
        TEST_ASSERT_EQUAL_UINT32(2, hw.lptimResets[LPTIM_1]); // acquired, then released
        TEST_ASSERT_EQUAL(f != FAIL_LSI, hw.lsi);
        assertTimersReleased(hw);
    }
}

// One early start-up failure: the radio line HAL_SUBGHZ_Init() unmasked stays unmasked, a running LSI keeps running,
// LPTIM1 is given back and LPTIM3 never touched.
static void checkEarlyFailure(StartFailure f)
{
    FakeHw hw(signaled);
    hw.fresh();
    hw.lsi = true;
    injectStartFailure(hw, f);
    TEST_ASSERT_FALSE(startStopTimer(hw, hw.claim));
    TEST_ASSERT_TRUE(hw.extiUnmasked[WAKE_RADIO] && hw.lsi);
    TEST_ASSERT_FALSE(hw.timerConfigured);
    TEST_ASSERT_EQUAL_UINT32(0, hw.lptimResets[LPTIM_3]);
    assertTimersReleased(hw);
}

static void test_ownership_reloadFailure()
{
    checkEarlyFailure(FAIL_RELOAD);
}

static void test_ownership_compareProgrammingFailure()
{
    checkEarlyFailure(FAIL_COMPARE);
}

static void test_ownership_counterStartFailure()
{
    checkEarlyFailure(FAIL_COUNTER);
}

// A backstop that does not start: LPTIM3 was clocked by us, so it is reset and unclocked again, with the LSI.
static void test_ownership_backstopFailureReleasesLptim3()
{
    FakeHw hw(signaled);
    hw.fresh();
    hw.failBackstop = true;
    TEST_ASSERT_FALSE(startStopTimer(hw, hw.claim));
    TEST_ASSERT_EQUAL_UINT32(2, hw.lptimResets[LPTIM_3]);
    TEST_ASSERT_EQUAL_UINT32(1, hw.nvicClears[LPTIM_3]);
    TEST_ASSERT_FALSE(hw.lsi);
    TEST_ASSERT_TRUE(hw.extiUnmasked[WAKE_RADIO]);
    assertTimersReleased(hw);
}

// Radio EXTI line: left alone when already unmasked (the normal case); unmasked and masked again only when it was ours.
static void test_ownership_radioLineKeepsItsPriorState()
{
    for (int pre = 0; pre < 2; pre++) {
        FakeHw hw(signaled);
        hw.fresh();
        hw.extiUnmasked[WAKE_RADIO] = pre;
        TEST_ASSERT_TRUE(startStopTimer(hw, hw.claim));
        TEST_ASSERT_TRUE(hw.extiUnmasked[WAKE_RADIO]); // a Stop wake-up source while running
        TEST_ASSERT_EQUAL(!pre, hw.claim.line[WAKE_RADIO]);
        releaseStopTimers(hw, hw.claim);
        TEST_ASSERT_EQUAL(pre, hw.extiUnmasked[WAKE_RADIO]);
        assertTimersReleased(hw);
    }
}

// A timer someone else already clocks (or an NVIC line already enabled) is not taken over or reset.
static void test_ownership_foreignTimersAndIrqsAreLeftAlone()
{
    for (int t = 0; t < LPTIM_COUNT; t++) {
        FakeHw hw(signaled);
        hw.fresh();
        hw.lsi = true;
        hw.lptimClock[t] = true;
        TEST_ASSERT_FALSE(startStopTimer(hw, hw.claim));
        TEST_ASSERT_TRUE(hw.lptimClock[t]);
        TEST_ASSERT_EQUAL_UINT32(0, hw.lptimResets[LPTIM_1] + hw.lptimResets[LPTIM_3]);
        TEST_ASSERT_TRUE(hw.lsi && hw.extiUnmasked[WAKE_RADIO]);
        assertNoViolations(hw);
    }
    FakeHw hw(signaled);
    hw.fresh();
    hw.nvicEnabled[LPTIM_3] = true;
    TEST_ASSERT_TRUE(startStopTimer(hw, hw.claim));
    releaseStopTimers(hw, hw.claim);
    TEST_ASSERT_TRUE(hw.nvicEnabled[LPTIM_3]);
    TEST_ASSERT_FALSE(hw.nvicEnabled[LPTIM_1]);
    assertNoViolations(hw);
}

// Releasing twice (a start-up failure, then a later fault path, or two faults) changes nothing the second time.
static void test_ownership_repeatedReleaseIsIdempotent()
{
    for (int f = FAIL_NONE; f <= FAIL_BACKSTOP; f++) {
        FakeHw hw(signaled);
        hw.fresh();
        injectStartFailure(hw, StartFailure(f));
        if (startStopTimer(hw, hw.claim))
            releaseStopTimers(hw, hw.claim);
        const uint32_t r1 = hw.lptimResets[LPTIM_1], r3 = hw.lptimResets[LPTIM_3];
        const uint32_t c1 = hw.nvicClears[LPTIM_1], c3 = hw.nvicClears[LPTIM_3];
        hw.lsi = true;                       // someone else starts the LSI afterwards ...
        hw.extiUnmasked[WAKE_LPTIM1] = true; // ... or unmasks a line
        releaseStopTimers(hw, hw.claim);
        releaseStopTimers(hw, hw.claim);
        TEST_ASSERT_TRUE(hw.lsi && hw.extiUnmasked[WAKE_LPTIM1] && hw.extiUnmasked[WAKE_RADIO]);
        TEST_ASSERT_EQUAL_UINT32(r1, hw.lptimResets[LPTIM_1]);
        TEST_ASSERT_EQUAL_UINT32(r3, hw.lptimResets[LPTIM_3]);
        TEST_ASSERT_EQUAL_UINT32(c1, hw.nvicClears[LPTIM_1]);
        TEST_ASSERT_EQUAL_UINT32(c3, hw.nvicClears[LPTIM_3]);
        assertNoViolations(hw);
    }
}

// A runtime fault after a good start-up (here a counter read failing in a Stop) releases only what start-up took:
// the radio keeps its EXTI line, a pre-existing LSI keeps running, and the wait still ends on time in Sleep.
static void test_ownership_runtimeFaultReleasesOnlyOwnResources()
{
    for (int lsiBefore = 0; lsiBefore < 2; lsiBefore++) {
        FakeHw hw(signaled, 77);
        hw.fresh();
        hw.lsi = lsiBefore;
        StopState state = StopState::NotStarted;
        const StopConditions allowed = {false, false, false, false, false, true};
        TEST_ASSERT_TRUE(stopAvailable(hw, state, allowed));
        hw.failReadAfter = 0;
        TEST_ASSERT_FALSE(wait(hw, 1000, signaled));
        TEST_ASSERT_EQUAL_UINT32(1, hw.faults);
        TEST_ASSERT_TRUE(hw.extiUnmasked[WAKE_RADIO]);
        TEST_ASSERT_EQUAL(lsiBefore, hw.lsi);
        TEST_ASSERT_TRUE(hw.tick >= 1000 && hw.sleeps > 0);
        assertTimersReleased(hw);
        // The radio still wakes a later wait.
        hw.irqs.push_back(Irq{hw.now + 50 * UNITS_PER_MS, true});
        TEST_ASSERT_TRUE(wait(hw, 1000, signaled));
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
    RUN_TEST(test_compareFor_neverZeroOrArrAndNeverLate);
    RUN_TEST(test_tickToMs_isExactOverRandomSequences);
    RUN_TEST(test_stopPermitted_onlyWithSerialApiDisabled);
    RUN_TEST(test_wait_primaskCallerReturnsWithoutSpinning);
    RUN_TEST(test_wait_otherwiseMaskedCallersReturnWithoutSleeping);
    RUN_TEST(test_wait_zeroDurationReturnsAtOnce);
    RUN_TEST(test_wait_signalRaisedBeforeIsConsumedWithoutSleeping);
    RUN_TEST(test_wait_sleepOnlyEndsAtTheDeadline);
    RUN_TEST(test_wait_radioDuringSleepOrStopEndsIt);
    RUN_TEST(test_wait_interruptsAroundTheCheckAreNotLost);
    RUN_TEST(test_stopOnce_interruptBeforeStopEntryCreditsOnlyRealTime);
    RUN_TEST(test_stopOnce_4096ImmediateWakeupsAddNoTime);
    RUN_TEST(test_stopOnce_100000ImmediateWakeupsAddNoTime);
    RUN_TEST(test_stopOnce_phaseLockedWakeupsDoNotDrift);
    RUN_TEST(test_stopOnce_periodicRadioInterruptsDoNotDrift);
    RUN_TEST(test_stopOnce_alternatingEarlyAndFullWakeups);
    RUN_TEST(test_stopOnce_longRunAcrossManyCounterWraps);
    RUN_TEST(test_stopOnce_neverOutlastsItsBudget);
    RUN_TEST(test_wait_longWaitIsSplitAndStaysOnTime);
    RUN_TEST(test_wait_acrossMillisWrap);
    RUN_TEST(test_wait_spuriousWakeupsDoNotEndTheWait);
    RUN_TEST(test_wait_randomizedSequencesKeepTheContract);
    RUN_TEST(test_startStopTimer_failuresReleaseEverything);
    RUN_TEST(test_stopOnce_runtimeFaultsFallBackToSleep);
    RUN_TEST(test_stopOnce_clockRestoreFailureResets);
    RUN_TEST(test_stopAvailable_startsTimersOnlyWhenAllowed);
    RUN_TEST(test_initialStopState_clockFaultKeepsStopOff);
    RUN_TEST(test_stopOnce_staleCompareMatchDuringProgrammingIsCleared);
    RUN_TEST(test_ownership_lsiAlreadyOnIsNeverStopped);
    RUN_TEST(test_ownership_lsiInitiallyOffIsStoppedAgain);
    RUN_TEST(test_ownership_earlyFailuresNeverTouchLptim3);
    RUN_TEST(test_ownership_reloadFailure);
    RUN_TEST(test_ownership_compareProgrammingFailure);
    RUN_TEST(test_ownership_counterStartFailure);
    RUN_TEST(test_ownership_backstopFailureReleasesLptim3);
    RUN_TEST(test_ownership_radioLineKeepsItsPriorState);
    RUN_TEST(test_ownership_foreignTimersAndIrqsAreLeftAlone);
    RUN_TEST(test_ownership_repeatedReleaseIsIdempotent);
    RUN_TEST(test_ownership_runtimeFaultReleasesOnlyOwnResources);
    exit(UNITY_END());
}

void loop() {}
