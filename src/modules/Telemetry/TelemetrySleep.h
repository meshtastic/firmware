#pragma once

#include <stdint.h>

/// Longest a power-saving SENSOR stays awake for another telemetry module that is still due to send
#define TELEMETRY_SLEEP_MAX_WAIT_MS 60000
/// Shortest deep sleep, for a module whose next send came due while the node waited
#define TELEMETRY_SLEEP_MIN_MS 1000

/**
 * A module's entry for telemetrySleepDecision(). Once it has requested sleep (sent, or failed to read), it has had its
 * turn this wake: it no longer counts as due, it only bounds the sleep, and sends on the next wake if already due.
 * @param remainingMs time to its next send, counted from its sleep request once it made one
 */
inline uint32_t telemetrySleepEntry(bool sleepRequested, uint32_t remainingMs)
{
    return sleepRequested && remainingMs < TELEMETRY_SLEEP_MIN_MS ? TELEMETRY_SLEEP_MIN_MS : remainingMs;
}

/**
 * Deep sleep decision shared by the telemetry modules of a power-saving SENSOR, so one module's send does not sleep
 * the node while another is still due.
 * @param untilSendMs each module's time to its next mesh send, 0 while it is due
 * @param maxWaitReached TELEMETRY_SLEEP_MAX_WAIT_MS has passed since the first module was ready to sleep
 * @param fallbackMs sleep time when no module reports one
 * @param sleepMs set to the shortest time to a send when this returns true
 * @return true to sleep now
 */
inline bool telemetrySleepDecision(const uint32_t *untilSendMs, uint8_t count, bool maxWaitReached, uint32_t fallbackMs,
                                   uint32_t &sleepMs)
{
    uint32_t shortest = UINT32_MAX;
    bool anyDue = false;
    for (uint8_t i = 0; i < count; i++) {
        if (untilSendMs[i] == 0)
            anyDue = true;
        else if (untilSendMs[i] < shortest)
            shortest = untilSendMs[i];
    }
    if (anyDue && !maxWaitReached)
        return false;
    sleepMs = shortest == UINT32_MAX ? fallbackMs : shortest;
    if (sleepMs < TELEMETRY_SLEEP_MIN_MS) // a zero-second sleep can leave a board without a wake source
        sleepMs = TELEMETRY_SLEEP_MIN_MS;
    return true;
}
