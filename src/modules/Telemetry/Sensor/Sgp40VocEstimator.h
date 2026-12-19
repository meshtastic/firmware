#pragma once

// Builds without the environmental libraries (native-wasm) have no vendor algorithm and no SGP40.
#if __has_include(<VOCGasIndexAlgorithm.h>)

#include <VOCGasIndexAlgorithm.h>
#include <stdint.h>

/**
 * Cadence bookkeeping around Sensirion's VOC Gas Index Algorithm.
 *
 * The algorithm is a fixed-interval EMA, so what it needs from us is not speed but a steady
 * tick: a cadence that changes with phone presence or channel utilisation feeds the baseline
 * two physically different quantities and emits a false excursion at every change. This class
 * owns the acceptance window, the long-gap reset and the conditioning gate.
 *
 * Pure math on purpose: the vendor algorithm pulls in only stdlib, so the whole thing is
 * unit-testable on the native host (test_sgp40_voc).
 */
class Sgp40VocEstimator
{
  public:
    /// Sensirion documents the algorithm as tested at 1 s and 10 s. 10 s keeps OSThread wakes
    /// cheap; the hotplate draws its ~2.6 mA continuously either way.
    static constexpr uint32_t SAMPLE_INTERVAL_MS = 10000;

    /// An hour of accepted samples before anything is published. INIT_DURATION_VARIANCE_VOC is
    /// 1.45 h, so the gain estimate is still in its initial transition before then; one hour is
    /// also what SENXXSensor already uses for the SEN5x VOC engine.
    static constexpr uint32_t CONDITIONING_MS = 60 * 60 * 1000;

    /// Sensirion's limit on resuming a baseline across an interruption, and the same number
    /// SENXXSensor encodes as SENXX_VOC_VALID_TIME. Past this the baseline is discarded.
    static constexpr uint32_t MAX_GAP_MS = 600 * 1000;

    /// Sensirion: get_states() is only valid after 3 hours of continuous operation.
    static constexpr uint32_t STATE_EXPORT_MS = 3 * 60 * 60 * 1000;

    Sgp40VocEstimator() : algorithm(static_cast<float>(SAMPLE_INTERVAL_MS) / 1000.0f) {}

    /**
     * Feed one raw tick. elapsedMs is the gap since the previous read, whether or not that read
     * was accepted; pass 0 for the first sample after construction or reset. Gaps of dropped
     * reads add up, so a run of them past MAX_GAP_MS still resets the baseline.
     *
     * Off-cadence samples are dropped rather than fed, because a wrong interval is worse for the
     * baseline than a missing one. Returns true and writes vocIndexOut only once conditioned.
     */
    bool update(uint16_t sraw, uint32_t elapsedMs, uint16_t *vocIndexOut);

    bool conditioned() const { return conditionedMs >= CONDITIONING_MS; }

    /// The learned baseline, for Sensirion's resume after a short interruption. False until 3 hours in.
    bool getState(float *mean, float *stdDev);
    /// Resume a baseline saved moments ago (a controlled reboot); skips conditioning.
    bool resume(float mean, float stdDev);
    uint32_t conditionedForMs() const { return conditionedMs; }
    void reset();

    /// Encode compensation inputs. Out-of-range or non-finite values fall back to Sensirion's
    /// documented defaults of 50 %RH and 25 degC rather than feeding the sensor nonsense.
    static void compensationTicks(float rh, float tempC, uint16_t *rhTicks, uint16_t *tTicks);

  private:
    VOCGasIndexAlgorithm algorithm;
    uint32_t conditionedMs = 0;
    uint32_t continuousMs = 0; // operation since the last reset, capped at STATE_EXPORT_MS
    uint32_t sinceFedMs = 0;   // time since the algorithm was last fed, across dropped reads
};

#endif
