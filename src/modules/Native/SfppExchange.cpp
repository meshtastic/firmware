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
#include <cstring>
#include <iterator>
#include <unordered_set>
#include <utility>
#include <vector>

// Listings assembled at once, and how long a partial one is kept.
static constexpr size_t kListingsMax = 4;
static constexpr uint32_t kListingStaleMs = 5 * 60 * 1000;
// Short IDs one collision probe may hold open; a larger shared set is quarantined without one.
static constexpr size_t kProbeMax = 64;

namespace
{
void formatRootHex(const uint8_t *root, size_t len, char out[9])
{
    const size_t n = len < 4 ? len : 4;
    for (size_t i = 0; i < n; i++)
        snprintf(out + 2 * i, 3, "%02x", (unsigned)root[i]);
    out[2 * n] = '\0';
}

// The in-memory scope of a frame: its root picks the channel it goes out on.
void copyScopeRoot(const uint8_t *root, size_t rootLen, sfppsr::Scope &scope, uint32_t bucket)
{
    scope = sfppsr::Scope();
    size_t n = rootLen;
    if (n > sizeof(scope.rootPrefix))
        n = sizeof(scope.rootPrefix);
    if (n > rootLen)
        n = rootLen;
    scope.rootPrefixLen = n;
    memcpy(scope.rootPrefix, root, n);
    scope.bucket = bucket;
}

// The elapsed-time window an advert covers, and the sketch capacity that follows its writes.
static uint32_t configuredRetentionHours()
{
    uint32_t hours = portduino_config.sfpp_retention_hours;
    if (hours < 1)
        hours = 1;
    if (hours > 72)
        hours = 72;
    return hours;
}

static uint32_t configuredWindowHours()
{
    const uint32_t retention = configuredRetentionHours();
    uint32_t hours = portduino_config.sfpp_window_hours;
    if (hours < 1)
        hours = 1;
    if (hours > retention)
        hours = retention;
    return hours;
}

// The age interval a window comparison uses. With an epoch clock the interval is anchored to the
// current 300 s quantum so two archives compare the same absolute set; without one it stays relative.
struct AgeWindow {
    uint32_t windowS;
    uint32_t marginS;
};
static constexpr uint32_t kWindowQuantumS = 300;

// shift -1 anchors to the previous quantum and +1 to the next, for an advert that crossed a boundary.
static AgeWindow windowAges(const SfppClock &clock, uint32_t windowS, uint32_t marginS, int shift = 0)
{
    if (windowS <= marginS)
        return {windowS, 0};
    const uint32_t now = clock.wallNowS();
    if (now == 0)
        return {windowS - marginS, marginS};
    const int64_t offset = (int64_t)(now % kWindowQuantumS) - (int64_t)shift * kWindowQuantumS;
    const int64_t nearS = std::max<int64_t>(0, offset + marginS);
    const int64_t farS = std::max<int64_t>(nearS, offset + windowS - marginS);
    return {(uint32_t)farS, (uint32_t)nearS};
}

// The window a peer declared in its advert scope, decoded from the retention and eighths.
static uint32_t peerWindowSeconds(const sfppsr::AdvertScope &scope)
{
    uint32_t retention = scope.retentionHours;
    if (retention < 1)
        retention = configuredRetentionHours();
    if (retention > 72)
        retention = 72;
    uint32_t hours = retention;
    if (scope.windowEighths != 0) {
        hours = ((uint32_t)scope.windowEighths * retention + 7) / 8;
        if (hours < 1)
            hours = 1;
        if (hours > retention)
            hours = retention;
    }
    return hours * 60 * 60;
}

// Window-aware: at least the window's own count up to the signed ceiling, so a quiet archive with a large window
// still advertises a sketch that can carry a real difference. Write-driven is the older rule.
static uint32_t advertCapacity(uint32_t writes, uint32_t windowCount)
{
    uint32_t capacity = (writes * 3 + 1) / 2; // ceil(1.5 x writes)
    const uint32_t ceiling = (uint32_t)sfppsr::maxAdvertCapacity();
    if (portduino_config.sfpp_window_capacity)
        capacity = std::max(writes, std::min<uint32_t>(windowCount, ceiling));
    if (capacity < 4)
        capacity = 4;
    if (capacity > ceiling)
        capacity = ceiling;
    return capacity;
}

} // namespace

// --- Arm C: detector + short-ID enumeration ---

void StoreForwardPlusPlusModule::logEnum(const char *dir, const char *type, const sfppsr::Scope &scope, size_t payloadBytes,
                                         NodeNum peer, int ids, int frameIndex, int frameTotal, size_t sketchBytes)
{
    char rootHex[9];
    formatRootHex(scope.rootPrefix, scope.rootPrefixLen, rootHex);

    if (sketchBytes > 0)
        LOG_INFO("SFPP-ENUM dir=%s type=%s root=%s bucket=%u payload=%u peer=0x%08x ids=%d frame=%d/%d sketch=%u", dir, type,
                 rootHex, scope.bucket, (unsigned)payloadBytes, peer, ids, frameIndex, frameTotal, (unsigned)sketchBytes);
    else if (ids >= 0)
        LOG_INFO("SFPP-ENUM dir=%s type=%s root=%s bucket=%u payload=%u peer=0x%08x ids=%d frame=%d/%d", dir, type, rootHex,
                 scope.bucket, (unsigned)payloadBytes, peer, ids, frameIndex, frameTotal);
    else
        LOG_INFO("SFPP-ENUM dir=%s type=%s root=%s bucket=%u payload=%u peer=0x%08x", dir, type, rootHex, scope.bucket,
                 (unsigned)payloadBytes, peer);
}

StoreForwardPlusPlusModule::SendOutcome StoreForwardPlusPlusModule::sendEnumMessage(const meshtastic_StoreForwardPlusPlus &msg,
                                                                                    NodeNum to, const char *type,
                                                                                    const sfppsr::Scope &scope,
                                                                                    size_t sketchBytes, meshtastic_PortNum port,
                                                                                    SfppSendLane lane)
{
    if (portduino_config.sfpp_enum_listen_only)
        return SendOutcome::Dropped; // listen-only: accept overheard traffic, never transmit
    if (!serveBudgetAvailable(lane))
        return SendOutcome::Refused; // the whole archive budget is spent for this window

    int ids = -1;
    if (msg.sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE ||
        msg.sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST)
        ids = msg.sr_short_ids_count;

    int frameIndex = 0;
    int frameTotal = 1;
    if (msg.sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME) {
        if (msg.frame != 0) {
            frameIndex = msg.frame & 0xFF;
            frameTotal = msg.frame >> 8 & 0xFF;
        }
    } else if (msg.sr_frame != 0) {
        frameIndex = msg.sr_frame & 0xFF;
        frameTotal = msg.sr_frame >> 8 & 0xFF;
    }

    // A frame travels on the channel of the root it names; a root no served channel derives is dropped.
    const int channelIndex = channelIndexForRoot(scope.rootPrefix, scope.rootPrefixLen);
    if (channelIndex < 0) {
        LOG_WARN("StoreForwardpp dropping a %s frame: no channel derives its root", type);
        return SendOutcome::Dropped;
    }

    meshtastic_MeshPacket *p = allocDataProtobuf(msg);
    if (!p) {
        LOG_WARN("StoreForwardpp cannot allocate an enumeration packet");
        return SendOutcome::Refused;
    }
    p->to = to;
    p->decoded.want_response = false;
    if (port != meshtastic_PortNum_UNKNOWN_APP)
        p->decoded.portnum = port; // a reply goes back on the port its request arrived on
    p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
    p->channel = (ChannelIndex)channelIndex;
    p->hop_limit = portduino_config.sfpp_hops;
    p->hop_start = portduino_config.sfpp_hops;

    // sendToMesh takes ownership and may free the packet; capture everything first. Enumeration
    // frames are protocol traffic, so no phone copy (which would read the packet after the send).
    const size_t payloadBytes = p->decoded.payload.size;
    const ErrorCode res = sendSfppPacket(p, RX_SRC_LOCAL, false);
    if (res == ERRNO_SHOULD_RELEASE)
        return SendOutcome::Dropped; // handled locally, not an on-air send
    if (res != ERRNO_OK) {
        LOG_WARN("StoreForwardpp enumeration send failed (%d), will retry", (int)res);
        return SendOutcome::Refused;
    }

    consumeServeBudget(lane); // every kind of SF++ frame spends the one rolling window
    logEnum("tx", type, scope, payloadBytes, to, ids, frameIndex, frameTotal, sketchBytes);
    return SendOutcome::Sent;
}

void StoreForwardPlusPlusModule::rememberPeerScope(NodeNum peer, const uint8_t *root_hash, const sfppsr::AdvertScope &scope)
{
    const uint32_t nowMs = clock_.monoNowMs();
    for (auto &entry : enumPeerScopes) {
        if (entry.peer == peer && memcmp(entry.root, root_hash, SFPP_HASH_SIZE) == 0) {
            entry.scope = scope;
            entry.heardMs = nowMs;
            return;
        }
    }
    if (enumPeerScopes.size() >= 16)
        enumPeerScopes.erase(enumPeerScopes.begin());
    EnumPeerScope entry = {};
    memcpy(entry.root, root_hash, SFPP_HASH_SIZE);
    entry.peer = peer;
    entry.scope = scope;
    entry.heardMs = nowMs;
    enumPeerScopes.push_back(entry);
}

void StoreForwardPlusPlusModule::notePeerDifference(NodeNum peer, const uint8_t *root, uint32_t difference)
{
    for (auto &entry : enumPeerScopes) {
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
            entry.lastDifference = difference;
            return;
        }
    }
}

uint32_t StoreForwardPlusPlusModule::peerDifference(NodeNum peer, const uint8_t *root) const
{
    for (const auto &entry : enumPeerScopes)
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0)
            return entry.lastDifference;
    return 0;
}

StoreForwardPlusPlusModule::SendOutcome StoreForwardPlusPlusModule::advertiseWindow(uint8_t *root_hash, size_t root_hash_len,
                                                                                    meshtastic_PortNum port)
{
    if (!txAllowed(true))
        return SendOutcome::Refused;

    const uint32_t retentionHours = configuredRetentionHours();
    const uint32_t windowHours = configuredWindowHours();

    sfppsr::AdvertScope storeScope;
    storeScope.version = sfppsr::kAdvertSchemaVersion;
    storeScope.retentionHours = (uint8_t)retentionHours;
    if (windowHours >= retentionHours) {
        storeScope.windowEighths = 0; // the whole retention
    } else {
        uint32_t eighths = (windowHours * 8 + retentionHours - 1) / retentionHours;
        if (eighths < 1)
            eighths = 1;
        if (eighths > 7)
            eighths = 7;
        storeScope.windowEighths = (uint8_t)eighths;
    }
    const uint32_t storeSize = store_.countCanonObjects(root_hash, root_hash_len);
    storeScope.storeSize = storeSize;
    storeScope.pacingCode = sfppsr::drainToPacingCode(perRequesterIntervalMs());

    // Build over the window a receiver reconstructs from the scope, not the unquantized config.
    const AgeWindow window = windowAges(clock_, peerWindowSeconds(storeScope), kTimeMarginS);
    std::vector<pinsketch::Element> windowIds;
    if (portduino_config.sfpp_window_capacity)
        store_.collectWindowIds(root_hash, root_hash_len, window.windowS, window.marginS, windowIds, nullptr, true);
    const uint32_t capacity = advertCapacity(enumWritesSinceAdvert, (uint32_t)windowIds.size());
    sfppsr::BucketSummary summary(capacity);
    if (!store_.buildAdvertSummary(root_hash, root_hash_len, capacity, window.windowS, window.marginS, summary) ||
        summary.count() == 0)
        return SendOutcome::Dropped; // nothing to advertise

    sfppsr::Scope scope;
    copyScopeRoot(root_hash, root_hash_len, scope, sfppsr::kWholeSetBucket);

    meshtastic_StoreForwardPlusPlus msg;
    if (!sfppsr::buildWindowAdvert(storeScope, summary, msg, sfppsr::kTextClass, 1, ownSignatureOverhead()))
        return SendOutcome::Dropped;
    const SendOutcome outcome =
        sendEnumMessage(msg, NODENUM_BROADCAST, "advert", scope, msg.message.size, port, SfppSendLane::Advert);
    if (outcome == SendOutcome::Sent) {
        enumWritesSinceAdvert = 0;
        logAuthSummary(0, root_hash, root_hash_len);
    }
    return outcome;
}

// Strict accepts only signed broadcasts; Compatible and Balanced accept unsigned ones.
uint32_t StoreForwardPlusPlusModule::ownSignatureOverhead()
{
    return config.security.packet_signature_policy ==
                   meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT
               ? sfppsr::kXeddsaSignatureOverhead
               : 0;
}

void StoreForwardPlusPlusModule::handleEnumAdvert(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t)
{
    sfppsr::Advert advert;
    // Only the packed-scope advert exists on the wire now; the old per-bucket shape is refused.
    if (!sfppsr::parseWindowAdvert(*t, advert))
        return;

    // The root is the channel's own: an advert decoded on another channel never resolves to it.
    uint8_t root[SFPP_HASH_SIZE] = {0};
    if (getOrDeriveRootFromChannel(mp.channel, root) == 0)
        return;

    peerLinks_.noteAdvert(mp.from, clock_.monoNowMs());
    notePeerLink(mp.from);
    if (advert.scope.contentClass != sfppsr::kTextClass)
        return; // only text is archived so far
    rememberPeerScope(mp.from, root, advert.storeScope);
    bool summaryChanged = false;
    EnumPeerScope *scopeEntry = nullptr;
    for (auto &entry : enumPeerScopes) {
        if (entry.peer == mp.from && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
            summaryChanged = entry.summaryKnown && (entry.advertCount != advert.count || entry.advertChecksum != advert.checksum);
            entry.advertCount = advert.count;
            entry.advertChecksum = advert.checksum;
            entry.advertSketch = advert.sketch;
            entry.summaryKnown = true;
            entry.signatureOverhead = advert.signatureOverhead;
            scopeEntry = &entry;
        }
    }
    logEnum("rx", "advert", advert.scope, mp.decoded.payload.size, mp.from, -1, 0, 1, t->message.size);
    if (portduino_config.sfpp_enum_listen_only)
        return; // listen-only: never request

    const uint32_t capacity = advert.sketch.capacity();
    if (capacity == 0)
        return;

    // Test the local sets a peer could have named before deciding how to compare.
    const uint32_t ownW = configuredWindowHours() * 60 * 60;
    const uint32_t peerW = peerWindowSeconds(advert.storeScope);
    const uint32_t sharedW = std::min(ownW, peerW);
    const uint32_t candidates[] = {ownW, peerW, sharedW};
    // Each also one quantum either side, for an advert sent on the other side of a quantum edge.
    struct Tested {
        AgeWindow window;
        uint32_t count;
    };
    sfppsr::BucketSummary local(capacity);
    Tested tested[9] = {};
    size_t testedCount = 0;
    int decodeShift = 0; // the shift whose peer-window count is nearest the advert's
    uint32_t decodeGap = UINT32_MAX;
    for (int shift : {0, -1, 1}) {
        for (uint32_t candidate : candidates) {
            const AgeWindow window = windowAges(clock_, candidate, kTimeMarginS, shift);
            uint32_t count = 0;
            bool duplicate = false;
            for (size_t i = 0; i < testedCount && !duplicate; i++)
                if (tested[i].window.windowS == window.windowS && tested[i].window.marginS == window.marginS) {
                    duplicate = true;
                    count = tested[i].count;
                }
            if (!duplicate) {
                bool knownOnly = false;
                if (windowMatches(root, window.windowS, window.marginS, advert.count, advert.checksum, &knownOnly)) {
                    if (scopeEntry != nullptr)
                        scopeEntry->advertShift = shift;
                    // A peer that advertises our known set may be holding a quarantined hole's
                    // object: offer it as a source, which reopens the hole only for a new source.
                    if (knownOnly) {
                        std::vector<pinsketch::Element> quarantined;
                        store_.collectWindowQuarantinedIds(root, SFPP_HASH_SIZE, window.windowS, quarantined);
                        const uint32_t nowMs = clock_.monoNowMs();
                        for (pinsketch::Element id : quarantined)
                            ledger_.noteHole(root, id, mp.from, 0, nowMs);
                    }
                    return;
                }
                local = sfppsr::BucketSummary(capacity);
                store_.buildAdvertSummary(root, SFPP_HASH_SIZE, capacity, window.windowS, window.marginS, local);
                count = local.count();
                tested[testedCount++] = {window, count};
            }
            const uint32_t gap = count > advert.count ? count - advert.count : advert.count - count;
            if (candidate == peerW && gap < decodeGap) {
                decodeGap = gap;
                decodeShift = shift;
            }
        }
    }
    if (scopeEntry != nullptr)
        scopeEntry->advertShift = decodeShift;

    // A decoded difference becomes holes; the ledger asks. Decode only when the peer's window is
    // inside ours, else the sketch reaches past what we hold and the shared set is listed.
    if (peerW <= ownW && portduino_config.sfpp_repair == SFPP_REPAIR_SKETCH) {
        const AgeWindow window = windowAges(clock_, peerW, kTimeMarginS, decodeShift);
        sfppsr::BucketSummary peerLocal(capacity);
        store_.buildAdvertSummary(root, SFPP_HASH_SIZE, capacity, window.windowS, window.marginS, peerLocal);
        const uint32_t own = peerLocal.count();
        const uint32_t gap = advert.count > own ? advert.count - own : own - advert.count;
        // An equal-count set larger than the sketch, with a peer whose last difference also exceeded
        // it, will not decode; go straight to the listing.
        const bool knownOver =
            portduino_config.sfpp_window_capacity && own > capacity && peerDifference(mp.from, root) > capacity;
        if (knownOver) {
            enumSketchSkips++;
            LOG_INFO("SFPP-ENUM sketch_decode result=skipped peer=0x%08x own=%u capacity=%u", mp.from, own, capacity);
        }
        if (gap <= capacity && !knownOver && noteSketchHoles(advert, peerLocal, root, mp.from, window.windowS, window.marginS))
            return;
    }

    // The listing itself is a hole, unless this peer's difference is already being worked.
    if (ledger_.hasHolesFrom(root, mp.from))
        return;
    // A changed summary is a new difference, not the one that was quarantined: list once more.
    if (summaryChanged && ledger_.reviveQuarantinedOnSummary(root, sfppledger::HoleLedger::kListingId, clock_.monoNowMs())) {
        setIntervalFromNow(10);
        return;
    }
    if (ledger_.noteHole(root, sfppledger::HoleLedger::kListingId, mp.from, 0, clock_.monoNowMs()))
        setIntervalFromNow(10);
}

bool StoreForwardPlusPlusModule::noteSketchHoles(const sfppsr::Advert &advert, sfppsr::BucketSummary &local, const uint8_t *root,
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
    notePeerDifference(peer, root, (uint32_t)difference.size());

    // A peer ID we already hold in scratch needs no fetch; promote it into the store.
    const size_t missingBefore = missing.size();
    promoteScratchMatches(root, sfppsr::kWholeSetBucket, missing);
    const uint32_t nowMs = clock_.monoNowMs();
    for (pinsketch::Element id : missing)
        ledger_.noteHole(root, id, peer, 0, nowMs);
    logDecode("ok", difference.size(), missingBefore - missing.size(), missing.size());
    if (!missing.empty())
        setIntervalFromNow(10);
    return true;
}

void StoreForwardPlusPlusModule::handleEnumProvide(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t)
{
    sfppsr::ShortIdList list;
    if (!sfppsr::parseShortIds(*t, list))
        return;
    if (list.scope.contentClass != sfppsr::kTextClass)
        return; // only text is archived so far
    uint8_t root[SFPP_HASH_SIZE] = {0};
    if (!rootForPacket(mp, root))
        return;
    if (mp.from == 0 || mp.from == nodeDB->getNodeNum())
        return;
    if (list.frameTotal == 0 || list.frameIndex >= list.frameTotal)
        return;

    const uint32_t nowMs = clock_.monoNowMs();
    PullRequest *pull = pullFrom(root, mp.from, true);
    if (pull) {
        pull->rx++;
        pull->rxBytes += mp.decoded.payload.size;
        notePullProgress(*pull, mp.from, root);
        noteInboundReply(mp.from);
    }
    logEnum("rx", "enum_prov", list.scope, mp.decoded.payload.size, mp.from, (int)list.ids.size(), list.frameIndex,
            list.frameTotal);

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
    const bool answeredUs = pull != nullptr;
    onListingComplete(root, mp.from, listed, ages, answeredUs);
    if (answeredUs) {
        for (size_t i = 0; i < pulls_.size(); i++)
            if (pulls_[i].listing && pulls_[i].peer == mp.from && memcmp(pulls_[i].root, root, SFPP_HASH_SIZE) == 0) {
                endPull(i, "listed");
                break;
            }
    }
}

void StoreForwardPlusPlusModule::onListingComplete(const uint8_t *root, NodeNum peer, std::vector<pinsketch::Element> &listed,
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
    const SharedWindow window = sharedWindowWith(peer, root);
    std::vector<pinsketch::Element> own;
    store_.collectWindowKnownIds(root, SFPP_HASH_SIZE, window.windowS, window.marginS, own);
    std::sort(own.begin(), own.end());
    own.erase(std::unique(own.begin(), own.end()), own.end());
    std::vector<pinsketch::Element> missing;
    std::set_difference(listed.begin(), listed.end(), own.begin(), own.end(), std::back_inserter(missing));
    std::vector<pinsketch::Element> ownOnly;
    std::set_difference(own.begin(), own.end(), listed.begin(), listed.end(), std::back_inserter(ownOnly));
    notePeerDifference(peer, root, (uint32_t)(missing.size() + ownOnly.size()));
    std::vector<PromotedRow> promoted;
    promoteScratchMatches(root, sfppsr::kWholeSetBucket, missing, &promoted);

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
        setIntervalFromNow(10);
        return;
    }
    if (!answeredUs || listed.empty() || summaryMatchesPeer(root, peer))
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
    for (const auto &entry : enumPeerScopes) {
        if (entry.peer == peer && entry.summaryKnown && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
            peerObjects = entry.advertCount;
            break;
        }
    }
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
        setIntervalFromNow(10);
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
    setIntervalFromNow(10);
}

// The class of a recovered original, decided by the receiver's own decrypt and XEdDSA check, exactly
// as the router treats a live packet. The sending archive's origin_verified claim is never used.
static uint8_t sfppRecoveredAuthClass(ChannelIndex index, const sfppframe::Replay &replay)
{
    if (channels.isAEADEnabled(index))
        return SfppStore::AuthAead;

    uint8_t plain[MAX_BLOCKSIZE];
    size_t plainLen = 0;
    concurrency::LockGuard g(cryptLock);
    if (!sfppDecryptChannelCipher(index, replay.ciphertext, replay.to, replay.from, replay.id, plain, plainLen))
        return SfppStore::AuthUnverifiable;

    meshtastic_Data data = meshtastic_Data_init_zero;
    if (!pb_decode_from_bytes(plain, plainLen, &meshtastic_Data_msg, &data))
        return SfppStore::AuthUnverifiable;

#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA)
    if (data.xeddsa_signature.size == XEDDSA_SIGNATURE_SIZE) {
        meshtastic_NodeInfoLite_public_key_t key = {0, {0}};
        if (nodeDB->copyPublicKeyAuthoritative(replay.from, key) &&
            crypto->xeddsa_verify(key.bytes, replay.from, replay.id, replay.to, &data, data.xeddsa_signature.bytes))
            return SfppStore::AuthVerified;
        return SfppStore::AuthUnverifiable;
    }
#endif
    if (data.xeddsa_signature.size != 0)
        return SfppStore::AuthUnverifiable;
    return sfppDataFitsSignature(data) ? SfppStore::AuthUnsigned : SfppStore::AuthTooLong;
}

static bool sfppStrictPolicy()
{
    return config.security.packet_signature_policy ==
           meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
}

// A Strict node keeps an unattested original but does not deliver it; a Compatible or Balanced node
// has no such state and keeps it active. The owner may choose to discard the content instead.
static uint8_t sfppRecoveredState(uint8_t authClass)
{
    if (authClass == SfppStore::AuthVerified || authClass == SfppStore::AuthAead)
        return SfppStore::AuthStateActive;
    if (!sfppStrictPolicy())
        return SfppStore::AuthStateActive;
    return portduino_config.sfpp_hold_unattested ? SfppStore::AuthStateHeld : SfppStore::AuthStateHole;
}

static const char *sfppAuthReason(uint8_t authClass)
{
    switch (authClass) {
    case SfppStore::AuthTooLong:
        return "too_long";
    case SfppStore::AuthUnverifiable:
        return "no_key";
    default:
        return "unsigned";
    }
}

// The original Data of a recovered object, decrypted with the channel key. A copy only; nothing is
// filed here.
static bool sfppRecoveredData(ChannelIndex index, const sfppframe::Replay &replay, meshtastic_Data &data)
{
    uint8_t plain[MAX_BLOCKSIZE];
    size_t plainLen = 0;
    concurrency::LockGuard g(cryptLock);
    if (!sfppDecryptChannelCipher(index, replay.ciphertext, replay.to, replay.from, replay.id, plain, plainLen))
        return false;
    data = meshtastic_Data_init_zero;
    return pb_decode_from_bytes(plain, plainLen, &meshtastic_Data_msg, &data);
}

uint32_t StoreForwardPlusPlusModule::peerSignatureOverhead(NodeNum peer) const
{
    for (const auto &entry : enumPeerScopes)
        if (entry.peer == peer)
            return entry.signatureOverhead;
    return UINT32_MAX; // no declaration cached: not a 0-declaring peer
}

void StoreForwardPlusPlusModule::deliverRecovered(ChannelIndex index, const sfppframe::Replay &replay)
{
    meshtastic_Data data = meshtastic_Data_init_zero;
    if (!sfppRecoveredData(index, replay, data))
        return;
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    if (!p) {
        LOG_WARN("StoreForwardpp cannot deliver a recovered text, packet pool full");
        return;
    }
    p->from = replay.from;
    p->to = replay.to;
    p->id = replay.id;
    p->channel = index;
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded = data;
    const uint32_t now = clock_.wallNowS();
    if (now > replay.heardAgoS)
        p->rx_time = now - replay.heardAgoS;
    service->sendToPhone(p);
}

void StoreForwardPlusPlusModule::logAuthSummary(ChannelIndex index, const uint8_t *root, size_t root_len)
{
    const SfppStore::AuthStats stats = store_.authStats(root, root_len);
    LOG_INFO("SFPP-AUTH summary channel=%u verified=%u aead=%u held_undispensable=%u verified_hole=%u serve_withheld=%u",
             (unsigned)index, (unsigned)stats.verified, (unsigned)stats.aead, (unsigned)stats.held, (unsigned)stats.hole,
             (unsigned)serveWithheldCount);
}

void StoreForwardPlusPlusModule::handleItemFrame(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t)
{
    if (t->bucket != 0)
        return; // the bucket left the wire; a frame carrying one is from an older build
    if (t->archived_classes != 0 || t->signature_overhead != 0)
        return; // advert-only fields
    // Filed only under the root of the channel the frame was decoded on.
    uint8_t root[SFPP_HASH_SIZE] = {0};
    if (getOrDeriveRootFromChannel(mp.channel, root) == 0)
        return;

    PullRequest *pull = pullFrom(root, mp.from, false);
    if (pull) {
        pull->rx++;
        pull->rxBytes += mp.decoded.payload.size;
        notePullProgress(*pull, mp.from, root);
        // While we are pulling from this peer, a frame to any requester shows it is busy, not silent.
        noteInboundReply(mp.from);
    }

    sfppsr::Scope logScope;
    copyScopeRoot(root, SFPP_HASH_SIZE, logScope, sfppsr::kWholeSetBucket);
    const int frameIndex = t->frame != 0 ? (t->frame & 0xFF) : 0;
    const int frameTotal = t->frame != 0 ? (t->frame >> 8 & 0xFF) : 1;
    logEnum("rx", "item_frame", logScope, mp.decoded.payload.size, mp.from, -1, frameIndex, frameTotal);

    sfppframe::Replay replay;
    if (!enumReassembler.offer(*t, clock_.monoNowMs(), replay))
        return;
    // An object older than this archive's own window is outside the set it compares.
    if (replay.heardAgoS > configuredWindowHours() * 60 * 60)
        return;

    // Filed only if it is what live capture takes: a NODENUM_BROADCAST text under this channel's key.
    if (replay.to != NODENUM_BROADCAST ||
        !cipherIsChannelText(mp.channel, replay.ciphertext, replay.to, replay.from, replay.id)) {
        LOG_WARN("SFPP-ENUM refusing an object from 0x%08x that is not a text on this channel", mp.from);
        // Served to us by a source we asked: it is poisoned for every ID of that request.
        if (pull && mp.to == nodeDB->getNodeNum()) {
            const uint32_t nowMs = clock_.monoNowMs();
            for (pinsketch::Element id : pull->ids)
                ledger_.strike(root, id, mp.from, nowMs);
            endPull((size_t)(pull - pulls_.data()), "poisoned");
        }
        return;
    }

    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(replay.ciphertext.data(), replay.ciphertext.size(), replay.to, replay.from, replay.id, hash);
    if (store_.isSettledHash(root, SFPP_HASH_SIZE, hash))
        return; // evicted on purpose: not taken back
    const pinsketch::Element shortId = sfppsr::shortId(hash, sizeof(hash));

    // Filled by any source, wherever the frame was addressed.
    NodeNum probePeer = 0;
    for (const auto &probe : probes_)
        if (probe.id == shortId && memcmp(probe.root, root, SFPP_HASH_SIZE) == 0)
            probePeer = probe.peer;
    uint8_t storedState = SfppStore::AuthStateActive;
    const bool hasStoredState = store_.canonState(hash, sizeof(hash), storedState);
    const bool upgradeCandidate = hasStoredState && storedState != SfppStore::AuthStateActive;
    if (ledger_.find(root, shortId) == nullptr && probePeer == 0 && !upgradeCandidate)
        return;

    const bool isNew = !store_.isInDB(hash, sizeof(hash));
    const uint8_t authClass = sfppRecoveredAuthClass(mp.channel, replay);
    const uint8_t authState = sfppRecoveredState(authClass);
    bool becameDeliverable = false;
    if (!store_.storeRecoveredObject(replay, root, sfppsr::contentBucket(hash, sizeof(hash)), authClass, authState, mp.channel,
                                     &becameDeliverable))
        return;
    if (authState != SfppStore::AuthStateActive && (!hasStoredState || storedState != authState)) {
        if (authState == SfppStore::AuthStateHeld)
            heldUndispensableCount++;
        else
            verifiedHoleCount++;
        const char *stateName = authState == SfppStore::AuthStateHeld ? "held_undispensable" : "verified_hole";
        if (authState == SfppStore::AuthStateHole || authClass != SfppStore::AuthUnsigned)
            LOG_INFO("SFPP-AUTH state=%s channel=%u id=0x%08x from=0x%08x reason=%s", stateName, (unsigned)mp.channel,
                     (unsigned)shortId, (unsigned)replay.from, sfppAuthReason(authClass));
        else
            LOG_DEBUG("SFPP-AUTH state=%s channel=%u id=0x%08x from=0x%08x reason=%s", stateName, (unsigned)mp.channel,
                      (unsigned)shortId, (unsigned)replay.from, sfppAuthReason(authClass));
    }
    if (becameDeliverable)
        deliverRecovered(mp.channel, replay);
    for (auto &entry : pulls_)
        if (isNew && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0 &&
            std::find(entry.ids.begin(), entry.ids.end(), shortId) != entry.ids.end())
            entry.recovered++;

    std::vector<pinsketch::Element> done;
    if (probePeer != 0) {
        // A probed ID may name several objects, so it stays open until the checksum agrees or the
        // source goes quiet.
        if (!summaryMatchesPeer(root, probePeer))
            return;
        for (const auto &probe : probes_)
            if (probe.peer == probePeer && memcmp(probe.root, root, SFPP_HASH_SIZE) == 0)
                done.push_back(probe.id);
        for (pinsketch::Element id : done)
            finishProbeId(root, probePeer, id);
    } else {
        ledger_.filled(root, shortId);
        done.push_back(shortId);
    }

    for (size_t i = pulls_.size(); i-- > 0;) {
        PullRequest &entry = pulls_[i];
        if (entry.listing || memcmp(entry.root, root, SFPP_HASH_SIZE) != 0)
            continue;
        const size_t before = entry.ids.size();
        for (pinsketch::Element id : done)
            entry.ids.erase(std::remove(entry.ids.begin(), entry.ids.end(), id), entry.ids.end());
        const uint32_t filled = (uint32_t)(before - entry.ids.size());
        if (entry.peer == mp.from)
            entry.fromPeer += filled;
        else
            entry.byOthers += filled;
        if (before != 0 && entry.ids.empty())
            endPull(i, "complete");
    }
}

// --- The pull side: the hole ledger schedules every request ---

StoreForwardPlusPlusModule::SharedWindow StoreForwardPlusPlusModule::sharedWindowWith(NodeNum peer, const uint8_t *root) const
{
    const uint32_t ownW = configuredWindowHours() * 60 * 60;
    uint32_t peerW = ownW;
    for (const auto &entry : enumPeerScopes) {
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
            peerW = peerWindowSeconds(entry.scope);
            break;
        }
    }
    const AgeWindow window = windowAges(clock_, std::min(ownW, peerW), kTimeMarginS);
    return {window.windowS, window.marginS};
}

// True when our set over the peer's or the shared window carries its last advertised summary.
bool StoreForwardPlusPlusModule::summaryMatchesPeer(const uint8_t *root, NodeNum peer)
{
    const EnumPeerScope *known = nullptr;
    for (const auto &entry : enumPeerScopes)
        if (entry.peer == peer && entry.summaryKnown && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0)
            known = &entry;
    if (known == nullptr)
        return true; // nothing to compare against
    const uint32_t ownW = configuredWindowHours() * 60 * 60;
    const uint32_t peerW = peerWindowSeconds(known->scope);
    for (uint32_t candidate : {peerW, std::min(ownW, peerW)}) {
        const AgeWindow window = windowAges(clock_, candidate, kTimeMarginS, known->advertShift); // the cut the advert matched
        if (windowMatches(root, window.windowS, window.marginS, known->advertCount, known->advertChecksum))
            return true;
    }
    return false;
}

// A peer's advert agrees with us when it equals what we advertise, or what we know: a peer may still
// serve an object we hold only as settled. A known-set match is distinguished so a quarantined hole
// in it can still take this peer as a source.
bool StoreForwardPlusPlusModule::windowMatches(const uint8_t *root, uint32_t windowS, uint32_t marginS, uint32_t count,
                                               uint64_t checksum, bool *knownOnly)
{
    sfppsr::BucketSummary local(4);
    store_.buildAdvertSummary(root, SFPP_HASH_SIZE, 4, windowS, marginS, local);
    if (local.count() == count && local.checksum() == checksum) {
        if (knownOnly != nullptr)
            *knownOnly = false;
        return true;
    }
    store_.buildWindowSummary(root, SFPP_HASH_SIZE, 4, windowS, marginS, local);
    if (local.count() == count && local.checksum() == checksum) {
        if (knownOnly != nullptr)
            *knownOnly = true;
        return true;
    }
    return false;
}

bool StoreForwardPlusPlusModule::holdsInWindow(const uint8_t *root, pinsketch::Element id)
{
    return !store_.collectWindowObjectsByShortId(root, SFPP_HASH_SIZE, id, configuredWindowHours() * 60 * 60, 0).empty();
}

// The utilisation gate's polite threshold sits here; a refusal is not an attempt.
bool StoreForwardPlusPlusModule::pullAllowed()
{
#ifdef PIO_UNIT_TESTING
    if (testPullRefusals_ > 0) {
        testPullRefusals_--;
        return false;
    }
#endif
    return txAllowed(true);
}

// The slower of our drain and the server's declared one, the interval between its frames to us.
uint32_t StoreForwardPlusPlusModule::peerDrainMs(NodeNum peer, const uint8_t *root) const
{
    uint32_t drainMs = enumDrainIntervalMs();
    for (const auto &entry : enumPeerScopes)
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0)
            drainMs = std::max(drainMs, sfppsr::pacingCodeToDrainMs(entry.scope.pacingCode));
    return drainMs;
}

// Frames from a peer while a pull to it is active, in the last window, with the same clock and
// prune as the deadline. A frame addressed to another requester still shows the peer is busy.
void StoreForwardPlusPlusModule::noteInboundReply(NodeNum from)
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
uint32_t StoreForwardPlusPlusModule::replyWindowPauseMs(NodeNum peer, uint32_t nowMs) const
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
uint32_t StoreForwardPlusPlusModule::pullDeadlineMs(uint32_t frames, NodeNum peer, const uint8_t *root) const
{
    const uint32_t nowMs = clock_.monoNowMs();
    const uint64_t paced = 2ull * (frames + 1) * peerDrainMs(peer, root) + kEnumRetryMs;
    const uint64_t pauses = (uint64_t)(frames / kServeReplyFrames) * kServeWindowMs;
    const uint64_t total = paced + pauses + replyWindowPauseMs(peer, nowMs);
    return nowMs + (uint32_t)std::min<uint64_t>(total, INT32_MAX);
}

// A frame arrived: the next is due within two pacer slots, or after the serve window rolls over when
// the server has sent us a whole reply budget in the last window.
void StoreForwardPlusPlusModule::notePullProgress(PullRequest &pull, NodeNum peer, const uint8_t *root)
{
    const uint32_t nowMs = clock_.monoNowMs();
    while (!pull.rxMs.empty() && Throttle::deadlinePassedAt(nowMs, pull.rxMs.front() + kServeWindowMs))
        pull.rxMs.pop_front();
    pull.rxMs.push_back(nowMs);
    uint32_t pauseMs = 0;
    if (pull.rxMs.size() >= kServeReplyFrames)
        pauseMs = pull.rxMs.front() + kServeWindowMs - nowMs;
    pull.deadlineMs = nowMs + pauseMs + 2 * peerDrainMs(peer, root) + kFrameSlackMs;
}

StoreForwardPlusPlusModule::PullRequest *StoreForwardPlusPlusModule::pullFrom(const uint8_t *root, NodeNum peer, bool listing)
{
    for (auto &pull : pulls_)
        if (pull.peer == peer && pull.listing == listing && memcmp(pull.root, root, SFPP_HASH_SIZE) == 0)
            return &pull;
    return nullptr;
}

void StoreForwardPlusPlusModule::endPull(size_t index, const char *result)
{
    const PullRequest &pull = pulls_[index];
    // A poisoned source is struck already; anything else is a sample of how much of the request arrived.
    if (strcmp(result, "poisoned") != 0) {
        if (pull.listing)
            peerLinks_.noteExchange(pull.peer, 1, pull.rx > 0 ? 1 : 0);
        else // only what the asked peer delivered, out of what no one else filled first
            peerLinks_.noteExchange(pull.peer, pull.asked - std::min(pull.byOthers, pull.asked), pull.fromPeer);
        notePeerLink(pull.peer);
        if (pull.listing ? pull.rx > 0 : pull.fromPeer > 0)
            ledger_.notePeerServed(pull.peer); // a filed object, not a frame refused after it arrived
    }
    char rootHex[9];
    formatRootHex(pull.root, SFPP_HASH_SIZE, rootHex);
    LOG_INFO("SFPP-ENUM exchange end role=puller root=%s kind=%s result=%s peer=0x%08x recovered=%u rx=%u rx_bytes=%u", rootHex,
             pull.listing ? "listing" : "items", result, pull.peer, pull.recovered, pull.rx, pull.rxBytes);
    pulls_.erase(pulls_.begin() + index);
}

void StoreForwardPlusPlusModule::notePeerLink(NodeNum peer)
{
    const sfpplink::PeerLink *link = peerLinks_.find(peer);
    const uint16_t samples = link == nullptr ? 0 : (uint16_t)(link->inboundSamples + link->roundTripSamples);
    ledger_.setPeerLoss(peer, peerLinks_.lossPercent(peer), peerLinks_.rated(peer), samples);
}

void StoreForwardPlusPlusModule::finishProbeId(const uint8_t *root, NodeNum peer, pinsketch::Element id)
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
    if (summaryMatchesPeer(probeRoot, peer))
        return;
    char rootHex[9];
    formatRootHex(probeRoot, SFPP_HASH_SIZE, rootHex);
    LOG_INFO("SFPP-ENUM collision_suspected root=%s peer=0x%08x", rootHex, peer);
    const uint32_t nowMs = clock_.monoNowMs();
    ledger_.noteHole(probeRoot, sfppledger::HoleLedger::kListingId, peer, 0, nowMs);
    ledger_.strike(probeRoot, sfppledger::HoleLedger::kListingId, peer, nowMs);
}

void StoreForwardPlusPlusModule::expirePulls()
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

bool StoreForwardPlusPlusModule::ledgerDueNow() const
{
    uint32_t dueAt = 0;
    return ledger_.nextDueAt(dueAt, clock_.monoNowMs()) && Throttle::deadlinePassedAt(clock_.monoNowMs(), dueAt);
}

void StoreForwardPlusPlusModule::sendDuePull()
{
    if (portduino_config.sfpp_enum_listen_only)
        return;
    const uint32_t nowMs = clock_.monoNowMs();
    // One request per pacer slot, shared with the item drain on this node.
    if (enumLastDrainMs != 0 && !clock_.elapsed(enumLastDrainMs, enumDrainIntervalMs()))
        return;
    if (!ledgerDueNow() || !pullAllowed())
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
        for (const auto &entry : enumPeerScopes)
            if (entry.peer == due.peer && memcmp(entry.root, due.root, SFPP_HASH_SIZE) == 0)
                pages = std::min<uint32_t>(entry.scope.storeSize / sfppwire::maxShortIdsPerFrame(sfppWireLimits()) + 1,
                                           255); // wire limit
        pull.deadlineMs = pullDeadlineMs(pages, due.peer, due.root);
        enumLastDrainMs = nowMs;
        pulls_.push_back(pull);
        LOG_INFO("SFPP-ENUM exchange begin role=puller root=%s kind=listing peer=0x%08x", rootHex, due.peer);
        // Broadcast so every archive hears the listing it asks for; only the named peer answers.
        msg.encapsulated_to = due.peer;
        settlePullSend(
            sendEnumMessage(msg, NODENUM_BROADCAST, "enum_req", scope, 0, meshtastic_PortNum_UNKNOWN_APP, SfppSendLane::Request));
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
        if (!isProbe(id) && holdsInWindow(due.root, id))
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
    enumLastDrainMs = nowMs;
    LOG_INFO("SFPP-ENUM exchange begin role=puller root=%s kind=items peer=0x%08x ids=%u", rootHex, due.peer,
             (unsigned)pull.ids.size());
    pulls_.push_back(pull);
    settlePullSend(sendEnumMessage(msg, due.peer, "item_req", scope, 0, meshtastic_PortNum_UNKNOWN_APP, SfppSendLane::Request));
}

// The pull just queued: a refusal is not an attempt (its holes are due again); a frame that can
// never go out (no channel derives its root any more) forgets its holes.
void StoreForwardPlusPlusModule::settlePullSend(SendOutcome outcome)
{
    if (pulls_.empty())
        return;
    if (outcome == SendOutcome::Sent) {
        ledger_.chargePeer(pulls_.back().peer, clock_.monoNowMs()); // one request, however many holes it carries
        return;
    }
    const size_t index = pulls_.size() - 1;
    if (outcome == SendOutcome::Refused) {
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
void StoreForwardPlusPlusModule::releasePull(size_t index)
{
    const PullRequest pull = pulls_[index];
    pulls_.erase(pulls_.begin() + index);
    if (pull.listing)
        ledger_.release(pull.root, sfppledger::HoleLedger::kListingId);
    for (pinsketch::Element id : pull.ids)
        ledger_.release(pull.root, id);
}

void StoreForwardPlusPlusModule::pumpLedger()
{
    expirePulls();
    ledger_.expire(clock_.monoNowMs(), configuredWindowHours() * 60 * 60);
    sendDuePull();
    settleQuarantinedHoles();
}

void StoreForwardPlusPlusModule::settleQuarantinedHoles()
{
    const uint32_t nowMs = clock_.monoNowMs();
    auto knownScope = [&](uint32_t peer, const uint8_t *root) -> const EnumPeerScope * {
        for (const auto &entry : enumPeerScopes)
            if (entry.peer == peer && entry.summaryKnown && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0)
                return &entry;
        return nullptr;
    };

    std::vector<sfppledger::DueRequest> pending;
    ledger_.collectQuarantined(nowMs, pending);
    std::vector<uint32_t> sources;
    std::vector<pinsketch::Element> difference;
    for (const auto &due : pending) {
        if (store_.hasSettledHole(due.root, SFPP_HASH_SIZE, due.id, SfppStore::SettledReason::Quarantined))
            continue; // already folded
        ledger_.sourcesFor(due.root, due.id, sources);
        for (uint32_t peer : sources) {
            const EnumPeerScope *known = knownScope(peer, due.root);
            if (known == nullptr || known->advertSketch.capacity() == 0)
                continue;
            const uint32_t ownW = configuredWindowHours() * 60 * 60;
            const uint32_t peerW = peerWindowSeconds(known->scope);
            if (peerW > ownW)
                continue; // its advert covers more than we compare, so one XOR is not one object
            const AgeWindow window = windowAges(clock_, peerW, kTimeMarginS, known->advertShift);
            const uint32_t capacity = known->advertSketch.capacity();
            sfppsr::BucketSummary local(capacity);
            store_.buildWindowSummary(due.root, SFPP_HASH_SIZE, capacity, window.windowS, window.marginS, local);
            if (local.count() + 1 != known->advertCount)
                continue;
            difference.clear();
            if (!local.difference(known->advertSketch, difference) || difference.size() != 1 || difference[0] != due.id)
                continue; // another difference rides along; settling now would hide it
            SfppStore::RowTime time = store_.nowTime();
            if (time.stamp > due.ageS)
                time.stamp -= due.ageS;
            else
                time.stamp = 0;
            time.margin = 0;
            store_.settleHole(due.root, SFPP_HASH_SIZE, due.id, known->advertChecksum ^ local.checksum(),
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

void StoreForwardPlusPlusModule::handleEnumRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t)
{
    const NodeNum self = nodeDB->getNodeNum();
    const bool named = mp.to == self || (mp.to == NODENUM_BROADCAST && t->encapsulated_to == self);
    if (portduino_config.sfpp_enum_listen_only || !named)
        return;

    sfppsr::Scope scope;
    if (!sfppsr::parseScope(*t, scope))
        return;
    if (scope.contentClass != sfppsr::kTextClass)
        return; // only text is archived so far

    uint8_t root[SFPP_HASH_SIZE] = {0};
    if (!rootForPacket(mp, root))
        return;
    copyScopeRoot(root, SFPP_HASH_SIZE, scope, scope.bucket); // the listing goes out on this channel

    logEnum("rx", "enum_req", scope, mp.decoded.payload.size, mp.from, -1, 0, 1);

    std::vector<pinsketch::Element> ids;
    std::vector<uint32_t> ages;
    const bool wholeWindow = scope.bucket == sfppsr::kWholeSetBucket;
    bool haveIds = false;
    uint32_t listedWindowS = 0;
    if (wholeWindow) {
        // List only the interval the requester and this archive both cover.
        const uint32_t ownW = configuredWindowHours() * 60 * 60;
        uint32_t peerW = ownW;
        for (const auto &entry : enumPeerScopes) {
            if (entry.peer == mp.from && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
                peerW = peerWindowSeconds(entry.scope);
                break;
            }
        }
        listedWindowS = std::min(ownW, peerW);
        if (enumRequesterHasListing(mp.from, root, listedWindowS)) {
            LOG_INFO("SFPP-ENUM listing_already_queued requester=0x%08x window=%u", mp.from, listedWindowS);
            noteRequesterActivity(mp.from); // a repeat request refreshes the requester, not the pages
            return;
        }
        if (servedToAnother(root, 0, listedWindowS, mp.from, portduino_config.sfpp_listing_cooldown_s)) {
            LOG_INFO("SFPP-ENUM listing_cooldown skip requester=0x%08x window=%u", mp.from, listedWindowS);
            return; // the broadcast listing already went out for another requester
        }
        const AgeWindow window = windowAges(clock_, listedWindowS, kTimeMarginS);
        haveIds = store_.collectWindowIds(root, SFPP_HASH_SIZE, window.windowS, window.marginS, ids, &ages, true);
    } else {
        haveIds = store_.collectBucketIds(root, SFPP_HASH_SIZE, scope.bucket, ids);
    }
    if (!haveIds)
        return;
    // Oldest first, so each page's youngest age bounds every object on it closely.
    std::vector<std::pair<uint32_t, pinsketch::Element>> byAge;
    for (size_t i = 0; i < ids.size(); i++)
        byAge.push_back({i < ages.size() ? ages[i] : 0, ids[i]});
    std::sort(byAge.begin(), byAge.end(),
              [](const auto &a, const auto &b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
    ids.clear();
    ages.clear();
    std::unordered_set<pinsketch::Element> seen;
    for (const auto &entry : byAge) {
        if (!seen.insert(entry.second).second)
            continue;
        ids.push_back(entry.second);
        ages.push_back(entry.first);
    }

    const size_t perFrame = sfppwire::maxShortIdsPerFrame(sfppWireLimits());
    const size_t total = (ids.size() + perFrame - 1) / perFrame;
    if (total == 0)
        return;
    if (total > 255) {
        signalListingTooLarge(mp, root, scope);
        return;
    }

    std::vector<meshtastic_StoreForwardPlusPlus> frames;
    for (size_t i = 0; i < total; i++) {
        const size_t begin = i * perFrame;
        const size_t end = std::min(begin + perFrame, ids.size());
        std::vector<pinsketch::Element> slice(ids.begin() + begin, ids.begin() + end);
        const uint32_t youngest = ages.empty() ? 0 : ages[end - 1];
        meshtastic_StoreForwardPlusPlus msg;
        if (!sfppsr::buildEnumProvide(slice, (uint8_t)i, (uint8_t)total, msg, youngest))
            continue;
        frames.push_back(msg);
    }
    if (!frames.empty()) {
        // Broadcast, so every archive behind on this bucket can use the listing; paced per requester.
        const QueueResult queued =
            queueEnumFrames(frames, mp.from, NODENUM_BROADCAST, scope, "enum_prov", 0, mp.decoded.portnum, listedWindowS);
        if (queued == QueueResult::Truncated) {
            signalListingTooLarge(mp, root, scope);
            return;
        }
        if (queued == QueueResult::Queued) {
            if (wholeWindow)
                noteServed(root, 0, listedWindowS, mp.from);
            setIntervalFromNow(10);
        }
    }
}

// The listing cannot be sent in one request: say so in one addressed frame instead of asking the
// requester to keep waiting for pages that never come.
void StoreForwardPlusPlusModule::signalListingTooLarge(const meshtastic_MeshPacket &mp, const uint8_t *root,
                                                       const sfppsr::Scope &scope)
{
    meshtastic_StoreForwardPlusPlus reply;
    if (!sfppsr::buildListingTooLarge(reply, scope.contentClass))
        return;
    LOG_INFO("SFPP-ENUM listing_too_large requester=0x%08x", mp.from);
    sendEnumMessage(reply, mp.from, "listing_too_large", scope, 0, mp.decoded.portnum);
}

// Answered with one broadcast advert for the class, at most once per listing cooldown whoever asks;
// an addressed request only by the archive it names.
void StoreForwardPlusPlusModule::handleAdvertRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t)
{
    uint32_t contentClass = 0;
    if (portduino_config.sfpp_enum_listen_only || !sfppsr::parseAdvertRequest(*t, contentClass))
        return;
    if (!isBroadcast(mp.to) && mp.to != nodeDB->getNodeNum())
        return;
    if (contentClass != sfppsr::kTextClass)
        return; // only text is archived so far
    uint8_t root[SFPP_HASH_SIZE] = {0};
    if (getOrDeriveRootFromChannel(mp.channel, root) == 0)
        return;
    if (advertAnswerMs != 0 && !clock_.elapsed(advertAnswerMs, portduino_config.sfpp_listing_cooldown_s * 1000))
        return;
    // Answer from runOnce so the answer meets the same pull guard as every other advert.
    memcpy(advertAnswerRoot, root, SFPP_HASH_SIZE);
    advertAnswerPort = mp.decoded.portnum;
    advertAnswerPending = true;
}

void StoreForwardPlusPlusModule::handleItemRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t)
{
    if (portduino_config.sfpp_enum_listen_only || mp.to != nodeDB->getNodeNum())
        return;

    sfppsr::ShortIdList list;
    if (!sfppsr::parseShortIds(*t, list))
        return;
    if (list.scope.contentClass != sfppsr::kTextClass)
        return; // only text is archived so far

    uint8_t root[SFPP_HASH_SIZE] = {0};
    if (!rootForPacket(mp, root))
        return;

    noteRequesterActivity(mp.from); // a re-request refreshes the requester's entry
    logEnum("rx", "item_req", list.scope, mp.decoded.payload.size, mp.from, (int)list.ids.size(), 0, 1);

    // An ID named twice in one request is one ask, so it cannot spend a serve-once refusal on itself.
    std::sort(list.ids.begin(), list.ids.end());
    list.ids.erase(std::unique(list.ids.begin(), list.ids.end()), list.ids.end());

    // A request names no window, so serve the interval this archive and the requester both cover.
    const SharedWindow shared = sharedWindowWith(mp.from, root);
    std::vector<pinsketch::Element> notHeld;
    // Collect the item frames so the not-held reply can be queued ahead of them: it must reach the
    // requester before the pull deadline even when the same request also serves objects.
    struct PendingItemFrames {
        std::vector<meshtastic_StoreForwardPlusPlus> frames;
        pinsketch::Element id;
    };
    std::vector<PendingItemFrames> pendingItems;
    sfppsr::Scope itemScope;
    copyScopeRoot(root, SFPP_HASH_SIZE, itemScope, list.scope.bucket);
    for (pinsketch::Element wanted : list.ids) {
        // Already queued for this requester: do not duplicate it, just refresh the entry.
        if (enumRequesterHasQueued(mp.from, wanted))
            continue;
        if (servedToAnother(root, wanted, 0, mp.from, portduino_config.sfpp_serve_cooldown_s)) {
            LOG_INFO("SFPP-ENUM serve_once skip id=0x%08x requester=0x%08x", wanted, mp.from);
            continue; // already served to another requester; its neighbours overheard and filed it
        }

        // A short ID can name more than one stored object; serve every one so a collided pair
        // cannot hide behind a single row. The whole-window sentinel has no bucket to key on.
        std::vector<SfppStore::ObjectRow> rows =
            list.scope.bucket == sfppsr::kWholeSetBucket
                ? store_.collectWindowObjectsByShortId(root, SFPP_HASH_SIZE, wanted, shared.windowS, shared.marginS)
                : store_.collectObjectsByShortId(root, list.scope.bucket, wanted);
        rows.erase(std::remove_if(rows.begin(), rows.end(),
                                  [&](const SfppStore::ObjectRow &row) {
                                      return !SfppStore::withinWindow(store_.rowAge(row.time), shared.windowS, shared.marginS);
                                  }),
                   rows.end());
        bool served = false;
        bool withheld = false;
        for (const auto &row : rows) {
            if (row.authState == SfppStore::AuthStateHole)
                continue; // verified hole: the content is gone
            if (row.authState == SfppStore::AuthStateHeld && sfppStrictPolicy() && peerSignatureOverhead(mp.from) != 0) {
                withheld = true;
                serveWithheldCount++;
                const uint32_t nowMs = clock_.monoNowMs();
                if (lastWithheldLogMs == 0 || clock_.elapsed(lastWithheldLogMs, 10 * 1000)) {
                    LOG_INFO("SFPP-AUTH serve=withheld channel=%u id=0x%08x requester=0x%08x", (unsigned)mp.channel,
                             (unsigned)wanted, (unsigned)mp.from);
                    lastWithheldLogMs = nowMs;
                }
                continue;
            }
            const uint32_t to = row.to;
            const uint32_t from = row.from;
            const uint32_t id = row.id;
            const std::vector<uint8_t> &cipher = row.cipher;

            // Carry the row's own clock margin so the receiver's age covers the same interval.
            const SfppStore::RowAge storedAge = store_.rowAge(row.time);
            const uint32_t heardAgo = storedAge.age > UINT32_MAX - row.time.margin ? UINT32_MAX : storedAge.age + row.time.margin;
            std::vector<meshtastic_StoreForwardPlusPlus> frames;
            if (!sfppframe::split(cipher.data(), cipher.size(), to, from, id, heardAgo, false, frames, sfppWireLimits()))
                continue;

            // Addressed to the requester; every other archive on the channel overhears and files them.
            pendingItems.push_back({frames, wanted});
            served = true;
        }

        if (served) {
            noteServed(root, wanted, 0, mp.from);
        } else {
            notHeld.push_back(wanted); // unknown, a content-less hole, or withheld from this requester
            if (!withheld)
                LOG_INFO("StoreForwardpp item request for an unknown short ID 0x%08x", wanted);
        }
    }

    meshtastic_StoreForwardPlusPlus reply;
    if (!notHeld.empty() && sfppsr::buildNotHeld(notHeld, reply))
        queueEnumFrames({reply}, mp.from, mp.from, itemScope, "not_held", 0, mp.decoded.portnum);
    for (const auto &item : pendingItems)
        queueItemFrames(item.frames, mp.from, mp.from, itemScope, item.id, mp.decoded.portnum);

    if (anyEnumQueuePending())
        setIntervalFromNow(10); // the first frame goes on the next tick, not after a full drain interval
}

void StoreForwardPlusPlusModule::handleNotHeld(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t)
{
    if (mp.to != nodeDB->getNodeNum())
        return; // only the requester acts on it
    uint8_t root[SFPP_HASH_SIZE] = {0};
    if (!rootForPacket(mp, root))
        return;
    if (t->sr_short_ids_count == 0) {
        // A refusal with no IDs: the window is too large to list, so stop waiting for its pages.
        PullRequest *pull = pullFrom(root, mp.from, true);
        if (pull == nullptr)
            return;
        sfppsr::Scope logScope;
        copyScopeRoot(root, SFPP_HASH_SIZE, logScope, sfppsr::kWholeSetBucket);
        logEnum("rx", "listing_too_large", logScope, mp.decoded.payload.size, mp.from, 0, 0, 1);
        const size_t index = (size_t)(pull - pulls_.data());
        releasePull(index); // the peer answered; this is not a lost frame against it
        ledger_.forget(root, sfppledger::HoleLedger::kListingId);
        return;
    }
    sfppsr::ShortIdList list;
    if (!sfppsr::parseShortIds(*t, list) || list.scope.contentClass != sfppsr::kTextClass)
        return;
    PullRequest *pull = pullFrom(root, mp.from, false);
    if (pull == nullptr)
        return;
    logEnum("rx", "not_held", list.scope, mp.decoded.payload.size, mp.from, (int)list.ids.size(), 0, 1);
    const uint32_t nowMs = clock_.monoNowMs();
    for (pinsketch::Element id : list.ids) {
        auto it = std::find(pull->ids.begin(), pull->ids.end(), id);
        if (it == pull->ids.end())
            continue;
        pull->ids.erase(it);
        pull->byOthers++; // not the source's to deliver: its loss sample counts only what it could serve
        ledger_.notHeld(root, id, mp.from, nowMs);
    }
    if (pull->ids.empty())
        endPull((size_t)(pull - pulls_.data()), "not_held");
}

void StoreForwardPlusPlusModule::promoteScratchMatches(const uint8_t *root_hash, uint32_t bucket,
                                                       std::vector<pinsketch::Element> &ids, std::vector<PromotedRow> *promoted)
{
    if (ids.empty())
        return;

    std::vector<SfppStore::ScratchRow> matches;
    std::vector<std::vector<uint8_t>> corrupt;
    store_.collectScratchMatches(root_hash, bucket, ids, matches, corrupt);

    for (const auto &bad : corrupt)
        store_.removeFromScratch(bad.data(), SFPP_HASH_SIZE);

    for (const auto &row : matches) {
        const uint32_t fileBucket = bucket == sfppsr::kWholeSetBucket ? sfppsr::contentBucket(row.hash, SFPP_HASH_SIZE) : bucket;
        const int channel = channelIndexForRoot(root_hash, SFPP_HASH_SIZE);
        store_.insertCanonObject(row.to, row.from, row.id, row.cipher.data(), row.cipher.size(), row.hash, row.time, root_hash,
                                 fileBucket, channel < 0 ? 0 : (ChannelIndex)channel, row.from == nodeDB->getNodeNum());
        store_.removeFromScratch(row.hash, SFPP_HASH_SIZE);
        const pinsketch::Element sid = sfppsr::shortId(row.hash, SFPP_HASH_SIZE);
        if (promoted) {
            promoted->push_back({sid, {}});
            memcpy(promoted->back().hash, row.hash, SFPP_HASH_SIZE);
        }
        ids.erase(std::remove(ids.begin(), ids.end(), sid), ids.end());
    }
}

#endif // has include sqlite3
