#include "SfppScheduler.h"

#include "SfppInternal.h"
#include "mesh/Throttle.h"

#include <algorithm>
#include <cstring>

// How often an in-flight pull wakes the thread to check its progress deadline.
static constexpr uint32_t kPullWatchMs = 5 * 1000;

bool SfppScheduler::advertDue(uint32_t nowMs) const
{
    return !advertScheduled_ || Throttle::deadlinePassedAt(nowMs, nextAdvertMs_);
}

void SfppScheduler::noteAdvertSent(uint32_t nowMs, uint32_t advertIntervalMs, bool refused)
{
    advertScheduled_ = true;
    nextAdvertMs_ = nowMs + (refused ? std::min<uint32_t>(advertIntervalMs, kAdvertRetryMs) : advertIntervalMs);
}

void SfppScheduler::noteAdvertAnswerSent(uint32_t nowMs, uint32_t advertIntervalMs)
{
    advertAnswerMs_ = nowMs;
    advertScheduled_ = true;
    nextAdvertMs_ = nowMs + advertIntervalMs;
}

void SfppScheduler::noteAdvertRequested(const uint8_t *root, meshtastic_PortNum port)
{
    memcpy(advertAnswerRoot_, root, SFPP_HASH_SIZE);
    advertAnswerPort_ = port;
    advertAnswerPending_ = true;
}

bool SfppScheduler::clockProbeDue(uint32_t nowMs) const
{
    return !probeScheduled_ || Throttle::deadlinePassedAt(nowMs, nextProbeMs_);
}

void SfppScheduler::noteClockProbed(uint32_t nowMs, uint32_t intervalMs)
{
    probeScheduled_ = true;
    nextProbeMs_ = nowMs + intervalMs;
}

bool SfppScheduler::maintenanceDue(uint32_t nowMs) const
{
    if (sweepActive_ || clockChangePending_)
        return true;
    return !maintenanceScheduled_ || Throttle::deadlinePassedAt(nowMs, nextMaintenanceMs_);
}

void SfppScheduler::beginMaintenanceSweep()
{
    if (sweepActive_)
        return;
    sweepActive_ = true;
    sweepHeals_ = clockChangePending_;
    sweepHealedPending_ = clockChangePending_;
}

void SfppScheduler::finishMaintenanceSweep(uint32_t nowMs, uint32_t intervalMs)
{
    sweepActive_ = false;
    if (sweepHealedPending_)
        clockChangePending_ = false;
    sweepHeals_ = false;
    sweepHealedPending_ = false;
    maintenanceScheduled_ = true;
    nextMaintenanceMs_ = nowMs + intervalMs;
}

uint32_t SfppScheduler::maintenanceWait(uint32_t nowMs) const
{
    if (maintenanceDue(nowMs))
        return 0;
    if (!maintenanceScheduled_)
        return UINT32_MAX;
    return Throttle::deadlinePassedAt(nowMs, nextMaintenanceMs_) ? 0 : nextMaintenanceMs_ - nowMs;
}

int32_t SfppScheduler::nextWake(uint32_t nowMs, bool queuePending, bool pullInFlight, bool holeDue, uint32_t holeDueAt,
                                bool maintenancePending, uint32_t maintenanceDueAt, uint32_t drainIntervalMs) const
{
    uint32_t wait = Throttle::deadlinePassedAt(nowMs, nextAdvertMs_) ? 0 : nextAdvertMs_ - nowMs;
    if (queuePending)
        wait = std::min(wait, drainIntervalMs);
    if (pullInFlight)
        wait = std::min<uint32_t>(wait, kPullWatchMs); // watch the progress deadlines
    if (holeDue) {
        const uint32_t untilDue = Throttle::deadlinePassedAt(nowMs, holeDueAt) ? 0 : holeDueAt - nowMs;
        wait = std::min(wait, std::max(untilDue, drainIntervalMs));
    }
    if (maintenancePending) {
        wait = std::min<uint32_t>(wait, kMaintenanceSliceMs);
    } else if (maintenanceDueAt != 0) {
        const uint32_t until = Throttle::deadlinePassedAt(nowMs, maintenanceDueAt) ? 0 : maintenanceDueAt - nowMs;
        wait = std::min(wait, until);
    }
    return (int32_t)std::max(wait, kEnumDrainMinMs);
}
