#pragma once

#include <stdint.h>

// AirNow's NowCast, the real-time surrogate for the AQI's 24-hour average. EPA says plainly that
// an hourly reading is not an AQI, so this is what a live sensor feeds airquality::aqiFromPm25.
//
// It is a weighted average of the last 12 hourly concentrations, weighted by how much the air is
// moving: steady air weights all 12 hours nearly evenly, a fast-rising plume collapses toward the
// most recent hour instead of being flattened by stale ones.
//
// Arduino-free and stateful-but-small (12 slots), so it unit-tests on the native host.
namespace airquality
{

class NowCast
{
  public:
    static constexpr uint8_t kHours = 12;

    // epochSec picks the hour the sample lands in; several samples in one hour are averaged.
    void add(uint32_t epochSec, float ugm3);

    // NaN when there is not enough recent history to report. Pass the current time: hours age
    // out on their own, so a sensor that stopped an hour ago stops being reported as current.
    float concentration(uint32_t epochSec) const;

    void reset();

  private:
    float sum[kHours] = {};
    uint16_t count[kHours] = {};
    uint32_t newestHour = 0; // slot i holds hour (newestHour - i)
    bool seeded = false;
};

} // namespace airquality
