#pragma once

#include <cstdint>

namespace graphics
{

/**
 * Display heading from GPS course-over-ground, for nodes without a
 * magnetometer.
 *
 * Course is only trusted above MIN_SPEED_KMH (below that it is position
 * jitter). When the node slows down the last good course is held for HOLD_MS,
 * then dropped so the caller falls back to north-up.
 */
class CourseHeading
{
  public:
    static constexpr uint32_t MIN_SPEED_KMH = 3;
    static constexpr uint32_t HOLD_MS = 45 * 1000;

    /**
     * @param hasLock   GPS currently has a fix
     * @param fixAgeMs  ms since the last GPS fix
     * @param speedKmh  ground speed, km/h
     * @param trackE5   course over ground, degrees * 1e5
     * @param nowMs     current uptime ms
     * @param headingDeg set to the heading in [0, 360) when this returns true
     * @return true when a usable course heading is available
     */
    bool update(bool hasLock, uint32_t fixAgeMs, uint32_t speedKmh, uint32_t trackE5, uint32_t nowMs, float &headingDeg)
    {
        const bool fresh = hasLock && fixAgeMs < HOLD_MS;
        if (fresh && speedKmh >= MIN_SPEED_KMH && trackE5 < MAX_TRACK_E5) {
            lastHeadingDeg = static_cast<float>(trackE5) * 1e-5f;
            lastMovingMs = nowMs;
            valid = true;
        } else if (valid && (!fresh || nowMs - lastMovingMs >= HOLD_MS)) {
            valid = false;
        }
        headingDeg = lastHeadingDeg;
        return valid;
    }

  private:
    static constexpr uint32_t MAX_TRACK_E5 = 360u * 100000u;

    float lastHeadingDeg = 0.0f;
    uint32_t lastMovingMs = 0;
    bool valid = false;
};

} // namespace graphics
