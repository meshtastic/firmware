#pragma once

#include <stdint.h>

// The STM32WL main-loop idle wait. Sleep (WFI) on every variant; Stop 0 with an LPTIM1 wake-up where built with
// STM32WL_STOP0_IDLE. Everything below runs against an Hw of primitives, so test/test_stm32wl_idle runs it on the host.

/// Waits up to msec for `signaled`; true (and consumed) if it was raised, false once msec have passed or at once if
/// the caller cannot be woken (interrupts masked, or called from an exception handler).
bool stm32wlIdleWait(uint32_t msec, volatile bool &signaled);

/// Brings up the Stop 0 wake-up timer once the LSE is locked; Sleep-only idling continues if it cannot.
void stm32wlIdleInit();

namespace stm32wlIdle
{

// LPTIM1 counts the 32.768 kHz LSE undivided: a 30.5 us tick on a 16-bit counter that wraps every 2 s.
constexpr uint32_t TICK_HZ = 32768;
constexpr uint32_t COUNTER_MASK = 0xFFFF;
// About 2 ms: shorter waits are left to Sleep. The cap keeps a Stop inside one counter wrap.
constexpr uint32_t MIN_STOP_TICKS = 64;
constexpr uint32_t MAX_STOP_TICKS = 60000;
// A Stop spends up to a tick waiting for its first edge and up to a tick for its last.
constexpr uint32_t EDGE_TICKS = 2;
constexpr uint32_t SPIN_LIMIT = 20000;
// LPTIM3 on the LSI wakes the core this often (nominal; the LSI is not trimmed) whatever the LSE does, so a Stop whose
// LSE dies still ends.
constexpr uint32_t BACKSTOP_MS = 4096;

/// Ticks for a Stop that ends no later than msec from now, or 0 if msec is too short for one.
constexpr uint32_t stopTicksFor(uint32_t msec)
{
    const uint64_t ticks = (uint64_t)msec * TICK_HZ / 1000;
    return ticks < MIN_STOP_TICKS ? 0 : (ticks > MAX_STOP_TICKS ? MAX_STOP_TICKS : (uint32_t)ticks);
}

/// Ticks from `from` to `to` on the free-running 16-bit counter.
constexpr uint32_t ticksBetween(uint32_t from, uint32_t to)
{
    return (to - from) & COUNTER_MASK;
}

/// CMP `lead` ticks after `edge`. RM0461 does not define a match at CMP = 0 or CMP = ARR (0xFFFF), so those are
/// stepped back to 0xFFFE: the wake-up comes up to two ticks early, never late.
constexpr uint32_t compareFor(uint32_t edge, uint32_t lead)
{
    const uint32_t cmp = (edge + lead) & COUNTER_MASK;
    return (cmp == 0 || cmp == COUNTER_MASK) ? COUNTER_MASK - 1 : cmp;
}

/// Converts whole ticks to milliseconds, carrying the remainder exactly, so the conversion itself never drifts.
class TickToMs
{
    uint32_t rest = 0; // 1/TICK_HZ ms units, always < TICK_HZ

  public:
    uint32_t convert(uint32_t ticks)
    {
        const uint64_t scaled = (uint64_t)ticks * 1000 + rest;
        rest = (uint32_t)(scaled % TICK_HZ);
        return (uint32_t)(scaled / TICK_HZ);
    }
    uint32_t remainder() const { return rest; }
};

/// What decides whether a Stop may be used now. The console UART is not a wake-up source, so a byte arriving in Stop is
/// lost; Stop is therefore only used while the serial API would ignore it anyway.
struct StopConditions {
    bool debuggerAttached; // ES0506 2.2.10: a debugger halt during deepsleep hard-faults
    bool serialApiEnabled; // config.has_lora && config.security.serial_enabled, as SerialConsole::handleToRadio()
    bool serialModuleEnabled;
    bool consoleBusy; // bytes unread or in flight
    bool otherUartEnabled;
    bool sysclkIsMsi; // the only clock restoreClock() returns to
};

constexpr bool stopPermitted(const StopConditions &c)
{
    return !c.debuggerAttached && !c.serialApiEnabled && !c.serialModuleEnabled && !c.consoleBusy && !c.otherUartEnabled &&
           c.sysclkIsMsi;
}

enum class StopState : uint8_t {
    Unavailable, // not built in, no LSE, unsupported clock, or the clock failed to come back after a Stop this power-on
    NotStarted,  // eligible, timers not yet running: a node that never meets the policy never starts them
    Running,
    Released, // a timer fault: Sleep only until the next reset
};

/// The state to start a boot in. A clock that failed to come back after a Stop reset the core once; Stop stays off
/// until a power-on reset rather than resetting again on every boot.
constexpr StopState initialStopState(bool lseReady, bool msiWithoutPll, bool clockFaultSincePowerOn)
{
    return lseReady && msiWithoutPll && !clockFaultSincePowerOn ? StopState::NotStarted : StopState::Unavailable;
}

enum Lptim : uint8_t { LPTIM_1, LPTIM_3, LPTIM_COUNT };
enum WakeLine : uint8_t { WAKE_LPTIM1, WAKE_LPTIM3, WAKE_RADIO, WAKE_COUNT }; // EXTI direct lines 29, 31, 44

/// What startStopTimer() took over, recorded before each change, so that releasing gives back only that and leaves
/// the rest as it was found: the radio's EXTI line (enabled by HAL_SUBGHZ_Init()), an LSI that IWDG or anyone else
/// already runs, an LPTIM clocked by someone else.
struct TimerClaim {
    bool lptim[LPTIM_COUNT] = {}; // clocked and reset here; released by RCC reset (ES0506 2.5.1)
    bool irq[LPTIM_COUNT] = {};   // NVIC line enabled here
    bool line[WAKE_COUNT] = {};   // EXTI line unmasked here
    bool lsi = false;             // LSI was off and was switched on here
};

/// Gives back what `claim` records (wake lines first, the LSI last, after LPTIM3 stops using it) and forgets it, so
/// calling it again does nothing.
template <typename Hw> void releaseStopTimers(Hw &hw, TimerClaim &claim)
{
    for (uint8_t l = 0; l < WAKE_COUNT; l++)
        if (claim.line[l])
            hw.maskWakeLine(WakeLine(l));
    for (uint8_t t = 0; t < LPTIM_COUNT; t++) {
        if (claim.irq[t])
            hw.disableIrq(Lptim(t));
        if (claim.lptim[t]) {
            hw.releaseLptim(Lptim(t));    // RCC reset drops its flags, so the level line falls ...
            hw.clearPendingIrq(Lptim(t)); // ... before its NVIC pending bit is cleared
        }
    }
    if (claim.lsi)
        hw.stopLsi();
    claim = TimerClaim();
}

/// Brings up LPTIM1 on the LSE and the LPTIM3 backstop on the LSI. Fails without touching a timer that another
/// subsystem already clocks. On any failure everything taken so far is given back before returning false.
template <typename Hw> bool startStopTimer(Hw &hw, TimerClaim &claim)
{
    if (hw.lptimClocked(LPTIM_1) || hw.lptimClocked(LPTIM_3))
        return false;
    claim.lptim[LPTIM_1] = true;
    hw.acquireLptim(LPTIM_1);
    hw.configureTimer();
    bool ok = hw.setReload() && hw.armCompare(compareFor(0, 1)) && hw.startCounting();
    if (ok && !hw.lsiOn()) {
        claim.lsi = true; // recorded first: an LSI that never gets ready is still switched off again
        ok = hw.startLsi();
    }
    if (ok) {
        claim.lptim[LPTIM_3] = true;
        hw.acquireLptim(LPTIM_3);
        ok = hw.startBackstop();
    }
    if (!ok) {
        releaseStopTimers(hw, claim);
        return false;
    }
    for (uint8_t t = 0; t < LPTIM_COUNT; t++) {
        if (!hw.irqEnabled(Lptim(t))) {
            claim.irq[t] = true;
            hw.enableIrq(Lptim(t));
        }
    }
    for (uint8_t l = 0; l < WAKE_COUNT; l++) {
        if (!hw.wakeLineUnmasked(WakeLine(l))) {
            claim.line[l] = true;
            hw.unmaskWakeLine(WakeLine(l));
        }
    }
    return true;
}

/// Whether a Stop may be used now, starting the timers the first time the policy allows one.
template <typename Hw> bool stopAvailable(Hw &hw, StopState &state, const StopConditions &c)
{
    if (!stopPermitted(c))
        return false;
    if (state == StopState::NotStarted)
        state = startStopTimer(hw, hw.timerClaim()) ? StopState::Running : StopState::Released;
    return state == StopState::Running;
}

/// Waits, with interrupts masked, for the counter to move on from `from`. False if an interrupt becomes pending first
/// (when abandonOnPending) or the counter stops.
template <typename Hw> bool nextEdge(Hw &hw, uint32_t from, uint32_t &edge, bool abandonOnPending, bool &fault)
{
    edge = from;
    for (uint32_t i = 0; edge == from; i++) {
        if (abandonOnPending && hw.interruptPending())
            return false;
        if (i == SPIN_LIMIT || !hw.readCounter(edge)) {
            fault = true;
            return false;
        }
    }
    return true;
}

/// One Stop of at most `ticks`, called with interrupts masked. It runs between two observed counter edges with SysTick
/// frozen throughout, so millis() is credited exactly the whole ticks between them and nothing is counted twice or
/// guessed. False if no Stop was entered (the caller then uses WFI).
template <typename Hw> bool stopOnce(Hw &hw, uint32_t ticks)
{
    uint32_t first, entry;
    bool fault = !hw.readCounter(first);
    if (fault || !nextEdge(hw, first, entry, true, fault)) {
        if (fault)
            hw.stopFault();
        return false;
    }
    hw.freezeSysTick();
    if (!hw.armCompare(compareFor(entry, ticks - EDGE_TICKS))) {
        hw.thawSysTick();
        hw.stopFault();
        return false;
    }
    hw.enterStop(); // returns at once if an interrupt is already pending
    hw.restoreClock();

    uint32_t now, exit;
    const bool counted = hw.readCounter(now) && nextEdge(hw, now, exit, false, fault);
    if (counted)
        hw.addMillis(hw.tickToMs().convert(ticksBetween(entry, exit)));
    hw.thawSysTick();
    if (!counted)
        hw.stopFault(); // millis() is left short by this Stop's length, which can no longer be measured
    return true;
}

/// The loop behind stm32wlIdleWait(). Checks run masked, so an interrupt arriving after them stays pending and ends
/// the WFI or Stop instead of being slept through.
template <typename Hw> bool wait(Hw &hw, uint32_t msec, volatile bool &signaled)
{
    if (!hw.canSleep()) // masked or in a handler: SysTick may never advance, so no wait can be bounded by millis()
        return false;
    const uint32_t start = hw.millis();
    for (;;) {
        hw.maskIrqs();
        if (signaled) {
            signaled = false;
            hw.unmaskIrqs();
            return true;
        }
        const uint32_t elapsed = hw.millis() - start;
        if (elapsed >= msec) {
            hw.unmaskIrqs();
            return false;
        }
        const uint32_t ticks = hw.stopAllowed() ? stopTicksFor(msec - elapsed) : 0;
        if (ticks == 0 || !stopOnce(hw, ticks))
            hw.sleep();
        hw.unmaskIrqs(); // the handler of whatever woke us runs here
    }
}

} // namespace stm32wlIdle
