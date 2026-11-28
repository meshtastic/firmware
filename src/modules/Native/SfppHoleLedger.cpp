#if __has_include("sqlite3.h") // SFPP_HASH_SIZE comes with the store
#include "SfppHoleLedger.h"
#include "mesh/Throttle.h"

#include <algorithm>
#include <cstring>

namespace sfppledger
{

Hole *HoleLedger::findMutable(const uint8_t *root, pinsketch::Element id)
{
    for (auto &hole : holes_)
        if (hole.id == id && memcmp(hole.root, root, SFPP_HASH_SIZE) == 0)
            return &hole;
    return nullptr;
}

const Hole *HoleLedger::find(const uint8_t *root, pinsketch::Element id) const
{
    return const_cast<HoleLedger *>(this)->findMutable(root, id);
}

uint32_t HoleLedger::backoffMs(uint16_t attempts) const
{
    uint32_t delay = baseBackoffMs_;
    for (uint16_t i = 1; i < attempts && delay < maxBackoffMs_; i++)
        delay = delay > maxBackoffMs_ / 2 ? maxBackoffMs_ : delay * 2;
    return std::min(delay, maxBackoffMs_);
}

uint32_t HoleLedger::ageS(const Hole &hole, uint32_t nowMs) const
{
    return hole.ageAtSeenS + (nowMs - hole.firstSeenMs) / 1000;
}

// Full: the oldest quarantined hole goes first, then the oldest open one. In-flight holes stay.
bool HoleLedger::evictOne(uint32_t nowMs)
{
    auto oldestIn = [&](HoleState state) {
        auto best = holes_.end();
        for (auto it = holes_.begin(); it != holes_.end(); ++it)
            if (it->state == state && (best == holes_.end() || ageS(*it, nowMs) > ageS(*best, nowMs)))
                best = it;
        return best;
    };
    auto victim = oldestIn(HoleState::Quarantined);
    if (victim == holes_.end())
        victim = oldestIn(HoleState::Open);
    if (victim == holes_.end())
        return false;
    holes_.erase(victim);
    return true;
}

bool HoleLedger::noteHole(const uint8_t *root, pinsketch::Element id, uint32_t source, uint32_t ageS, uint32_t nowMs)
{
    Hole *hole = findMutable(root, id);
    if (hole == nullptr) {
        if (holes_.size() >= capacity_ && !evictOne(nowMs))
            return false;
        Hole fresh;
        memcpy(fresh.root, root, SFPP_HASH_SIZE);
        fresh.id = id;
        fresh.firstSeenMs = nowMs;
        fresh.ageAtSeenS = ageS;
        fresh.nextRetryMs = nowMs;
        holes_.push_back(fresh);
        hole = &holes_.back();
    }
    for (const auto &known : hole->sources)
        if (known.peer == source)
            return true;
    SourceTry added;
    added.peer = source;
    hole->sources.push_back(added);
    if (hole->state == HoleState::Quarantined && !hole->revived) {
        hole->state = HoleState::Open;
        hole->revived = true;
        hole->nextRetryMs = nowMs + backoffMs(hole->attempts); // the same backoff, not a reset
    }
    return true;
}

bool HoleLedger::nextDue(uint32_t nowMs, DueRequest &out)
{
    Hole *due = nullptr;
    for (auto &hole : holes_) {
        if (hole.state != HoleState::Open || !Throttle::deadlinePassedAt(nowMs, hole.nextRetryMs))
            continue;
        if (due == nullptr || ageS(hole, nowMs) > ageS(*due, nowMs))
            due = &hole;
    }
    if (due == nullptr)
        return false;
    SourceTry *source = nullptr;
    for (auto &candidate : due->sources)
        if (!candidate.struck && (source == nullptr || candidate.attempts < source->attempts))
            source = &candidate;
    if (source == nullptr) {
        due->state = HoleState::Quarantined;
        return false;
    }
    source->attempts++;
    due->attempts++;
    due->state = HoleState::InFlight;
    due->inFlightPeer = source->peer;
    memcpy(out.root, due->root, SFPP_HASH_SIZE);
    out.id = due->id;
    out.peer = source->peer;
    return true;
}

void HoleLedger::filled(const uint8_t *root, pinsketch::Element id)
{
    holes_.erase(std::remove_if(holes_.begin(), holes_.end(),
                                [&](const Hole &hole) { return hole.id == id && memcmp(hole.root, root, SFPP_HASH_SIZE) == 0; }),
                 holes_.end());
}

void HoleLedger::failed(const uint8_t *root, pinsketch::Element id, uint32_t nowMs)
{
    Hole *hole = findMutable(root, id);
    if (hole == nullptr || hole->state != HoleState::InFlight)
        return;
    hole->state = HoleState::Open;
    hole->inFlightPeer = 0;
    hole->nextRetryMs = nowMs + backoffMs(hole->attempts);
}

void HoleLedger::strike(const uint8_t *root, pinsketch::Element id, uint32_t peer, uint32_t nowMs)
{
    Hole *hole = findMutable(root, id);
    if (hole == nullptr)
        return;
    bool anyLeft = false;
    for (auto &source : hole->sources) {
        if (source.peer == peer)
            source.struck = true;
        anyLeft = anyLeft || !source.struck;
    }
    if (hole->state == HoleState::InFlight && hole->inFlightPeer == peer) {
        hole->state = HoleState::Open;
        hole->inFlightPeer = 0;
        hole->nextRetryMs = nowMs + backoffMs(hole->attempts);
    }
    if (!anyLeft && hole->state != HoleState::InFlight) {
        hole->state = HoleState::Quarantined;
        hole->nextRetryMs = nowMs + maxBackoffMs_;
    }
}

bool HoleLedger::quarantined(const uint8_t *root, pinsketch::Element id) const
{
    const Hole *hole = find(root, id);
    return hole != nullptr && hole->state == HoleState::Quarantined;
}

void HoleLedger::expire(uint32_t nowMs, uint32_t windowS)
{
    holes_.erase(std::remove_if(holes_.begin(), holes_.end(), [&](const Hole &hole) { return ageS(hole, nowMs) > windowS; }),
                 holes_.end());
}

} // namespace sfppledger

#endif
