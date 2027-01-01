#include "Sgp40VocEstimator.h"

#if __has_include(<VOCGasIndexAlgorithm.h>)

#include <math.h>

bool Sgp40VocEstimator::getState(float *mean, float *stdDev)
{
    if (continuousMs < STATE_EXPORT_MS)
        return false;
    algorithm.get_states(*mean, *stdDev);
    return isfinite(*mean) && isfinite(*stdDev);
}

bool Sgp40VocEstimator::resume(float mean, float stdDev)
{
    if (!isfinite(mean) || !isfinite(stdDev) || stdDev <= 0)
        return false;
    algorithm.set_states(mean, stdDev);
    conditionedMs = CONDITIONING_MS;
    continuousMs = STATE_EXPORT_MS; // the saved baseline already had its 3 hours
    sinceFedMs = 0;
    return true;
}

void Sgp40VocEstimator::reset()
{
    algorithm.reset();
    conditionedMs = 0;
    continuousMs = 0;
    sinceFedMs = 0;
}

bool Sgp40VocEstimator::update(uint16_t sraw, uint32_t elapsedMs, uint16_t *vocIndexOut)
{
    if (elapsedMs != 0) {
        sinceFedMs = elapsedMs > UINT32_MAX - sinceFedMs ? UINT32_MAX : sinceFedMs + elapsedMs;
        if (sinceFedMs > MAX_GAP_MS) {
            // Past Sensirion's resume window: the learned baseline no longer describes this air.
            reset();
        } else if (elapsedMs < SAMPLE_INTERVAL_MS / 2 || elapsedMs > SAMPLE_INTERVAL_MS * 2) {
            return false;
        }
    }

    const int32_t index = algorithm.process(static_cast<int32_t>(sraw));
    sinceFedMs = 0;

    // Charge conditioning at the nominal interval, which is what the algorithm charges its own
    // uptime; counting real elapsed time here would drift out of step with its blackout.
    if (conditionedMs < CONDITIONING_MS)
        conditionedMs += SAMPLE_INTERVAL_MS;
    if (continuousMs < STATE_EXPORT_MS)
        continuousMs += SAMPLE_INTERVAL_MS;

    // process() returns 0 through its 45s initial blackout; never publish that as an index.
    if (!conditioned() || index <= 0)
        return false;

    if (vocIndexOut)
        *vocIndexOut = static_cast<uint16_t>(index);
    return true;
}

void Sgp40VocEstimator::compensationTicks(float rh, float tempC, uint16_t *rhTicks, uint16_t *tTicks)
{
    *rhTicks = 0x8000; // 50 %RH
    *tTicks = 0x6666;  // 25 degC

    if (isfinite(rh) && rh >= 0.0f && rh <= 100.0f)
        *rhTicks = static_cast<uint16_t>(lroundf(rh * 65535.0f / 100.0f));
    if (isfinite(tempC) && tempC >= -45.0f && tempC <= 130.0f)
        *tTicks = static_cast<uint16_t>(lroundf((tempC + 45.0f) * 65535.0f / 175.0f));
}

#endif
