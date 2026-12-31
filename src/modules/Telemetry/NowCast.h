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

// NowCast history for the handful of nodes that actually report PM2.5. A mesh can hold hundreds
// of nodes and almost none carry a particulate sensor, so this is a fixed set with
// least-recently-heard eviction rather than a per-node allocation.
class NowCastSet
{
  public:
    static constexpr uint8_t kNodes = 4;

    void add(uint32_t node, uint32_t epochSec, float ugm3);
    float concentration(uint32_t node, uint32_t epochSec) const;
    void reset();

  private:
    struct Slot {
        uint32_t node = 0;
        uint32_t lastEpoch = 0;
        bool used = false;
        NowCast history;
    };
    Slot slots[kNodes];
};

} // namespace airquality
