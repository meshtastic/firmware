#pragma once

#include <stdint.h>

// The STM32WL main-loop idle wait. Sleep (WFI) on every variant; Stop 0 with an LPTIM1 wake-up on variants that set
// STM32WL_STOP0_IDLE. The timing and loop logic in this header is HAL-free so test/test_stm32wl_idle runs it on the host.

/// Waits up to msec for `signaled`; true (and consumed) if it was raised, false once msec have passed.
bool stm32wlIdleWait(uint32_t msec, volatile bool &signaled);

/// Brings up the Stop 0 wake-up path once the LSE is locked; Sleep-only idling continues if it cannot.
void stm32wlIdleInit();

namespace stm32wlIdle
{

// LPTIM1 counts the 32.768 kHz LSE through its /16 prescaler: 2048 ticks per second on a 16-bit counter (32 s wrap).
constexpr uint32_t TICK_HZ = 2048;
constexpr uint32_t COUNTER_MASK = 0xFFFF;
// Shorter waits are left to Sleep; longer Stops are split so elapsed time stays unambiguous modulo the counter wrap.
constexpr uint32_t MIN_STOP_TICKS = 4;
constexpr uint32_t MAX_STOP_TICKS = 60000;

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

/// CMP value `ticks` after `now`. ARR is 0xFFFF and must stay above CMP (RM0461 26.4.10), so that one value wakes a
/// tick early instead.
constexpr uint32_t compareFor(uint32_t now, uint32_t ticks)
{
    const uint32_t cmp = (now + ticks) & COUNTER_MASK;
    return cmp == COUNTER_MASK ? COUNTER_MASK - 1 : cmp;
}

/// Converts slept ticks to milliseconds, carrying the remainder so repeated Stops do not drift from the LSE. An early
/// wake-up ends between edges and is credited the expected half of its partial tick, keeping the error zero-mean.
class TickToMs
{
    static constexpr uint32_t HALF_TICK_HZ = 2 * TICK_HZ;
    uint32_t rest = 0; // 1/HALF_TICK_HZ ms units, always < HALF_TICK_HZ

  public:
    uint32_t convert(uint32_t ticks, bool partialTick)
    {
        const uint64_t scaled = ((uint64_t)ticks * 2 + (partialTick ? 1 : 0)) * 1000 + rest;
        rest = (uint32_t)(scaled % HALF_TICK_HZ);
        return (uint32_t)(scaled / HALF_TICK_HZ);
    }
    uint32_t remainder() const { return rest; }
};

/// CMP for a Stop that begins on the counter edge `edge`, reached after waiting up to one tick of its `ticks` budget.
constexpr uint32_t stopCompare(uint32_t edge, uint32_t ticks)
{
    return compareFor(edge, ticks - 1);
}

/// Milliseconds to credit for a Stop that began on `edge`, was armed for `cmp` and was woken at counter `after`.
inline uint32_t stopMillis(TickToMs &conv, uint32_t edge, uint32_t cmp, uint32_t after)
{
    const uint32_t slept = ticksBetween(edge, after);
    return conv.convert(slept, slept < ticksBetween(edge, cmp));
}

/// The loop behind stm32wlIdleWait(); Hw supplies the clock, PRIMASK, WFI and Stop. Checks run masked, so an interrupt
/// arriving after them stays pending and ends the WFI instead of being slept through.
template <typename Hw> bool wait(Hw &hw, uint32_t msec, volatile bool &signaled)
{
    if (hw.irqsMasked()) { // nothing could wake us or advance millis(): keep the old busy wait
        hw.busyDelay(msec);
        return false;
    }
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
        if (ticks == 0 || !hw.stop(ticks))
            hw.sleep();
        hw.unmaskIrqs(); // the handler of whatever woke us runs here
    }
}

} // namespace stm32wlIdle
