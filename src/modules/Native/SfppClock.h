#pragma once

#include <cstdint>
#include <string>

// The single clock seam: every SF++ wall-clock and monotonic read goes through one of these, so a
// test clock can sit behind the same interface in the store and every component.
class SfppClock
{
  public:
    // Milliseconds since boot on CLOCK_MONOTONIC; the test clock when one is installed.
    uint32_t monoNowMs() const;
    // True once intervalMs has passed since sinceMs on the monotonic clock; wrap-safe like Throttle.
    bool elapsed(uint32_t sinceMs, uint32_t intervalMs) const;
    // Whole seconds since boot (CLOCK_BOOTTIME when it exists); the test clock when one is installed.
    uint32_t uptimeSecs() const;
    // The kernel's identity for this OS boot, empty when it cannot be read.
    std::string osBootId() const;
    // The proper wall clock (NTP or better) used to stamp rows, 0 when there is none.
    uint32_t wallNowS() const;
    // The roughest wall clock an age may be dated from; never stamps a new row.
    uint32_t epochNowS() const;
};
