#if __has_include("sqlite3.h")

#include "SfppServer.h"

#include "SfppInternal.h"
#include "platform/portduino/PortduinoGlue.h"

#include <algorithm>
#include <cstring>

// The rolling 10 min serve window gives each requester about two frames (30 over 16 slots). An
// exchange spends two new slots, a listing and its item request, and a retry or serve-once re-ask
// one more, so a peer gets four exchanges (eight admissions) per window and then waits for one to
// age out instead of churning the table against a newcomer.
static constexpr uint8_t kAdmissionsPerPeer = 8;
static constexpr uint32_t kAdmissionWindowMs = kServeWindowMs;
static constexpr size_t kEnumAdmissionsMax = 256;

SfppServer::SfppServer(const SfppClock &clock, SendFn send) : clock_(clock), send_(std::move(send)) {}

bool SfppServer::budgetAvailable(SfppSendLane lane)
{
    while (!serveWindowSends_.empty() && clock_.elapsed(serveWindowSends_.front().atMs, kServeWindowMs))
        serveWindowSends_.pop_front();
    // Adverts draw on the whole window, replies and requests only on what is left after the reserve;
    // counting the two separately keeps an advert from eating a reply's share and vice versa.
    const bool advert = lane == SfppSendLane::Advert;
    const uint8_t cap = kSfppLaneCaps[static_cast<size_t>(lane)];
    uint8_t used = 0;
    for (const auto &spend : serveWindowSends_)
        if ((spend.lane == SfppSendLane::Advert) == advert && (!advert || spend.lane == lane))
            used++;
    if (used >= cap)
        return false;
    return advert ? serveWindowSends_.size() < kServeWindowFrames : true;
}

bool SfppServer::consume(SfppSendLane lane)
{
    if (!budgetAvailable(lane))
        return false;
    serveWindowSends_.push_back({clock_.monoNowMs(), lane});
    return true;
}

// The fair-share record is found by node and lives for the whole serve window; an expired window
// starts a fresh share, but emptying the queue does not.
SfppServer::RequesterShare &SfppServer::shareFor(NodeNum to, uint32_t nowMs)
{
    for (auto &share : requesterShares_) {
        if (share.to != to)
            continue;
        if (share.windowStartMs == 0 || clock_.elapsed(share.windowStartMs, kServeWindowMs)) {
            share.windowStartMs = nowMs;
            share.sentInWindow = 0;
        }
        return share;
    }
    if (requesterShares_.size() >= kRequesterSharesMax)
        requesterShares_.pop_front();
    requesterShares_.push_back({to, nowMs, 0});
    return requesterShares_.back();
}

bool SfppServer::servedToAnother(const uint8_t *root, pinsketch::Element id, uint32_t windowS, NodeNum requester,
                                 uint32_t cooldownS)
{
    if (cooldownS == 0)
        return false;
    bool servedElsewhere = false;
    RecentServe *mine = nullptr; // this requester's refusal or retry
    for (auto &entry : recentServes_) {
        if (entry.id != id || entry.windowS != windowS || memcmp(entry.root, root, SFPP_HASH_SIZE) != 0 ||
            clock_.elapsed(entry.atMs, cooldownS * 1000))
            continue;
        if (entry.mark == ServeMark::Served && entry.to != requester)
            servedElsewhere = true;
        else if (entry.mark != ServeMark::Served && entry.to == requester)
            mine = &entry;
    }
    if (!servedElsewhere)
        return false;
    if (mine != nullptr && mine->mark == ServeMark::Refused) {
        mine->mark = ServeMark::Retried; // one more serve per refusal, never more
        return false;
    }
    if (mine == nullptr)
        noteServed(root, id, windowS, requester, ServeMark::Refused);
    return true;
}

void SfppServer::noteServed(const uint8_t *root, pinsketch::Element id, uint32_t windowS, NodeNum requester, ServeMark mark)
{
    static constexpr size_t kRecentServesMax = 256;
    const uint32_t keepMs = std::max(portduino_config.sfpp_serve_cooldown_s, portduino_config.sfpp_listing_cooldown_s) * 1000;
    while (!recentServes_.empty() &&
           (recentServes_.size() >= kRecentServesMax || clock_.elapsed(recentServes_.front().atMs, keepMs)))
        recentServes_.pop_front();
    RecentServe entry;
    memcpy(entry.root, root, SFPP_HASH_SIZE);
    entry.id = id;
    entry.windowS = windowS;
    entry.to = requester;
    entry.atMs = clock_.monoNowMs();
    entry.mark = mark;
    recentServes_.push_back(entry);
}

bool SfppServer::anyPending() const
{
    for (const auto &requester : txQueues_) {
        if (!requester.queue.empty())
            return true;
    }
    return false;
}

bool SfppServer::hasQueued(NodeNum to, pinsketch::Element id) const
{
    if (id == 0)
        return false;
    for (const auto &requester : txQueues_) {
        if (requester.to != to)
            continue;
        for (const auto &out : requester.queue) {
            if (out.id == id)
                return true;
        }
    }
    return false;
}

// A listing already queued for this requester and window is the answer to a repeat request; asking
// again must not queue the pages twice.
bool SfppServer::hasListing(NodeNum to, const uint8_t *root, uint32_t windowS) const
{
    for (const auto &requester : txQueues_) {
        if (requester.to != to)
            continue;
        for (const auto &out : requester.queue) {
            if (out.id == 0 && out.windowS == windowS && out.scope.rootPrefixLen == SFPP_HASH_SIZE &&
                memcmp(out.scope.rootPrefix, root, SFPP_HASH_SIZE) == 0)
                return true;
        }
    }
    return false;
}

void SfppServer::forgetAll()
{
    txQueues_.clear();
    requesterShares_.clear();
    recentServes_.clear();
    queueCursor_ = 0;
    // serveWindowSends_ is the archive-wide budget, not root-keyed: keep it.
}

void SfppServer::noteActivity(NodeNum to)
{
    const uint32_t now = clock_.monoNowMs();
    for (auto &requester : txQueues_) {
        if (requester.to == to) {
            requester.lastUsedMs = now;
            return;
        }
    }
}

// One new requester slot is an admission. A peer that has spent its share waits for the rolling
// window to age an older admission out before it can take another.
bool SfppServer::admitRequester(NodeNum peer, uint32_t nowMs)
{
    while (!admissions_.empty() && clock_.elapsed(admissions_.front().atMs, kAdmissionWindowMs))
        admissions_.pop_front();
    uint8_t admitted = 0;
    for (const auto &entry : admissions_)
        if (entry.peer == peer)
            admitted++;
    if (admitted >= kAdmissionsPerPeer)
        return false;
    if (admissions_.size() >= kEnumAdmissionsMax)
        admissions_.pop_front();
    admissions_.push_back({peer, nowMs});
    return true;
}

SfppServer::QueueResult SfppServer::queue(const std::vector<meshtastic_StoreForwardPlusPlus> &frames, NodeNum requester,
                                          NodeNum dest, const sfppsr::Scope &scope, const char *type, pinsketch::Element id,
                                          meshtastic_PortNum port, uint32_t windowS, SfppSendLane lane)
{
    const uint32_t now = clock_.monoNowMs();

    // Drop empty or expired requester entries so the table does not grow without bound.
    for (auto it = txQueues_.begin(); it != txQueues_.end();) {
        if (it->queue.empty() || clock_.elapsed(it->lastUsedMs, kEnumRequesterTtlMs))
            it = txQueues_.erase(it);
        else
            ++it;
    }

    // A requester that already spent its share of this window is queued and held for the next
    // window: refusing at enqueue would look like silence and could strike a healthy source. The
    // per-requester queue bound still keeps a churner from growing the table.
    size_t active = 0;
    bool requesterActive = false;
    for (const auto &entry : txQueues_) {
        if (entry.queue.empty())
            continue;
        active++;
        requesterActive = requesterActive || entry.to == requester;
    }
    const size_t requesters = active + (requesterActive ? 0 : 1);
    const uint8_t shareCap = (uint8_t)std::max<uint32_t>(1, kServeReplyFrames / requesters);
    RequesterShare &share = shareFor(requester, now);
    if (share.sentInWindow >= shareCap) {
        LOG_INFO("SFPP-ENUM fair_share deferred requester=0x%08x sent=%u share=%u", requester, (unsigned)share.sentInWindow,
                 (unsigned)shareCap);
    }

    EnumRequester *slot = nullptr;
    for (auto &entry : txQueues_) {
        if (entry.to == requester) {
            slot = &entry;
            break;
        }
    }
    if (slot == nullptr) {
        if (txQueues_.size() >= kEnumMaxRequesters) {
            LOG_WARN("StoreForwardpp enumeration queue limit reached, dropping the request");
            return QueueResult::Refused;
        }
        if (!admitRequester(requester, now)) {
            LOG_WARN("StoreForwardpp requester admission limit reached, dropping the request");
            return QueueResult::Refused;
        }
        txQueues_.push_back(EnumRequester());
        slot = &txQueues_.back();
        slot->to = requester;
        slot->lastUsedMs = now;
    }

    // Per-requester budget (2 x 32 x 4 frames); one requester cannot starve the others. Refuse a
    // request that would overflow whole, so no partial reply drains after the caller is told so.
    if (slot->queue.size() + frames.size() > kEnumTxQueueMax) {
        LOG_WARN("StoreForwardpp item frame queue full, dropping the request");
        slot->lastUsedMs = now;
        return QueueResult::Truncated;
    }
    for (const auto &frame : frames) {
        EnumOutgoing out;
        out.msg = frame;
        out.to = dest;
        out.scope = scope;
        out.type = type;
        out.id = id;
        out.windowS = windowS;
        out.port = port;
        out.lane = lane;
        slot->queue.push_back(out);
    }
    slot->lastUsedMs = now;
    return QueueResult::Queued;
}

// What one more requester would see between frames: the drain shared round-robin with every
// requester already queued. The serve window's pauses are a protocol constant the requester models.
uint32_t SfppServer::declaredIntervalMs() const
{
    uint32_t active = 0;
    for (const auto &entry : txQueues_)
        if (!entry.queue.empty())
            active++;
    const uint32_t requesters = active + 1; // the requester that asked has not queued yet
    const uint64_t roundRobinMs = (uint64_t)enumDrainIntervalMs() * requesters;
    return roundRobinMs > UINT32_MAX ? UINT32_MAX : (uint32_t)roundRobinMs;
}

bool SfppServer::pacerFree(uint32_t) const
{
    return lastDrainMs_ == 0 || clock_.elapsed(lastDrainMs_, enumDrainIntervalMs());
}

void SfppServer::notePacerUsed(uint32_t nowMs)
{
    lastDrainMs_ = nowMs;
}

bool SfppServer::drainOne(uint32_t nowMs)
{
    // A requester's TTL covers the drain: each sent frame refreshes it, so a long reply survives.
    for (auto it = txQueues_.begin(); it != txQueues_.end();) {
        if (it->queue.empty() || clock_.elapsed(it->lastUsedMs, kEnumRequesterTtlMs))
            it = txQueues_.erase(it);
        else
            ++it;
    }
    if (!anyPending())
        return false;

    // One last-send timestamp across all requesters; do not reset it on enqueue.
    if (lastDrainMs_ != 0 && !clock_.elapsed(lastDrainMs_, enumDrainIntervalMs()))
        return true;

    // Round-robin across requesters so one cannot starve another. One attempt per step; a failed
    // send leaves its frame queued for the next turn.
    size_t active = 0;
    for (const auto &entry : txQueues_)
        if (!entry.queue.empty())
            active++;
    const uint8_t fairShare = active == 0 ? kServeReplyFrames : (uint8_t)(kServeReplyFrames / active);
    bool deferred = false;
    for (size_t i = 0; i < txQueues_.size(); i++) {
        const size_t idx = (queueCursor_ + i) % txQueues_.size();
        auto &requester = txQueues_[idx];
        if (requester.queue.empty())
            continue;
        const EnumOutgoing &out = requester.queue.front();
        const bool itemFrame = out.id != 0; // out dangles once the queue pops it
        RequesterShare &share = shareFor(requester.to, nowMs);
        if (share.sentInWindow >= (fairShare == 0 ? 1 : fairShare)) {
            deferred = true;
            continue;
        }
        if (!budgetAvailable(out.lane)) {
            deferred = true; // the queue stays pending until the window rolls over
            continue;
        }

        const SfppSendOutcome outcome = send_(out.msg, out.to, out.type, out.scope, 0, out.port, out.lane);
        if (outcome == SfppSendOutcome::Sent) {
            requester.queue.pop_front();
            share.sentInWindow++;
            requester.lastUsedMs = nowMs; // a draining queue is alive however long the drain takes
        } else if (outcome == SfppSendOutcome::Dropped) {
            requester.queue.pop_front(); // it can never go out; retrying would block the queue
        }
        queueCursor_ = (idx + 1) % txQueues_.size();
        lastDrainMs_ = nowMs;
        return true;
    }
    return deferred;
}

#ifdef PIO_UNIT_TESTING
std::vector<SfppServer::QueuedFrame> SfppServer::queuedFrames() const
{
    std::vector<QueuedFrame> out;
    for (const auto &requester : txQueues_)
        for (const auto &entry : requester.queue)
            out.push_back({requester.to, entry.to, entry.type, entry.id, entry.port, entry.lane, entry.windowS});
    return out;
}

size_t SfppServer::queueLength(NodeNum requester) const
{
    for (const auto &entry : txQueues_)
        if (entry.to == requester)
            return entry.queue.size();
    return 0;
}
#endif

#endif // has include sqlite3
