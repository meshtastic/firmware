#if __has_include("sqlite3.h")

#include "MeshService.h"
#include "RTC.h"
#include "SHA256.h"
#include "SfppInternal.h"
#include "StoreForwardPlusPlus.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "mesh/CryptoEngine.h"
#include "mesh/Throttle.h"
#include "meshUtils.h"
#include "modules/RoutingModule.h"
#include "sfpp/SfppFrame.h"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <utility>
#include <vector>

// The rolling 10 min serve window gives each requester about two frames (30 over 16 slots). An
// exchange spends two new slots, a listing and its item request, and a retry or serve-once re-ask
// one more, so a peer gets four exchanges (eight admissions) per window and then waits for one to
// age out instead of churning the table against a newcomer.
static constexpr uint8_t kAdmissionsPerPeer = 8;
static constexpr uint32_t kAdmissionWindowMs = kServeWindowMs;
static constexpr size_t kEnumAdmissionsMax = 256;

#ifdef PIO_UNIT_TESTING
std::vector<StoreForwardPlusPlusModule::TestQueuedFrame> StoreForwardPlusPlusModule::testQueuedFrames() const
{
    std::vector<TestQueuedFrame> out;
    for (const auto &requester : enumTxQueues)
        for (const auto &entry : requester.queue)
            out.push_back({requester.to, entry.to, entry.type, entry.id, entry.port, entry.lane, entry.windowS});
    return out;
}

size_t StoreForwardPlusPlusModule::testQueueLength(NodeNum requester) const
{
    for (const auto &entry : enumTxQueues)
        if (entry.to == requester)
            return entry.queue.size();
    return 0;
}
#endif

bool StoreForwardPlusPlusModule::serveBudgetAvailable(SfppSendLane lane)
{
    while (!serveWindowSends.empty() && clock_.elapsed(serveWindowSends.front().atMs, kServeWindowMs))
        serveWindowSends.pop_front();
    // Adverts draw on the whole window, replies and requests only on what is left after the reserve;
    // counting the two separately keeps an advert from eating a reply's share and vice versa.
    const bool advert = lane == SfppSendLane::Advert;
    const uint8_t cap = kSfppLaneCaps[static_cast<size_t>(lane)];
    uint8_t used = 0;
    for (const auto &spend : serveWindowSends)
        if ((spend.lane == SfppSendLane::Advert) == advert && (!advert || spend.lane == lane))
            used++;
    if (used >= cap)
        return false;
    return advert ? serveWindowSends.size() < kServeWindowFrames : true;
}

bool StoreForwardPlusPlusModule::consumeServeBudget(SfppSendLane lane)
{
    if (!serveBudgetAvailable(lane))
        return false;
    serveWindowSends.push_back({clock_.monoNowMs(), lane});
    return true;
}

// The fair-share record is found by node and lives for the whole serve window; an expired window
// starts a fresh share, but emptying the queue does not.
StoreForwardPlusPlusModule::RequesterShare &StoreForwardPlusPlusModule::shareFor(NodeNum to, uint32_t nowMs)
{
    for (auto &share : requesterShares) {
        if (share.to != to)
            continue;
        if (share.windowStartMs == 0 || clock_.elapsed(share.windowStartMs, kServeWindowMs)) {
            share.windowStartMs = nowMs;
            share.sentInWindow = 0;
        }
        return share;
    }
    if (requesterShares.size() >= kRequesterSharesMax)
        requesterShares.pop_front();
    requesterShares.push_back({to, nowMs, 0});
    return requesterShares.back();
}

ErrorCode StoreForwardPlusPlusModule::sendSfppPacket(meshtastic_MeshPacket *p, RxSource src, bool ccToPhone)
{
    if (portduino_config.sfpp_enum_listen_only) {
        if (p)
            packetPool.release(p);
        return ERRNO_DISABLED;
    }
    if (!txAllowed(false)) {
        if (p)
            packetPool.release(p);
        return ERRNO_DISABLED;
    }
    return service->sendToMesh(p, src, ccToPhone);
}

bool StoreForwardPlusPlusModule::servedToAnother(const uint8_t *root, pinsketch::Element id, uint32_t windowS, NodeNum requester,
                                                 uint32_t cooldownS)
{
    if (cooldownS == 0)
        return false;
    bool servedElsewhere = false;
    RecentServe *mine = nullptr; // this requester's refusal or retry
    for (auto &entry : recentServes) {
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

void StoreForwardPlusPlusModule::noteServed(const uint8_t *root, pinsketch::Element id, uint32_t windowS, NodeNum requester,
                                            ServeMark mark)
{
    static constexpr size_t kRecentServesMax = 256;
    const uint32_t keepMs = std::max(portduino_config.sfpp_serve_cooldown_s, portduino_config.sfpp_listing_cooldown_s) * 1000;
    while (!recentServes.empty() &&
           (recentServes.size() >= kRecentServesMax || clock_.elapsed(recentServes.front().atMs, keepMs)))
        recentServes.pop_front();
    RecentServe entry;
    memcpy(entry.root, root, SFPP_HASH_SIZE);
    entry.id = id;
    entry.windowS = windowS;
    entry.to = requester;
    entry.atMs = clock_.monoNowMs();
    entry.mark = mark;
    recentServes.push_back(entry);
}

bool StoreForwardPlusPlusModule::anyEnumQueuePending() const
{
    for (const auto &requester : enumTxQueues) {
        if (!requester.queue.empty())
            return true;
    }
    return false;
}

bool StoreForwardPlusPlusModule::enumRequesterHasQueued(NodeNum to, pinsketch::Element id) const
{
    if (id == 0)
        return false;
    for (const auto &requester : enumTxQueues) {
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
bool StoreForwardPlusPlusModule::enumRequesterHasListing(NodeNum to, const uint8_t *root, uint32_t windowS) const
{
    for (const auto &requester : enumTxQueues) {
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

void StoreForwardPlusPlusModule::noteRequesterActivity(NodeNum to)
{
    const uint32_t now = clock_.monoNowMs();
    for (auto &requester : enumTxQueues) {
        if (requester.to == to) {
            requester.lastUsedMs = now;
            return;
        }
    }
}

void StoreForwardPlusPlusModule::queueItemFrames(const std::vector<meshtastic_StoreForwardPlusPlus> &frames, NodeNum requester,
                                                 NodeNum dest, const sfppsr::Scope &scope, pinsketch::Element id,
                                                 meshtastic_PortNum port)
{
    (void)queueEnumFrames(frames, requester, dest, scope, "item_frame", id, port);
}

// One new requester slot is an admission. A peer that has spent its share waits for the rolling
// window to age an older admission out before it can take another.
bool StoreForwardPlusPlusModule::admitRequester(NodeNum peer, uint32_t nowMs)
{
    while (!enumAdmissions.empty() && clock_.elapsed(enumAdmissions.front().atMs, kAdmissionWindowMs))
        enumAdmissions.pop_front();
    uint8_t admitted = 0;
    for (const auto &entry : enumAdmissions)
        if (entry.peer == peer)
            admitted++;
    if (admitted >= kAdmissionsPerPeer)
        return false;
    if (enumAdmissions.size() >= kEnumAdmissionsMax)
        enumAdmissions.pop_front();
    enumAdmissions.push_back({peer, nowMs});
    return true;
}

StoreForwardPlusPlusModule::QueueResult
StoreForwardPlusPlusModule::queueEnumFrames(const std::vector<meshtastic_StoreForwardPlusPlus> &frames, NodeNum requester,
                                            NodeNum dest, const sfppsr::Scope &scope, const char *type, pinsketch::Element id,
                                            meshtastic_PortNum port, uint32_t windowS, SfppSendLane lane)
{
    const uint32_t now = clock_.monoNowMs();

    // Drop empty or expired requester entries so the table does not grow without bound.
    for (auto it = enumTxQueues.begin(); it != enumTxQueues.end();) {
        if (it->queue.empty() || clock_.elapsed(it->lastUsedMs, kEnumRequesterTtlMs))
            it = enumTxQueues.erase(it);
        else
            ++it;
    }

    // A requester that already spent its share of this window is queued and held for the next
    // window: refusing at enqueue would look like silence and could strike a healthy source. The
    // per-requester queue bound still keeps a churner from growing the table.
    size_t active = 0;
    bool requesterActive = false;
    for (const auto &entry : enumTxQueues) {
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
    for (auto &entry : enumTxQueues) {
        if (entry.to == requester) {
            slot = &entry;
            break;
        }
    }
    if (slot == nullptr) {
        if (enumTxQueues.size() >= kEnumMaxRequesters) {
            LOG_WARN("StoreForwardpp enumeration queue limit reached, dropping the request");
            return QueueResult::Refused;
        }
        if (!admitRequester(requester, now)) {
            LOG_WARN("StoreForwardpp requester admission limit reached, dropping the request");
            return QueueResult::Refused;
        }
        enumTxQueues.push_back(EnumRequester());
        slot = &enumTxQueues.back();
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
uint32_t StoreForwardPlusPlusModule::perRequesterIntervalMs() const
{
    uint32_t active = 0;
    for (const auto &entry : enumTxQueues)
        if (!entry.queue.empty())
            active++;
    const uint32_t requesters = active + 1; // the requester that asked has not queued yet
    const uint64_t roundRobinMs = (uint64_t)enumDrainIntervalMs() * requesters;
    return roundRobinMs > UINT32_MAX ? UINT32_MAX : (uint32_t)roundRobinMs;
}

bool StoreForwardPlusPlusModule::drainOneEnumFrame()
{
    // A requester's TTL covers the drain: each sent frame refreshes it, so a long reply survives.
    for (auto it = enumTxQueues.begin(); it != enumTxQueues.end();) {
        if (it->queue.empty() || clock_.elapsed(it->lastUsedMs, kEnumRequesterTtlMs))
            it = enumTxQueues.erase(it);
        else
            ++it;
    }
    if (!anyEnumQueuePending())
        return false;

    // One last-send timestamp across all requesters; do not reset it on enqueue.
    if (enumLastDrainMs != 0 && !clock_.elapsed(enumLastDrainMs, enumDrainIntervalMs()))
        return true;

    // Round-robin across requesters so one cannot starve another. One attempt per step; a failed
    // send leaves its frame queued for the next turn.
    const uint32_t nowMs = clock_.monoNowMs();
    size_t active = 0;
    for (const auto &entry : enumTxQueues)
        if (!entry.queue.empty())
            active++;
    const uint8_t fairShare = active == 0 ? kServeReplyFrames : (uint8_t)(kServeReplyFrames / active);
    bool deferred = false;
    for (size_t i = 0; i < enumTxQueues.size(); i++) {
        const size_t idx = (enumQueueCursor + i) % enumTxQueues.size();
        auto &requester = enumTxQueues[idx];
        if (requester.queue.empty())
            continue;
        RequesterShare &share = shareFor(requester.to, nowMs);
        if (share.sentInWindow >= (fairShare == 0 ? 1 : fairShare)) {
            deferred = true;
            continue;
        }
        const EnumOutgoing &out = requester.queue.front();
        if (!serveBudgetAvailable(out.lane)) {
            deferred = true; // the queue stays pending until the window rolls over
            continue;
        }

        const SendOutcome outcome = sendEnumMessage(out.msg, out.to, out.type, out.scope, 0, out.port, out.lane);
        if (outcome == SendOutcome::Sent) {
            requester.queue.pop_front();
            share.sentInWindow++;
            requester.lastUsedMs = nowMs; // a draining queue is alive however long the drain takes
        } else if (outcome == SendOutcome::Dropped) {
            requester.queue.pop_front(); // it can never go out; retrying would block the queue
        }
        enumQueueCursor = (idx + 1) % enumTxQueues.size();
        enumLastDrainMs = nowMs;
        return true;
    }
    return deferred;
}

#endif // has include sqlite3
