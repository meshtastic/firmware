#if __has_include("sqlite3.h")

#include "SfppPuller.h"

#include "SfppInternal.h"
#include "mesh/Throttle.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>

// Listings assembled at once, and how long a partial one is kept.
static constexpr size_t kListingsMax = 4;
static constexpr uint32_t kListingStaleMs = 5 * 60 * 1000;
// Short IDs one collision probe may hold open; a larger shared set is quarantined without one.
static constexpr size_t kProbeMax = 64;

SfppPuller::SfppPuller(SfppStore &store, sfppledger::HoleLedger &ledger, sfpplink::PeerLinks &peerLinks, SendFn send,
                       const SfppClock &clock, Host host)
    : store_(store), ledger_(ledger), peerLinks_(peerLinks), send_(std::move(send)), clock_(clock), host_(std::move(host))
{
}

bool SfppPuller::noteAdvertDifference(const sfppsr::Advert &advert, sfppsr::BucketSummary &local, const uint8_t *root,
                                      NodeNum peer, uint32_t windowS, uint32_t marginS)
{
    char rootHex[9];
    formatRootHex(root, SFPP_HASH_SIZE, rootHex);
    auto logDecode = [&](const char *result, size_t decoded, size_t promoted, size_t missing) {
        LOG_INFO("SFPP-ENUM sketch_decode result=%s root=%s capacity=%u decoded=%u promoted=%u missing=%u", result, rootHex,
                 (unsigned)advert.sketch.capacity(), (unsigned)decoded, (unsigned)promoted, (unsigned)missing);
    };

    std::vector<pinsketch::Element> difference;
    if (!local.difference(advert.sketch, difference)) {
        logDecode("fail", 0, 0, 0);
        return false;
    }

    std::vector<pinsketch::Element> advertised;
    store_.collectWindowIds(root, SFPP_HASH_SIZE, windowS, marginS, advertised, nullptr, true);
    std::sort(advertised.begin(), advertised.end());
    advertised.erase(std::unique(advertised.begin(), advertised.end()), advertised.end());
    std::vector<pinsketch::Element> own;
    store_.collectWindowKnownIds(root, SFPP_HASH_SIZE, windowS, marginS, own);
    std::sort(own.begin(), own.end());
    own.erase(std::unique(own.begin(), own.end()), own.end());

    // The decoded set is the symmetric difference of the two advertised sets; the peer's side of it,
    // less what we already know (settled or held as a hole), is what to fetch.
    std::vector<pinsketch::Element> peerOnly;
    std::set_difference(difference.begin(), difference.end(), advertised.begin(), advertised.end(), std::back_inserter(peerOnly));
    std::vector<pinsketch::Element> missing;
    std::set_difference(peerOnly.begin(), peerOnly.end(), own.begin(), own.end(), std::back_inserter(missing));

    // Cheap cardinality check: a wrong over-capacity decode names IDs the peer does not hold, and
    // its own-only and peer-only counts will not reconstruct the advertised count.
    const size_t ownOnly = difference.size() - peerOnly.size();
    if (ownOnly > local.count() || advert.count != local.count() - (uint32_t)ownOnly + (uint32_t)peerOnly.size()) {
        logDecode("bad_checksum", difference.size(), 0, missing.size());
        return false;
    }
    host_.notePeerDifference(peer, root, (uint32_t)difference.size());

    // A peer ID we already hold in scratch needs no fetch; promote it into the store.
    const size_t missingBefore = missing.size();
    host_.promoteScratch(root, sfppsr::kWholeSetBucket, missing, nullptr);
    const uint32_t nowMs = clock_.monoNowMs();
    for (pinsketch::Element id : missing)
        ledger_.noteHole(root, id, peer, 0, nowMs);
    logDecode("ok", difference.size(), missingBefore - missing.size(), missing.size());
    if (!missing.empty())
        host_.wakeSoon();
    return true;
}

void SfppPuller::noteListingPage(const meshtastic_MeshPacket &mp, const sfppsr::ShortIdList &list, const uint8_t *root)
{
    const uint32_t nowMs = clock_.monoNowMs();
    bool answeredUs = false;
    PullRequest *pull = pullFrom(root, mp.from, true);
    if (pull) {
        pull->rx++;
        pull->rxBytes += mp.decoded.payload.size;
        notePullProgress(*pull, mp.from, root);
        noteInboundReply(mp.from);
        answeredUs = true;
    }

    ListingAssembly *page = nullptr;
    for (auto &entry : listings_) {
        if (entry.peer == mp.from && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
            page = &entry;
            break;
        }
    }
    if (page && (page->total != list.frameTotal || clock_.elapsed(page->heardMs, kListingStaleMs))) {
        // A different framing or a stale record restarts the assembly.
        page->total = list.frameTotal;
        page->seenCount = 0;
        memset(page->seen, 0, sizeof(page->seen));
        page->ids.clear();
        page->ages.clear();
    }
    if (!page) {
        if (listings_.size() >= kListingsMax)
            listings_.erase(listings_.begin());
        ListingAssembly entry = {};
        memcpy(entry.root, root, SFPP_HASH_SIZE);
        entry.peer = mp.from;
        entry.total = list.frameTotal;
        listings_.push_back(entry);
        page = &listings_.back();
    }
    page->heardMs = nowMs;
    if (page->seen[list.frameIndex])
        return;
    page->seen[list.frameIndex] = true;
    page->seenCount++;
    page->ids.insert(page->ids.end(), list.ids.begin(), list.ids.end());
    page->ages.insert(page->ages.end(), list.ids.size(), list.youngestAgeS);
    if (page->seenCount < page->total)
        return;

    std::vector<pinsketch::Element> listed = std::move(page->ids);
    const std::vector<uint32_t> ages = std::move(page->ages);
    listings_.erase(listings_.begin() + (page - listings_.data()));

    // A completed listing from a source fills the listing hole, ours or overheard.
    const sfppledger::Hole *hole = ledger_.find(root, sfppledger::HoleLedger::kListingId);
    if (hole && hole->state != sfppledger::HoleState::Quarantined) {
        for (const auto &source : hole->sources)
            if (source.peer == mp.from) {
                ledger_.filled(root, sfppledger::HoleLedger::kListingId);
                break;
            }
    }
    onListingComplete(root, mp.from, listed, ages, answeredUs);
    if (answeredUs) {
        for (size_t i = 0; i < pulls_.size(); i++)
            if (pulls_[i].listing && pulls_[i].peer == mp.from && memcmp(pulls_[i].root, root, SFPP_HASH_SIZE) == 0) {
                endPull(i, "listed");
                break;
            }
    }
}

void SfppPuller::onListingComplete(const uint8_t *root, NodeNum peer, std::vector<pinsketch::Element> &listed,
                                   const std::vector<uint32_t> &ages, bool answeredUs)
{
    std::vector<std::pair<pinsketch::Element, uint32_t>> listedAge;
    for (size_t i = 0; i < listed.size() && i < ages.size(); i++)
        listedAge.push_back({listed[i], ages[i]});
    std::sort(listedAge.begin(), listedAge.end());
    auto ageOf = [&](pinsketch::Element id) {
        auto it = std::lower_bound(listedAge.begin(), listedAge.end(), std::make_pair(id, (uint32_t)0));
        uint32_t age = 0;
        for (; it != listedAge.end() && it->first == id; ++it)
            age = std::max(age, it->second); // every page's youngest age is a lower bound; take the tightest
        return age;
    };
    std::sort(listed.begin(), listed.end());
    listed.erase(std::unique(listed.begin(), listed.end()), listed.end());
    const SharedWindow window = host_.sharedWindow(peer, root);
    std::vector<pinsketch::Element> own;
    store_.collectWindowKnownIds(root, SFPP_HASH_SIZE, window.windowS, window.marginS, own);
    std::sort(own.begin(), own.end());
    own.erase(std::unique(own.begin(), own.end()), own.end());
    std::vector<pinsketch::Element> missing;
    std::set_difference(listed.begin(), listed.end(), own.begin(), own.end(), std::back_inserter(missing));
    std::vector<pinsketch::Element> ownOnly;
    std::set_difference(own.begin(), own.end(), listed.begin(), listed.end(), std::back_inserter(ownOnly));
    host_.notePeerDifference(peer, root, (uint32_t)(missing.size() + ownOnly.size()));
    std::vector<PromotedRow> promoted;
    host_.promoteScratch(root, sfppsr::kWholeSetBucket, missing, &promoted);

    char rootHex[9];
    formatRootHex(root, SFPP_HASH_SIZE, rootHex);
    LOG_INFO("SFPP-ENUM listing root=%s peer=0x%08x ids=%u missing=%u answered=%d", rootHex, peer, (unsigned)listed.size(),
             (unsigned)missing.size(), answeredUs ? 1 : 0);

    const uint32_t nowMs = clock_.monoNowMs();
    if (answeredUs) {
        // A listing names what its sender can serve now. If it names an object this peer went quiet
        // on and we quarantined, ask that source once more instead of excluding it for good.
        for (pinsketch::Element id : listed) {
            const sfppledger::Hole *hole = ledger_.find(root, id);
            if (hole == nullptr || hole->state != sfppledger::HoleState::Quarantined)
                continue;
            for (const auto &source : hole->sources)
                if (source.peer == peer) {
                    ledger_.reviveQuarantinedOnSummary(root, id, nowMs);
                    break;
                }
        }
    }
    if (!missing.empty()) {
        if (!answeredUs) {
            // An overheard listing only names another source for holes we already have: anyone can
            // send one, so it must not open holes on every archive that hears it.
            for (pinsketch::Element id : missing)
                if (ledger_.find(root, id) != nullptr)
                    ledger_.noteHole(root, id, peer, ageOf(id), nowMs);
            return;
        }
        for (pinsketch::Element id : missing)
            ledger_.noteHole(root, id, peer, ageOf(id), nowMs);
        host_.wakeSoon();
        return;
    }
    if (!answeredUs || listed.empty() || host_.summaryMatchesPeer(root, peer))
        return;
    // A listed ID we know only as settled or as a content-less hole is a known difference, not a
    // hidden second object behind a shared ID.
    std::vector<pinsketch::Element> advertised;
    store_.collectWindowIds(root, SFPP_HASH_SIZE, window.windowS, window.marginS, advertised, nullptr, true);
    std::sort(advertised.begin(), advertised.end());
    advertised.erase(std::unique(advertised.begin(), advertised.end()), advertised.end());
    // A listed ID we know only as settled or as a content-less hole is a known difference, but the
    // advertised IDs beside it still need the collision probe.
    std::vector<pinsketch::Element> probeList;
    std::set_intersection(listed.begin(), listed.end(), advertised.begin(), advertised.end(), std::back_inserter(probeList));
    if (probeList.empty())
        return;
    // Count objects, not unique short IDs: a hidden second object behind a shared ID still needs the
    // probe. The peer is behind only when both sides carry one object per listed ID and it lists a
    // strict subset of ours.
    uint32_t peerObjects = (uint32_t)listed.size();
    const PeerAdvert advert = host_.peerAdvert(peer, root);
    if (advert.found && advert.summaryKnown)
        peerObjects = advert.advertCount;
    sfppsr::BucketSummary ownSummary(4);
    store_.buildAdvertSummary(root, SFPP_HASH_SIZE, 4, window.windowS, window.marginS, ownSummary);
    const bool peerHasHidden = peerObjects > listed.size();
    const bool ownHasHidden = ownSummary.count() > advertised.size();
    if (!peerHasHidden && !ownHasHidden && probeList.size() < advertised.size())
        return;
    if (!promoted.empty()) {
        // A promotion the peer's checksum does not confirm is a collision: undo it and fetch the peer's object.
        LOG_INFO("SFPP-ENUM promotion_undone root=%s peer=0x%08x rows=%u", rootHex, peer, (unsigned)promoted.size());
        for (const auto &row : promoted) {
            store_.deleteCanon(row.hash);
            ledger_.noteHole(root, row.id, peer, 0, nowMs);
        }
        host_.wakeSoon();
        return;
    }

    // Every listed ID is held but the checksum differs: a short ID may hide a second object. Ask for
    // every object the shared IDs name; if the checksum still differs, the difference is quarantined.
    if (probes_.size() + probeList.size() > kProbeMax) {
        LOG_INFO("SFPP-ENUM collision_quarantined root=%s peer=0x%08x ids=%u (too many to probe)", rootHex, peer,
                 (unsigned)probeList.size());
        ledger_.noteHole(root, sfppledger::HoleLedger::kListingId, peer, 0, nowMs);
        ledger_.strike(root, sfppledger::HoleLedger::kListingId, peer, nowMs);
        return;
    }
    LOG_INFO("SFPP-ENUM collision_probe root=%s peer=0x%08x ids=%u", rootHex, peer, (unsigned)probeList.size());
    for (pinsketch::Element id : probeList) {
        ProbeId probe;
        memcpy(probe.root, root, SFPP_HASH_SIZE);
        probe.peer = peer;
        probe.id = id;
        probes_.push_back(probe);
        ledger_.noteHole(root, id, peer, 0, nowMs);
    }
    host_.wakeSoon();
}

bool SfppPuller::noteFrameProgress(NodeNum peer, const uint8_t *root, bool listing, size_t payloadBytes)
{
    PullRequest *pull = pullFrom(root, peer, listing);
    if (!pull)
        return false;
    pull->rx++;
    pull->rxBytes += payloadBytes;
    notePullProgress(*pull, peer, root);
    // While we are pulling from this peer, a frame to any requester shows it is busy, not silent.
    noteInboundReply(peer);
    return true;
}

SfppPuller::PullRequest *SfppPuller::pullFrom(const uint8_t *root, NodeNum peer, bool listing)
{
    for (auto &pull : pulls_)
        if (pull.peer == peer && pull.listing == listing && memcmp(pull.root, root, SFPP_HASH_SIZE) == 0)
            return &pull;
    return nullptr;
}

void SfppPuller::endPull(size_t index, const char *result)
{
    const PullRequest &pull = pulls_[index];
    // A poisoned source is struck already; anything else is a sample of how much of the request arrived.
    if (strcmp(result, "poisoned") != 0) {
        if (pull.listing)
            peerLinks_.noteExchange(pull.peer, 1, pull.rx > 0 ? 1 : 0);
        else // only what the asked peer delivered, out of what no one else filled first
            peerLinks_.noteExchange(pull.peer, pull.asked - std::min(pull.byOthers, pull.asked), pull.fromPeer);
        host_.notePeerLink(pull.peer);
        if (pull.listing ? pull.rx > 0 : pull.fromPeer > 0)
            ledger_.notePeerServed(pull.peer); // a filed object, not a frame refused after it arrived
    }
    char rootHex[9];
    formatRootHex(pull.root, SFPP_HASH_SIZE, rootHex);
    LOG_INFO("SFPP-ENUM exchange end role=puller root=%s kind=%s result=%s peer=0x%08x recovered=%u rx=%u rx_bytes=%u", rootHex,
             pull.listing ? "listing" : "items", result, pull.peer, pull.recovered, pull.rx, pull.rxBytes);
    pulls_.erase(pulls_.begin() + index);
}

void SfppPuller::notePullProgress(PullRequest &pull, NodeNum peer, const uint8_t *root)
{
    const uint32_t nowMs = clock_.monoNowMs();
    while (!pull.rxMs.empty() && Throttle::deadlinePassedAt(nowMs, pull.rxMs.front() + kServeWindowMs))
        pull.rxMs.pop_front();
    pull.rxMs.push_back(nowMs);
    uint32_t pauseMs = 0;
    if (pull.rxMs.size() >= kServeReplyFrames)
        pauseMs = pull.rxMs.front() + kServeWindowMs - nowMs;
    pull.deadlineMs = nowMs + pauseMs + 2 * host_.peerDrainMs(peer, root) + kFrameSlackMs;
}

void SfppPuller::noteInboundReply(NodeNum from)
{
    const uint32_t nowMs = clock_.monoNowMs();
    while (!recentReplyFrames.empty() && Throttle::deadlinePassedAt(nowMs, recentReplyFrames.front().atMs + kServeWindowMs))
        recentReplyFrames.pop_front();
    auto eraseOldestOf = [&](NodeNum peer) {
        for (auto it = recentReplyFrames.begin(); it != recentReplyFrames.end(); ++it) {
            if (it->from == peer) {
                recentReplyFrames.erase(it);
                return true;
            }
        }
        return false;
    };
    // Keep each peer's own bounded history so a flood from one sender cannot push another's records
    // out of the deque.
    static constexpr size_t kPerPeerReplyFramesMax = (size_t)kServeReplyFrames * 2;
    size_t mine = 0;
    for (const auto &entry : recentReplyFrames)
        if (entry.from == from)
            mine++;
    while (mine >= kPerPeerReplyFramesMax && eraseOldestOf(from))
        mine--;
    static constexpr size_t kRecentReplyFramesMax = 256;
    while (recentReplyFrames.size() >= kRecentReplyFramesMax) {
        if (!eraseOldestOf(from))
            return; // full of other peers: drop this frame rather than evict their history
    }
    recentReplyFrames.push_back({from, nowMs});
}

// How long a peer's spent reply budget holds a fresh request back, even one too small to earn a
// pause of its own: the oldest of the last window's frames has to age out before it can send more.
uint32_t SfppPuller::replyWindowPauseMs(NodeNum peer, uint32_t nowMs) const
{
    uint32_t oldest = 0;
    size_t count = 0;
    bool have = false;
    for (const auto &entry : recentReplyFrames) {
        if (entry.from != peer || Throttle::deadlinePassedAt(nowMs, entry.atMs + kServeWindowMs))
            continue;
        count++;
        if (!have || (int32_t)(entry.atMs - oldest) < 0) {
            oldest = entry.atMs;
            have = true;
        }
    }
    if (count < kServeReplyFrames)
        return 0;
    const uint32_t rollMs = oldest + kServeWindowMs;
    return Throttle::deadlinePassedAt(nowMs, rollMs) ? 0 : rollMs - nowMs;
}

// The whole reply at the declared pace, plus one serve-window pause for every full reply budget it
// spans, plus any wait already owed from frames heard in the current window.
uint32_t SfppPuller::pullDeadlineMs(uint32_t frames, NodeNum peer, const uint8_t *root) const
{
    const uint32_t nowMs = clock_.monoNowMs();
    const uint64_t paced = 2ull * (frames + 1) * host_.peerDrainMs(peer, root) + kEnumRetryMs;
    const uint64_t pauses = (uint64_t)(frames / kServeReplyFrames) * kServeWindowMs;
    const uint64_t total = paced + pauses + replyWindowPauseMs(peer, nowMs);
    return nowMs + (uint32_t)std::min<uint64_t>(total, INT32_MAX);
}

void SfppPuller::finishProbeId(const uint8_t *root, NodeNum peer, pinsketch::Element id)
{
    uint8_t probeRoot[SFPP_HASH_SIZE];
    memcpy(probeRoot, root, SFPP_HASH_SIZE); // root may point into an entry erased below
    probes_.erase(std::remove_if(probes_.begin(), probes_.end(),
                                 [&](const ProbeId &probe) {
                                     return probe.id == id && probe.peer == peer &&
                                            memcmp(probe.root, probeRoot, SFPP_HASH_SIZE) == 0;
                                 }),
                  probes_.end());
    ledger_.filled(probeRoot, id);
    for (const auto &probe : probes_)
        if (probe.peer == peer && memcmp(probe.root, probeRoot, SFPP_HASH_SIZE) == 0)
            return; // the probe is still running
    if (host_.summaryMatchesPeer(probeRoot, peer))
        return;
    char rootHex[9];
    formatRootHex(probeRoot, SFPP_HASH_SIZE, rootHex);
    LOG_INFO("SFPP-ENUM collision_suspected root=%s peer=0x%08x", rootHex, peer);
    const uint32_t nowMs = clock_.monoNowMs();
    ledger_.noteHole(probeRoot, sfppledger::HoleLedger::kListingId, peer, 0, nowMs);
    ledger_.strike(probeRoot, sfppledger::HoleLedger::kListingId, peer, nowMs);
}

void SfppPuller::expirePulls()
{
    const uint32_t nowMs = clock_.monoNowMs();
    for (size_t i = 0; i < pulls_.size();) {
        PullRequest &pull = pulls_[i];
        if (!Throttle::deadlinePassedAt(nowMs, pull.deadlineMs)) {
            i++;
            continue;
        }
        if (pull.listing)
            ledger_.failed(pull.root, sfppledger::HoleLedger::kListingId, nowMs);
        const std::vector<pinsketch::Element> ids = pull.ids;
        const NodeNum peer = pull.peer;
        uint8_t root[SFPP_HASH_SIZE];
        memcpy(root, pull.root, SFPP_HASH_SIZE);
        endPull(i, "stalled");
        for (pinsketch::Element id : ids) {
            bool probe = false;
            for (const auto &entry : probes_)
                probe = probe || (entry.id == id && entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0);
            if (probe)
                finishProbeId(root, peer, id); // the source went quiet: it has served all it has
            else
                ledger_.failed(root, id, nowMs);
        }
    }
}

bool SfppPuller::ledgerDueNow() const
{
    uint32_t dueAt = 0;
    return ledger_.nextDueAt(dueAt, clock_.monoNowMs()) && Throttle::deadlinePassedAt(clock_.monoNowMs(), dueAt);
}

void SfppPuller::sendDuePull()
{
    if (portduino_config.sfpp_enum_listen_only)
        return;
    const uint32_t nowMs = clock_.monoNowMs();
    // One request per pacer slot, shared with the item drain on this node.
    if (!host_.pacerFree(nowMs))
        return;
    if (!ledgerDueNow() || !host_.pullAllowed())
        return; // a gate refusal leaves the hole due

    sfppledger::DueRequest due;
    bool found = false;
    for (int tries = 0; tries < 8 && !found && ledgerDueNow(); tries++)
        found = ledger_.nextDue(nowMs, due); // a hole whose sources are all struck is quarantined instead
    if (!found)
        return;

    sfppsr::Scope scope;
    copyScopeRoot(due.root, SFPP_HASH_SIZE, scope, sfppsr::kWholeSetBucket);
    PullRequest pull;
    memcpy(pull.root, due.root, SFPP_HASH_SIZE);
    pull.peer = due.peer;
    pull.listing = due.id == sfppledger::HoleLedger::kListingId;
    char rootHex[9];
    formatRootHex(due.root, SFPP_HASH_SIZE, rootHex);
    meshtastic_StoreForwardPlusPlus msg;

    if (pull.listing) {
        if (!sfppsr::buildEnumRequest(msg)) {
            ledger_.failed(due.root, due.id, nowMs);
            return;
        }
        uint32_t pages = 8;
        const PeerAdvert advert = host_.peerAdvert(due.peer, due.root);
        if (advert.found)
            pages = std::min<uint32_t>(advert.storeSize / sfppwire::maxShortIdsPerFrame(sfppWireLimits()) + 1, 255); // wire limit
        pull.deadlineMs = pullDeadlineMs(pages, due.peer, due.root);
        host_.notePacerUsed(nowMs);
        pulls_.push_back(pull);
        LOG_INFO("SFPP-ENUM exchange begin role=puller root=%s kind=listing peer=0x%08x", rootHex, due.peer);
        // Broadcast so every archive hears the listing it asks for; only the named peer answers.
        msg.encapsulated_to = due.peer;
        settlePullSend(
            send_(msg, NODENUM_BROADCAST, "enum_req", scope, 0, meshtastic_PortNum_UNKNOWN_APP, SfppSendLane::Request));
        return;
    }

    // This source's due holes, up to a frame of IDs; one already held is closed instead.
    auto isProbe = [&](pinsketch::Element id) {
        for (const auto &probe : probes_)
            if (probe.id == id && probe.peer == due.peer && memcmp(probe.root, due.root, SFPP_HASH_SIZE) == 0)
                return true;
        return false;
    };
    const size_t perFrame = sfppwire::maxShortIdsPerFrame(sfppWireLimits());
    auto take = [&](pinsketch::Element id) {
        if (!isProbe(id) && host_.holdsInWindow(due.root, id))
            ledger_.filled(due.root, id);
        else
            pull.ids.push_back(id);
    };
    take(due.id);
    sfppledger::DueRequest more;
    while (pull.ids.size() < perFrame && ledger_.nextDueFrom(nowMs, due.root, due.peer, more))
        take(more.id);
    if (pull.ids.empty())
        return;
    if (!sfppsr::buildItemRequest(pull.ids, msg)) {
        for (pinsketch::Element id : pull.ids)
            ledger_.failed(due.root, id, nowMs);
        return;
    }
    pull.deadlineMs = pullDeadlineMs((uint32_t)pull.ids.size() * kFramesPerObject, due.peer, due.root);
    pull.asked = (uint32_t)pull.ids.size();
    host_.notePacerUsed(nowMs);
    LOG_INFO("SFPP-ENUM exchange begin role=puller root=%s kind=items peer=0x%08x ids=%u", rootHex, due.peer,
             (unsigned)pull.ids.size());
    pulls_.push_back(pull);
    settlePullSend(send_(msg, due.peer, "item_req", scope, 0, meshtastic_PortNum_UNKNOWN_APP, SfppSendLane::Request));
}

// The pull just queued: a refusal is not an attempt (its holes are due again); a frame that can
// never go out (no channel derives its root any more) forgets its holes.
void SfppPuller::settlePullSend(SfppSendOutcome outcome)
{
    if (pulls_.empty())
        return;
    if (outcome == SfppSendOutcome::Sent) {
        ledger_.chargePeer(pulls_.back().peer, clock_.monoNowMs()); // one request, however many holes it carries
        return;
    }
    const size_t index = pulls_.size() - 1;
    if (outcome == SfppSendOutcome::Refused) {
        releasePull(index);
        return;
    }
    const PullRequest pull = pulls_[index];
    pulls_.erase(pulls_.begin() + index);
    if (pull.listing)
        ledger_.forget(pull.root, sfppledger::HoleLedger::kListingId);
    for (pinsketch::Element id : pull.ids)
        ledger_.forget(pull.root, id);
}

// A refused send is not an attempt: its holes are due again at the next pacer slot.
void SfppPuller::releasePull(size_t index)
{
    const PullRequest pull = pulls_[index];
    pulls_.erase(pulls_.begin() + index);
    if (pull.listing)
        ledger_.release(pull.root, sfppledger::HoleLedger::kListingId);
    for (pinsketch::Element id : pull.ids)
        ledger_.release(pull.root, id);
}

void SfppPuller::pump()
{
    expirePulls();
    ledger_.expire(clock_.monoNowMs(), configuredWindowHours() * 60 * 60);
    sendDuePull();
    settleQuarantinedHoles();
}

void SfppPuller::settleQuarantinedHoles()
{
    const uint32_t nowMs = clock_.monoNowMs();
    std::vector<sfppledger::DueRequest> pending;
    ledger_.collectQuarantined(nowMs, pending);
    std::vector<uint32_t> sources;
    std::vector<pinsketch::Element> difference;
    for (const auto &due : pending) {
        if (store_.hasSettledHole(due.root, SFPP_HASH_SIZE, due.id, SfppStore::SettledReason::Quarantined))
            continue; // already folded
        ledger_.sourcesFor(due.root, due.id, sources);
        for (uint32_t peer : sources) {
            const PeerAdvert known = host_.peerAdvert(peer, due.root);
            if (!known.found || !known.summaryKnown || known.sketch.capacity() == 0)
                continue;
            const uint32_t ownW = configuredWindowHours() * 60 * 60;
            const uint32_t peerW = known.windowS;
            if (peerW > ownW)
                continue; // its advert covers more than we compare, so one XOR is not one object
            const AgeWindow window = windowAges(clock_, peerW, kTimeMarginS, known.advertShift);
            const uint32_t capacity = known.sketch.capacity();
            sfppsr::BucketSummary local(capacity);
            store_.buildWindowSummary(due.root, SFPP_HASH_SIZE, capacity, window.windowS, window.marginS, local);
            if (local.count() + 1 != known.advertCount)
                continue;
            difference.clear();
            if (!local.difference(known.sketch, difference) || difference.size() != 1 || difference[0] != due.id)
                continue; // another difference rides along; settling now would hide it
            SfppStore::RowTime time = store_.nowTime();
            if (time.stamp > due.ageS)
                time.stamp -= due.ageS;
            else
                time.stamp = 0;
            time.margin = 0;
            store_.settleHole(due.root, SFPP_HASH_SIZE, due.id, known.advertChecksum ^ local.checksum(),
                              SfppStore::SettledReason::Quarantined, time);
            break;
        }
    }

    // A hole a new source revived is no longer settled; a listing hole has no settled entry.
    std::vector<SfppStore::SettledRef> quarantined;
    store_.collectSettledQuarantined(quarantined);
    for (const auto &ref : quarantined)
        if (!ledger_.quarantined(ref.root, ref.id))
            store_.unsettleHole(ref.root, SFPP_HASH_SIZE, ref.id, SfppStore::SettledReason::Quarantined);
}

NodeNum SfppPuller::probePeerFor(const uint8_t *root, pinsketch::Element id) const
{
    for (const auto &probe : probes_)
        if (probe.id == id && memcmp(probe.root, root, SFPP_HASH_SIZE) == 0)
            return probe.peer;
    return 0;
}

void SfppPuller::strikeObject(NodeNum peer, const uint8_t *root, pinsketch::Element id)
{
    PullRequest *pull = pullFrom(root, peer, false);
    if (!pull)
        return;
    auto it = std::find(pull->ids.begin(), pull->ids.end(), id);
    if (it == pull->ids.end())
        return; // a frame for an object we did not ask this peer for
    pull->ids.erase(it);
    const uint32_t nowMs = clock_.monoNowMs();
    ledger_.strike(root, id, peer, nowMs);
    // Every requested ID refused: end the request without charging the peer a loss sample.
    if (pull->ids.empty())
        endPull((size_t)(pull - pulls_.data()), "poisoned");
}

void SfppPuller::noteObjectStored(const uint8_t *root, NodeNum from, pinsketch::Element id, bool isNew, NodeNum probePeer)
{
    for (auto &entry : pulls_)
        if (isNew && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0 &&
            std::find(entry.ids.begin(), entry.ids.end(), id) != entry.ids.end())
            entry.recovered++;

    std::vector<pinsketch::Element> done;
    if (probePeer != 0) {
        // A probed ID may name several objects, so it stays open until the checksum agrees or the
        // source goes quiet.
        if (!host_.summaryMatchesPeer(root, probePeer))
            return;
        for (const auto &probe : probes_)
            if (probe.peer == probePeer && memcmp(probe.root, root, SFPP_HASH_SIZE) == 0)
                done.push_back(probe.id);
        for (pinsketch::Element probeId : done)
            finishProbeId(root, probePeer, probeId);
    } else {
        ledger_.filled(root, id);
        done.push_back(id);
    }

    for (size_t i = pulls_.size(); i-- > 0;) {
        PullRequest &entry = pulls_[i];
        if (entry.listing || memcmp(entry.root, root, SFPP_HASH_SIZE) != 0)
            continue;
        const size_t before = entry.ids.size();
        for (pinsketch::Element doneId : done)
            entry.ids.erase(std::remove(entry.ids.begin(), entry.ids.end(), doneId), entry.ids.end());
        const uint32_t filled = (uint32_t)(before - entry.ids.size());
        if (entry.peer == from)
            entry.fromPeer += filled;
        else
            entry.byOthers += filled;
        if (before != 0 && entry.ids.empty())
            endPull(i, "complete");
    }
}

bool SfppPuller::releaseListing(const uint8_t *root, NodeNum peer)
{
    PullRequest *pull = pullFrom(root, peer, true);
    if (pull == nullptr)
        return false;
    releasePull((size_t)(pull - pulls_.data())); // the peer answered; this is not a lost frame against it
    ledger_.forget(root, sfppledger::HoleLedger::kListingId);
    return true;
}

bool SfppPuller::noteNotHeld(const uint8_t *root, NodeNum peer, const std::vector<pinsketch::Element> &ids)
{
    PullRequest *pull = pullFrom(root, peer, false);
    if (pull == nullptr)
        return false;
    const uint32_t nowMs = clock_.monoNowMs();
    for (pinsketch::Element id : ids) {
        auto it = std::find(pull->ids.begin(), pull->ids.end(), id);
        if (it == pull->ids.end())
            continue;
        pull->ids.erase(it);
        pull->byOthers++; // not the source's to deliver: its loss sample counts only what it could serve
        ledger_.notHeld(root, id, peer, nowMs);
    }
    if (pull->ids.empty())
        endPull((size_t)(pull - pulls_.data()), "not_held");
    return true;
}

#endif // has include sqlite3
