#include "SfppHoleLedger.h"
#include "mesh/Throttle.h"

#include <algorithm>
#include <cstring>

namespace sfppledger
{

LedgerHoleRecord HoleLedger::toRecord(const Hole &hole) const
{
    LedgerHoleRecord record;
    memcpy(record.root, hole.root, SFPP_HASH_SIZE);
    record.id = hole.id;
    record.firstSeenMs = hole.firstSeenMs;
    record.ageAtSeenS = hole.ageAtSeenS;
    record.sources.reserve(hole.sources.size());
    for (const auto &source : hole.sources) {
        LedgerSourceRecord saved;
        saved.peer = source.peer;
        saved.attempts = source.attempts;
        saved.struck = source.struck;
        record.sources.push_back(saved);
    }
    record.attempts = hole.attempts;
    record.nextRetryMs = hole.nextRetryMs;
    record.state = hole.state;
    record.inFlightPeer = hole.inFlightPeer;
    record.revived = hole.revived;
    record.revivedOnSummary = hole.revivedOnSummary;
    return record;
}

void HoleLedger::persistHole(const Hole &hole)
{
    if (store_ == nullptr || !persistent_)
        return;
    store_->saveHole(toRecord(hole));
}

void HoleLedger::dropStoredHole(const Hole &hole)
{
    if (store_ == nullptr || !persistent_)
        return;
    store_->dropHole(hole.root, hole.id);
}

void HoleLedger::attachStore(LedgerStore *store)
{
    store_ = store;
    persistent_ = store != nullptr;
    if (persistent_)
        loadStoredHoles();
}

// An in-flight request does not outlive the process that sent it: the hole comes back open and due.
void HoleLedger::loadStoredHoles()
{
    std::vector<LedgerHoleRecord> records;
    if (!store_->loadHoles(records))
        return;
    for (const auto &record : records) {
        if (holes_.size() >= capacity_)
            break;
        Hole hole;
        memcpy(hole.root, record.root, SFPP_HASH_SIZE);
        hole.id = record.id;
        hole.firstSeenMs = record.firstSeenMs;
        hole.ageAtSeenS = record.ageAtSeenS;
        hole.sources.reserve(record.sources.size());
        for (const auto &saved : record.sources) {
            SourceTry source;
            source.peer = saved.peer;
            source.attempts = saved.attempts;
            source.struck = saved.struck;
            hole.sources.push_back(source);
        }
        hole.attempts = record.attempts;
        hole.nextRetryMs = record.nextRetryMs;
        if (record.state == HoleState::InFlight) {
            hole.state = HoleState::Open;
            hole.inFlightPeer = 0;
        } else {
            hole.state = record.state;
            hole.inFlightPeer = record.inFlightPeer;
        }
        hole.revived = record.revived;
        hole.revivedOnSummary = record.revivedOnSummary;
        holes_.push_back(hole);
    }
}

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
    const uint32_t elapsedS = nowMs > hole.firstSeenMs ? (nowMs - hole.firstSeenMs) / 1000 : 0;
    return hole.ageAtSeenS + elapsedS;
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
    dropStoredHole(*victim);
    holes_.erase(victim);
    return true;
}

bool HoleLedger::noteHole(const uint8_t *root, pinsketch::Element id, uint32_t source, uint32_t ageS, uint32_t nowMs,
                          uint32_t delayMs)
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
        fresh.nextRetryMs = nowMs + delayMs;
        holes_.push_back(fresh);
        hole = &holes_.back();
    }
    for (const auto &known : hole->sources)
        if (known.peer == source)
            return true;
    if (hole->sources.size() >= kMaxSourcesPerHole)
        return true; // enough sources to try; a spoofed sender cannot grow the list without bound
    SourceTry added;
    added.peer = source;
    hole->sources.push_back(added);
    if (hole->state == HoleState::Quarantined && !hole->revived) {
        hole->state = HoleState::Open;
        hole->revived = true;
        hole->nextRetryMs = nowMs + backoffMs(hole->attempts); // the same backoff, not a reset
    }
    persistHole(*hole);
    return true;
}

bool HoleLedger::nextDue(uint32_t nowMs, DueRequest &out)
{
    // Oldest due hole first; a hole whose unstruck sources are all out of budget waits, it is not quarantined.
    std::vector<const Hole *> skipped;
    for (;;) {
        Hole *due = nullptr;
        for (auto &hole : holes_) {
            if (hole.state != HoleState::Open || !Throttle::deadlinePassedAt(nowMs, hole.nextRetryMs) ||
                std::find(skipped.begin(), skipped.end(), &hole) != skipped.end())
                continue;
            if (due == nullptr || ageS(hole, nowMs) > ageS(*due, nowMs))
                due = &hole;
        }
        if (due == nullptr)
            return false;
        SourceTry *source = nullptr;
        bool anyUnstruck = false;
        for (auto &candidate : due->sources) {
            if (candidate.struck)
                continue;
            anyUnstruck = true;
            if (peerBudgetLeft(candidate.peer, nowMs) == 0)
                continue;
            if (source == nullptr) {
                source = &candidate;
                continue;
            }
            const uint8_t loss = rankedLoss(candidate.peer, nowMs);
            const uint8_t bestLoss = rankedLoss(source->peer, nowMs);
            const uint16_t samples = rankedSamples(candidate.peer);
            const uint16_t bestSamples = rankedSamples(source->peer);
            const bool better =
                loss < bestLoss || (loss == bestLoss &&
                                    (samples > bestSamples || (samples == bestSamples && candidate.attempts < source->attempts)));
            if (better)
                source = &candidate;
        }
        if (!anyUnstruck) {
            due->state = HoleState::Quarantined;
            persistHole(*due);
            return false;
        }
        if (source == nullptr) {
            skipped.push_back(due);
            continue;
        }
        sendTo(*due, *source, out);
        return true;
    }
}

void HoleLedger::sendTo(Hole &hole, SourceTry &source, DueRequest &out)
{
    source.attempts++;
    hole.attempts++;
    hole.state = HoleState::InFlight;
    hole.inFlightPeer = source.peer;
    memcpy(out.root, hole.root, SFPP_HASH_SIZE);
    out.id = hole.id;
    out.peer = source.peer;
    persistHole(hole);
}

bool HoleLedger::nextDueFrom(uint32_t nowMs, const uint8_t *root, uint32_t peer, DueRequest &out)
{
    Hole *due = nullptr;
    SourceTry *dueSource = nullptr;
    for (auto &hole : holes_) {
        if (hole.state != HoleState::Open || hole.id == kListingId || memcmp(hole.root, root, SFPP_HASH_SIZE) != 0 ||
            !Throttle::deadlinePassedAt(nowMs, hole.nextRetryMs))
            continue;
        for (auto &source : hole.sources) {
            if (source.peer != peer || source.struck)
                continue;
            if (due == nullptr || ageS(hole, nowMs) > ageS(*due, nowMs)) {
                due = &hole;
                dueSource = &source;
            }
        }
    }
    if (due == nullptr)
        return false;
    sendTo(*due, *dueSource, out);
    return true;
}

bool HoleLedger::nextDueAt(uint32_t &atMs, uint32_t nowMs) const
{
    bool any = false;
    for (const auto &hole : holes_) {
        if (hole.state != HoleState::Open)
            continue;
        // The hole is due once its backoff ends and one of its unstruck sources has budget again.
        uint32_t ready = 0;
        bool haveSource = false;
        for (const auto &source : hole.sources) {
            if (source.struck)
                continue;
            const uint32_t at = peerReadyAt(source.peer, nowMs);
            if (!haveSource || (int32_t)(at - ready) < 0)
                ready = at;
            haveSource = true;
        }
        if (!haveSource)
            ready = nowMs; // due so that nextDue quarantines it
        const uint32_t at = (int32_t)(hole.nextRetryMs - ready) > 0 ? hole.nextRetryMs : ready;
        if (!any || (int32_t)(at - atMs) < 0)
            atMs = at;
        any = true;
    }
    return any;
}

HoleLedger::PeerRecord *HoleLedger::peerRecord(uint32_t peer)
{
    for (auto &record : peers_)
        if (record.peer == peer)
            return &record;
    if (peers_.size() >= capacity_ && !peers_.empty()) { // keep a spent budget and a demotion when another record can go
        auto rank = [](const PeerRecord &record) {
            return (record.windowSet && record.used > 0 ? 2 : 0) + (record.demoted ? 1 : 0);
        };
        auto victim = peers_.begin();
        for (auto it = peers_.begin() + 1; it != peers_.end(); ++it) {
            const int rankHere = rank(*it);
            const int rankBest = rank(*victim);
            if (rankHere < rankBest || (rankHere == rankBest && it->lastStrikeMs < victim->lastStrikeMs))
                victim = it;
        }
        peers_.erase(victim);
    }
    PeerRecord fresh;
    fresh.peer = peer;
    peers_.push_back(fresh);
    return &peers_.back();
}

const HoleLedger::PeerRecord *HoleLedger::findPeer(uint32_t peer) const
{
    for (const auto &record : peers_)
        if (record.peer == peer)
            return &record;
    return nullptr;
}

uint32_t HoleLedger::decayedStrikes(const PeerRecord &record, uint32_t nowMs) const
{
    const uint32_t decayed = record.strikes == 0 ? 0 : (nowMs - record.lastStrikeMs) / kStrikeDecayMs;
    return record.strikes > decayed ? record.strikes - decayed : 0;
}

void HoleLedger::notePeerStrike(uint32_t peer, uint32_t nowMs)
{
    PeerRecord *record = peerRecord(peer);
    const uint32_t decayed = record->strikes == 0 ? 0 : (nowMs - record->lastStrikeMs) / kStrikeDecayMs;
    const uint32_t left = record->strikes > decayed ? record->strikes - decayed : 0;
    if (left == 0) {
        record->lastStrikeMs = nowMs; // nothing to decay: the next strike starts a fresh hour
        record->strikes = 1;
    } else {
        record->lastStrikeMs += decayed * kStrikeDecayMs; // keep the fractional hour for the next decay
        record->strikes = left < 0xFFFF ? (uint16_t)(left + 1) : 0xFFFF;
    }
    record->demoted = record->strikes >= kDemoteStrikes;
}

uint8_t HoleLedger::peerBudgetLeft(uint32_t peer, uint32_t nowMs) const
{
    const PeerRecord *record = findPeer(peer);
    if (record == nullptr)
        return kPeerRequestsPerWindow;
    const uint32_t strikes = decayedStrikes(*record, nowMs);
    const uint8_t budget = std::max<uint8_t>(1, kPeerRequestsPerWindow >> std::min<uint32_t>(strikes, 3));
    const bool windowOpen = record->windowSet && !Throttle::deadlinePassedAt(nowMs, record->windowStartMs + kPeerWindowMs);
    const uint8_t used = windowOpen ? record->used : 0;
    return used >= budget ? 0 : budget - used;
}

uint32_t HoleLedger::peerReadyAt(uint32_t peer, uint32_t nowMs) const
{
    if (peerBudgetLeft(peer, nowMs) > 0)
        return nowMs;
    return findPeer(peer)->windowStartMs + kPeerWindowMs;
}

void HoleLedger::setPeerLoss(uint32_t peer, uint8_t lossPercent, bool rated, uint16_t samples)
{
    PeerRecord *record = peerRecord(peer);
    record->lossPercent = lossPercent > 100 ? 100 : lossPercent;
    record->rated = rated;
    record->samples = samples;
}

void HoleLedger::notePeerServed(uint32_t peer)
{
    PeerRecord *record = const_cast<PeerRecord *>(findPeer(peer));
    if (record != nullptr)
        record->demoted = false;
}

uint8_t HoleLedger::rankedLoss(uint32_t peer, uint32_t nowMs) const
{
    if (isDemoted(peer, nowMs))
        return 101; // below every measured loss
    const PeerRecord *record = findPeer(peer);
    return record != nullptr && record->rated ? record->lossPercent : 50;
}

bool HoleLedger::isDemoted(uint32_t peer, uint32_t nowMs) const
{
    const PeerRecord *record = findPeer(peer);
    return record != nullptr && record->demoted && decayedStrikes(*record, nowMs) >= kDemoteStrikes;
}

uint16_t HoleLedger::rankedSamples(uint32_t peer) const
{
    const PeerRecord *record = findPeer(peer);
    return record == nullptr ? 0 : record->samples;
}

void HoleLedger::chargePeer(uint32_t peer, uint32_t nowMs)
{
    PeerRecord *record = peerRecord(peer);
    if (!record->windowSet || Throttle::deadlinePassedAt(nowMs, record->windowStartMs + kPeerWindowMs)) {
        record->windowStartMs = nowMs;
        record->windowSet = true;
        record->used = 0;
    }
    if (record->used < 0xFF)
        record->used++;
}

bool HoleLedger::hasHolesFrom(const uint8_t *root, uint32_t peer) const
{
    for (const auto &hole : holes_) {
        if (hole.state == HoleState::Quarantined || memcmp(hole.root, root, SFPP_HASH_SIZE) != 0)
            continue;
        for (const auto &source : hole.sources)
            if (source.peer == peer && !source.struck)
                return true;
    }
    return false;
}

bool HoleLedger::anyInFlight() const
{
    for (const auto &hole : holes_)
        if (hole.state == HoleState::InFlight)
            return true;
    return false;
}

void HoleLedger::release(const uint8_t *root, pinsketch::Element id)
{
    Hole *hole = findMutable(root, id);
    if (hole == nullptr || hole->state != HoleState::InFlight)
        return;
    for (auto &source : hole->sources)
        if (source.peer == hole->inFlightPeer && source.attempts > 0)
            source.attempts--;
    if (hole->attempts > 0)
        hole->attempts--;
    hole->state = HoleState::Open;
    hole->inFlightPeer = 0;
    persistHole(*hole);
}

void HoleLedger::forgetAll()
{
    for (auto &hole : holes_)
        dropStoredHole(hole);
    holes_.clear();
}

void HoleLedger::filled(const uint8_t *root, pinsketch::Element id)
{
    forget(root, id);
}

void HoleLedger::forget(const uint8_t *root, pinsketch::Element id)
{
    for (auto it = holes_.begin(); it != holes_.end();) {
        if (it->id == id && memcmp(it->root, root, SFPP_HASH_SIZE) == 0) {
            dropStoredHole(*it);
            it = holes_.erase(it);
        } else {
            ++it;
        }
    }
}

void HoleLedger::failed(const uint8_t *root, pinsketch::Element id, uint32_t nowMs)
{
    Hole *hole = findMutable(root, id);
    if (hole == nullptr || hole->state != HoleState::InFlight)
        return;
    const uint32_t peer = hole->inFlightPeer;
    hole->state = HoleState::Open;
    hole->inFlightPeer = 0;
    const PeerRecord *record = findPeer(peer);
    const uint32_t loss = record != nullptr && record->rated ? record->lossPercent : 0;
    const uint64_t scaled = (uint64_t)backoffMs(hole->attempts) * (100 + loss) / 100;
    hole->nextRetryMs = nowMs + (uint32_t)std::min<uint64_t>(scaled, maxBackoffMs_); // the cap holds for a lossy peer too
    bool otherLeft = false;
    SourceTry *asked = nullptr;
    for (auto &source : hole->sources) {
        if (source.peer == peer)
            asked = &source;
        else
            otherLeft = otherLeft || !source.struck;
    }
    if (asked != nullptr && asked->attempts >= 2 && otherLeft && !asked->struck) {
        asked->struck = true;
        notePeerStrike(peer, nowMs);
    }
    // A lone source silent this often never had the object to give: quarantine instead of asking all day.
    if (asked != nullptr && !otherLeft && !asked->struck && asked->attempts >= kSoleSourceAttempts) {
        asked->struck = true;
        notePeerStrike(peer, nowMs);
        hole->state = HoleState::Quarantined;
        hole->nextRetryMs = nowMs + maxBackoffMs_;
    }
    persistHole(*hole);
}

void HoleLedger::strike(const uint8_t *root, pinsketch::Element id, uint32_t peer, uint32_t nowMs)
{
    strikeSource(root, id, peer, nowMs, true);
}

void HoleLedger::notHeld(const uint8_t *root, pinsketch::Element id, uint32_t peer, uint32_t nowMs)
{
    strikeSource(root, id, peer, nowMs, false);
}

void HoleLedger::strikeSource(const uint8_t *root, pinsketch::Element id, uint32_t peer, uint32_t nowMs, bool againstPeer)
{
    Hole *hole = findMutable(root, id);
    if (hole == nullptr)
        return;
    bool anyLeft = false;
    for (auto &source : hole->sources) {
        if (source.peer == peer && !source.struck) {
            source.struck = true;
            if (againstPeer)
                notePeerStrike(peer, nowMs);
        }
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
    persistHole(*hole);
}

bool HoleLedger::quarantined(const uint8_t *root, pinsketch::Element id) const
{
    const Hole *hole = find(root, id);
    return hole != nullptr && hole->state == HoleState::Quarantined;
}

bool HoleLedger::reviveQuarantinedOnSummary(const uint8_t *root, pinsketch::Element id, uint32_t nowMs)
{
    Hole *hole = findMutable(root, id);
    if (hole == nullptr || hole->state != HoleState::Quarantined || hole->revivedOnSummary)
        return false;
    hole->state = HoleState::Open;
    hole->revivedOnSummary = true;
    hole->attempts = 0;
    for (auto &source : hole->sources) {
        source.struck = false;
        source.attempts = 0;
    }
    hole->nextRetryMs = nowMs; // a changed summary is a genuinely new difference
    persistHole(*hole);
    return true;
}

void HoleLedger::collectQuarantined(uint32_t nowMs, std::vector<DueRequest> &out) const
{
    out.clear();
    for (const auto &hole : holes_) {
        if (hole.state != HoleState::Quarantined || hole.id == kListingId)
            continue;
        DueRequest due;
        memcpy(due.root, hole.root, SFPP_HASH_SIZE);
        due.id = hole.id;
        due.peer = hole.sources.empty() ? 0 : hole.sources.front().peer;
        due.ageS = ageS(hole, nowMs);
        out.push_back(due);
    }
}

void HoleLedger::sourcesFor(const uint8_t *root, pinsketch::Element id, std::vector<uint32_t> &out) const
{
    out.clear();
    const Hole *hole = find(root, id);
    if (hole == nullptr)
        return;
    for (const auto &source : hole->sources)
        out.push_back(source.peer);
}

void HoleLedger::expire(uint32_t nowMs, uint32_t windowS)
{
    for (auto it = holes_.begin(); it != holes_.end();) {
        if (ageS(*it, nowMs) > windowS) {
            dropStoredHole(*it);
            it = holes_.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace sfppledger
