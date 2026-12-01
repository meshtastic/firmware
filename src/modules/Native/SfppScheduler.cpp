#include "SfppScheduler.h"

#include "SfppInternal.h"
#include "mesh/Throttle.h"

#include <algorithm>
#include <cstring>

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

int32_t SfppScheduler::nextWake(uint32_t nowMs, bool queuePending, bool pullInFlight, bool holeDue, uint32_t holeDueAt,
                                uint32_t drainIntervalMs) const
{
    uint32_t wait = Throttle::deadlinePassedAt(nowMs, nextAdvertMs_) ? 0 : nextAdvertMs_ - nowMs;
    if (queuePending)
        wait = std::min(wait, drainIntervalMs);
    if (pullInFlight)
        wait = std::min<uint32_t>(wait, 5 * 1000); // watch the progress deadlines
    if (holeDue) {
        const uint32_t untilDue = Throttle::deadlinePassedAt(nowMs, holeDueAt) ? 0 : holeDueAt - nowMs;
        wait = std::min(wait, std::max(untilDue, drainIntervalMs));
    }
    return (int32_t)std::max(wait, kEnumDrainMinMs);
}
