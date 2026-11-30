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
#include <cstring>
#include <unordered_set>
#include <utility>
#include <vector>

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
    if (!server_.budgetAvailable(lane))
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

    server_.consume(lane); // every kind of SF++ frame spends the one rolling window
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
    storeScope.pacingCode = sfppsr::drainToPacingCode(server_.declaredIntervalMs());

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
        if (gap <= capacity && !knownOver &&
            puller_.noteAdvertDifference(advert, peerLocal, root, mp.from, window.windowS, window.marginS))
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

    logEnum("rx", "enum_prov", list.scope, mp.decoded.payload.size, mp.from, (int)list.ids.size(), list.frameIndex,
            list.frameTotal);
    puller_.noteListingPage(mp, list, root);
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

    // While we are pulling from this peer, a frame to any requester shows it is busy, not silent.
    const bool answeredPull = puller_.noteFrameProgress(mp.from, root, false, mp.decoded.payload.size);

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
        if (answeredPull && mp.to == nodeDB->getNodeNum())
            puller_.strikePull(mp.from, root, "poisoned");
        return;
    }

    uint8_t hash[SFPP_HASH_SIZE];
    sfppframe::messageHash(replay.ciphertext.data(), replay.ciphertext.size(), replay.to, replay.from, replay.id, hash);
    if (store_.isSettledHash(root, SFPP_HASH_SIZE, hash))
        return; // evicted on purpose: not taken back
    const pinsketch::Element shortId = sfppsr::shortId(hash, sizeof(hash));

    // Filled by any source, wherever the frame was addressed.
    const NodeNum probePeer = puller_.probePeerFor(root, shortId);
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
    puller_.noteObjectStored(root, mp.from, shortId, isNew, probePeer);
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

void StoreForwardPlusPlusModule::notePeerLink(NodeNum peer)
{
    const sfpplink::PeerLink *link = peerLinks_.find(peer);
    const uint16_t samples = link == nullptr ? 0 : (uint16_t)(link->inboundSamples + link->roundTripSamples);
    ledger_.setPeerLoss(peer, peerLinks_.lossPercent(peer), peerLinks_.rated(peer), samples);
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
        if (server_.hasListing(mp.from, root, listedWindowS)) {
            LOG_INFO("SFPP-ENUM listing_already_queued requester=0x%08x window=%u", mp.from, listedWindowS);
            server_.noteActivity(mp.from); // a repeat request refreshes the requester, not the pages
            return;
        }
        if (server_.servedToAnother(root, 0, listedWindowS, mp.from, portduino_config.sfpp_listing_cooldown_s)) {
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
        const SfppServer::QueueResult queued = server_.queue(frames, mp.from, NODENUM_BROADCAST, scope, "enum_prov", 0,
                                                             mp.decoded.portnum, listedWindowS, SfppSendLane::Reply);
        if (queued == SfppServer::QueueResult::Truncated) {
            signalListingTooLarge(mp, root, scope);
            return;
        }
        if (queued == SfppServer::QueueResult::Queued) {
            if (wholeWindow)
                server_.noteServed(root, 0, listedWindowS, mp.from);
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

    server_.noteActivity(mp.from); // a re-request refreshes the requester's entry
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
        if (server_.hasQueued(mp.from, wanted))
            continue;
        if (server_.servedToAnother(root, wanted, 0, mp.from, portduino_config.sfpp_serve_cooldown_s)) {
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
            server_.noteServed(root, wanted, 0, mp.from);
        } else {
            notHeld.push_back(wanted); // unknown, a content-less hole, or withheld from this requester
            if (!withheld)
                LOG_INFO("StoreForwardpp item request for an unknown short ID 0x%08x", wanted);
        }
    }

    meshtastic_StoreForwardPlusPlus reply;
    if (!notHeld.empty() && sfppsr::buildNotHeld(notHeld, reply))
        server_.queue({reply}, mp.from, mp.from, itemScope, "not_held", 0, mp.decoded.portnum, 0, SfppSendLane::Reply);
    for (const auto &item : pendingItems)
        server_.queue(item.frames, mp.from, mp.from, itemScope, "item_frame", item.id, mp.decoded.portnum, 0,
                      SfppSendLane::Reply);

    if (server_.anyPending())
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
        if (!puller_.releaseListing(root, mp.from))
            return;
        sfppsr::Scope logScope;
        copyScopeRoot(root, SFPP_HASH_SIZE, logScope, sfppsr::kWholeSetBucket);
        logEnum("rx", "listing_too_large", logScope, mp.decoded.payload.size, mp.from, 0, 0, 1);
        return;
    }
    sfppsr::ShortIdList list;
    if (!sfppsr::parseShortIds(*t, list) || list.scope.contentClass != sfppsr::kTextClass)
        return;
    if (!puller_.noteNotHeld(root, mp.from, list.ids))
        return;
    logEnum("rx", "not_held", list.scope, mp.decoded.payload.size, mp.from, (int)list.ids.size(), 0, 1);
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

#ifdef PIO_UNIT_TESTING
uint32_t StoreForwardPlusPlusModule::testPeerWindowS(NodeNum peer, const uint8_t *root) const
{
    for (const auto &entry : enumPeerScopes)
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0)
            return peerWindowSeconds(entry.scope);
    return UINT32_MAX;
}

uint32_t StoreForwardPlusPlusModule::testPeerDrainMs(NodeNum peer, const uint8_t *root) const
{
    return peerDrainMs(peer, root);
}

uint32_t StoreForwardPlusPlusModule::testPeerDifference(NodeNum peer, const uint8_t *root) const
{
    return peerDifference(peer, root);
}

void StoreForwardPlusPlusModule::testPeerSharedWindow(NodeNum peer, const uint8_t *root, uint32_t &windowS,
                                                      uint32_t &marginS) const
{
    const SharedWindow window = sharedWindowWith(peer, root);
    windowS = window.windowS;
    marginS = window.marginS;
}

void StoreForwardPlusPlusModule::testRememberPeerScope(NodeNum peer, const uint8_t *root, const sfppsr::AdvertScope &scope)
{
    rememberPeerScope(peer, root, scope);
}

void StoreForwardPlusPlusModule::testNotePeerDifference(NodeNum peer, const uint8_t *root, uint32_t difference)
{
    notePeerDifference(peer, root, difference);
}
#endif

#endif // has include sqlite3
