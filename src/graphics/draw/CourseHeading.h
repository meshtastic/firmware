#pragma once

#include <cstdint>

namespace graphics
{

/** GPS course-over-ground heading for nodes without a compass; ignores jitter when slow. */
class CourseHeading
{
  public:
    static constexpr uint32_t MIN_SPEED_KMH = 3;
    static constexpr uint32_t HOLD_MS = 45 * 1000;

    bool update(bool hasLock, uint32_t fixAgeMs, uint32_t speedKmh, uint32_t trackE5, uint32_t nowMs, float &headingDeg)
    {
        const bool fresh = hasLock && fixAgeMs < HOLD_MS;
        if (fresh && speedKmh >= MIN_SPEED_KMH && trackE5 < MAX_TRACK_E5) {
            lastHeadingDeg = static_cast<float>(trackE5) * 1e-5f;
            lastMovingMs = nowMs - fixAgeMs; // fix time, so redraws of a cached fix don't extend the hold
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
