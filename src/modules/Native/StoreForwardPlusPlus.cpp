
#if __has_include("sqlite3.h")

#include "StoreForwardPlusPlus.h"
#include "MeshService.h"
#include "RTC.h"
#include "SHA256.h"
#include "SfppInternal.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "concurrency/LockGuard.h"
#include "mesh/CryptoEngine.h"
#include "mesh/NodeDB.h"
#include "meshUtils.h"
#include "modules/RoutingModule.h"
#include "sfpp/SfppFrame.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

static uint8_t sfppLiveAuthClass(const meshtastic_MeshPacket &mp);

StoreForwardPlusPlusModule::StoreForwardPlusPlusModule()
    : ProtobufModule("StoreForwardpp", sfppSendPort(), &meshtastic_StoreForwardPlusPlus_msg),
      concurrency::OSThread("StoreForwardpp"),
      server_(clock_, [this](const meshtastic_StoreForwardPlusPlus &msg, NodeNum to, const char *type, const sfppsr::Scope &scope,
                             size_t sketchBytes, meshtastic_PortNum port,
                             SfppSendLane lane) { return sendEnumMessage(msg, to, type, scope, sketchBytes, port, lane); }),
      puller_(
          store_, ledger_, peerState_.links(),
          [this](const meshtastic_StoreForwardPlusPlus &msg, NodeNum to, const char *type, const sfppsr::Scope &scope,
                 size_t sketchBytes, meshtastic_PortNum port,
                 SfppSendLane lane) { return sendEnumMessage(msg, to, type, scope, sketchBytes, port, lane); },
          clock_, pullHost())
{
    uint8_t derived[SFPP_HASH_SIZE] = {0};
    const bool haveDerived = deriveRootFromChannel(0, derived);
    if (haveDerived) {
        memcpy(activeRoot_, derived, SFPP_HASH_SIZE);
        haveActiveRoot_ = true;
    }
    encryptedOk = true;
    isPromiscuous = true; // item frames addressed to other nodes are filed too
    const bool storeOk = store_.openStore(derived, haveDerived);
    reportMode(storeOk); // report the clamp before a failed store turns the module off
    if (!storeOk) {
        disable(); // no store: SF++ stays off, the rest of the node runs on
        return;
    }
    ledger_.attachStore(&store_);
    loadAdvertSeq();
    this->setInterval(15 * 1000);
}

SfppPuller::Host StoreForwardPlusPlusModule::pullHost()
{
    SfppPuller::Host host;
    host.pullAllowed = [this]() { return pullAllowed(); };
    host.pacerFree = [this](uint32_t nowMs) { return server_.pacerFree(nowMs); };
    host.notePacerUsed = [this](uint32_t nowMs) { server_.notePacerUsed(nowMs); };
    host.peerDrainMs = [this](NodeNum peer, const uint8_t *root) {
        return peerState_.drainMs(peer, root, enumDrainIntervalMs());
    };
    host.sharedWindow = [this](NodeNum peer, const uint8_t *root) {
        const SharedWindow window = peerState_.sharedWindow(peer, root, configuredWindowHours() * 60 * 60, kTimeMarginS);
        return SfppPuller::SharedWindow{window.windowS, window.marginS};
    };
    host.summaryMatchesPeer = [this](const uint8_t *root, NodeNum peer) { return summaryMatchesPeer(root, peer); };
    host.notePeerDifference = [this](NodeNum peer, const uint8_t *root, uint32_t difference) {
        peerState_.noteDifference(peer, root, difference);
    };
    host.holdsInWindow = [this](const uint8_t *root, pinsketch::Element id) { return holdsInWindow(root, id); };
    host.wakeSoon = [this]() { setIntervalFromNow(kWakeSoonMs); };
    host.notePeerLink = [this](NodeNum peer) { peerState_.noteLink(peer, ledger_); };
    host.peerAdvert = [this](NodeNum peer, const uint8_t *root) {
        SfppPuller::PeerAdvert out;
        const EnumPeerScope *entry = peerState_.scopeFor(peer, root);
        if (entry != nullptr) {
            out.found = true;
            out.summaryKnown = entry->summaryKnown;
            out.windowS = peerWindowSeconds(entry->scope);
            out.storeSize = entry->scope.storeSize;
            out.advertCount = entry->advertCount;
            out.advertChecksum = entry->advertChecksum;
            out.advertShift = entry->advertShift;
            out.sketch = entry->advertSketch;
        }
        return out;
    };
    return host;
}

void StoreForwardPlusPlusModule::reportMode(bool hasStore)
{
    sfppmode::Mode mode = portduino_config.sfpp_mode;
    if (!hasStore && (mode == sfppmode::Mode::Collect || mode == sfppmode::Mode::Archive))
        mode = sfppmode::Mode::Listen; // a node without a store never offers more than Listen

    // Report the effective mode back on the released fields, so an app sees what this node offers.
    moduleConfig.has_store_forward = true;
    moduleConfig.store_forward.enabled = mode != sfppmode::Mode::Off;
    moduleConfig.store_forward.is_server = mode == sfppmode::Mode::Collect || mode == sfppmode::Mode::Archive;
    moduleConfig.store_forward.heartbeat = mode == sfppmode::Mode::Archive;
    if (mode != reportedMode_) {
        LOG_INFO("SFPP-MODE mode=%s", sfppmode::name(mode));
        reportedMode_ = mode;
    }
}

int32_t StoreForwardPlusPlusModule::runOnce()
{
    reportMode(store_.usable());
    if (!store_.usable())
        return disable();
    if (portduino_config.sfpp_mode == sfppmode::Mode::Listen) {
        puller_.pump(); // expire any pull; never sends
        return 10 * 1000;
    }

    // Probe the host clock at its own interval, never once per tick, and only below NTP.
    const uint32_t probeNowMs = clock_.monoNowMs();
    if (getRTCQuality() < RTCQualityNTP && scheduler_.clockProbeDue(probeNowMs)) {
        scheduler_.noteClockProbed(probeNowMs, kHostClockProbeMs);
        std::string timeCommandResult = exec("timedatectl status | grep synchronized | grep yes -c");
        if (!timeCommandResult.empty() && timeCommandResult[0] == '1') {
            struct timeval tv;
            tv.tv_sec = time(NULL);
            tv.tv_usec = 0;
            perhapsSetRTC(RTCQualityNTP, &tv);
        }
    }
    // A clock that reaches NTP starts a sweep so boot-relative stamps heal at once, not at the
    // next maintenance interval.
    const RTCQuality quality = getRTCQuality();
    if (quality >= RTCQualityNTP && lastClockQuality_ < RTCQualityNTP)
        scheduler_.noteClockQualityChange();
    lastClockQuality_ = quality;

    store_.updateTimeState();

    uint8_t root_hash_bytes[SFPP_HASH_SIZE] = {0};
    if (getOrDeriveRootFromChannel(0, root_hash_bytes) == 0) {
        LOG_WARN("No root hash found, not sending");
        return 10 * 1000;
    }
    if (haveActiveRoot_ && memcmp(activeRoot_, root_hash_bytes, SFPP_HASH_SIZE) != 0) {
        // Every piece keyed to the old root is dropped: pulls, holes, queued frames, serve-once,
        // requester shares, cached peer scopes, advert sequence records and a pending advert answer.
        // The serve window budget is archive-wide, not root-keyed, and stays.
        puller_.forgetAll();
        ledger_.forgetAll();
        server_.forgetAll();
        scheduler_.forgetRoot();
        peerState_.forgetRoots();
        advertSeqs_.clear();
    }
    memcpy(activeRoot_, root_hash_bytes, SFPP_HASH_SIZE);
    haveActiveRoot_ = true;

    // One bounded maintenance slice per tick: retention, boot healing, then a row-cap batch. A sweep
    // still owed keeps the next ticks short until it reaches the end of the store.
    const uint32_t maintenanceNowMs = clock_.monoNowMs();
    if (scheduler_.maintenanceDue(maintenanceNowMs)) {
        scheduler_.beginMaintenanceSweep();
        if (store_.maintenanceSlice(root_hash_bytes, SFPP_HASH_SIZE, kMaintenanceSliceRows, scheduler_.maintenanceHeals()))
            scheduler_.finishMaintenanceSweep(clock_.monoNowMs(), kMaintenanceIntervalMs);
    }
    reportChannelStats();

    // The hole ledger is the only thing that sends a request; serving goes first.
    const uint32_t advertMs = (uint32_t)portduino_config.sfpp_enum_interval * 60 * 1000;
    if ((!sfppmode::transmits(portduino_config.sfpp_mode))) {
        puller_.pump(); // expires holes; never sends
        const uint32_t wakeNow = clock_.monoNowMs();
        const uint32_t maintenanceWait = scheduler_.maintenanceWait(wakeNow);
        uint32_t wait = advertMs;
        if (maintenanceWait == 0)
            wait = kMaintenanceSliceMs; // owed slices keep the ticks short
        else if (maintenanceWait < wait)
            wait = maintenanceWait;
        return (int32_t)(wait < kEnumDrainMinMs ? kEnumDrainMinMs : wait);
    }
    // Serving and pulling share the pacer slot; the ledger is the only thing that sends a request.
    server_.drainOne(clock_.monoNowMs());
    puller_.pump();

    // Adverts keep their own schedule: a backlog, a due hole or a pull in flight never silences them.
    const uint32_t nowMs = clock_.monoNowMs();
    if (scheduler_.advertAnswerPending()) {
        uint8_t answerRoot[SFPP_HASH_SIZE] = {0};
        memcpy(answerRoot, scheduler_.advertAnswerRoot(), SFPP_HASH_SIZE);
        const meshtastic_PortNum answerPort = scheduler_.advertAnswerPort();
        scheduler_.clearAdvertAnswer();
        // A refused or empty answer leaves the next request free.
        if (advertiseWindow(answerRoot, SFPP_HASH_SIZE, answerPort) == SendOutcome::Sent)
            scheduler_.noteAdvertAnswerSent(nowMs, advertMs);
    }
    if (scheduler_.advertDue(nowMs)) {
        // A refused advert is tried again soon rather than a whole interval later.
        const bool refused = advertiseWindow(root_hash_bytes, SFPP_HASH_SIZE) == SendOutcome::Refused;
        scheduler_.noteAdvertSent(nowMs, advertMs, refused);
    }

    const uint32_t afterMs = clock_.monoNowMs();
    uint32_t dueAt = 0;
    const bool holeDue = ledger_.nextDueAt(dueAt, afterMs);
    return scheduler_.nextWake(afterMs, server_.anyPending(), puller_.pullInFlight(), holeDue, dueAt,
                               scheduler_.maintenanceDue(afterMs), scheduler_.nextMaintenanceAt(), enumDrainIntervalMs());
}

bool StoreForwardPlusPlusModule::txAllowed(bool polite) const
{
    if (!airTime)
        return true;
    return airTime->isTxAllowedChannelUtil(polite) && airTime->isTxAllowedAirUtil();
}

void StoreForwardPlusPlusModule::handleEncrypted(const meshtastic_MeshPacket *mp, const meshtastic_MeshPacket *p_encrypted)
{
    if (!store_.usable() || portduino_config.sfpp_mode == sfppmode::Mode::Listen)
        return; // Listen presents recovered frames only; it stores nothing
    // This is intended to handle text messages from the local node
    if (mp->from != nodeDB->getNodeNum() && mp->from != 0) {
        return;
    }
    // A text to one node is not channel history; replaying it would show it to the whole channel.
    if (!isBroadcast(mp->to))
        return;

    stored_object lo = ingestTextPacket(*mp, p_encrypted);

    if (lo.from == 0)
        lo.from = nodeDB->getNodeNum();
    const bool senderCopy = lo.from == nodeDB->getNodeNum() || mp->relay_node == nodeDB->getLastByteOfNodeNum(lo.from);
    const uint8_t authClass = sfppLiveAuthClass(*mp);

    if (lo.root_hash_len != 0) {
        store_.insertCanonObject(lo.to, lo.from, lo.id, lo.encrypted_bytes, lo.encrypted_len, lo.message_hash,
                                 RowTime{lo.rx_time, lo.time_basis, lo.boot_id, lo.age_margin}, lo.root_hash, mp->channel,
                                 senderCopy, authClass);
        enumWritesSinceAdvert++;
    }
}

ProcessMessage StoreForwardPlusPlusModule::handleReceived(const meshtastic_MeshPacket &mp)
{
    if (mp.from == nodeDB->getNodeNum() || mp.from == 0) {
        return ProcessMessage::CONTINUE; // don't process our own packets here
    }

    if (portduino_config.sfpp_channel_stats && mp.transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA)
        countChannelTraffic(mp);

    // Allow only LoRa, Multicast UDP, and API packets
    // maybe in the future, only disallow MQTT
    if (mp.transport_mechanism != meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA &&
        mp.transport_mechanism != meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP &&
        mp.transport_mechanism != meshtastic_MeshPacket_TransportMechanism_TRANSPORT_API) {
        return ProcessMessage::CONTINUE; // Let others look at this message also if they want
    }

    if (mp.which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return ProcessMessage::CONTINUE; // reaches here only for the channel stats

    if (currentEncrypted == nullptr) {
        LOG_WARN("StoreForwardpp cannot process text message, due to null pointer");
        return ProcessMessage::CONTINUE;
    }

    if (mp.id != currentEncrypted->id) {
        LOG_WARN("Wrong packet in currentEncrypted, dropping text message");
        return ProcessMessage::CONTINUE; // Let others look at this message also if they want
    }

    if (mp.decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP && mp.to == NODENUM_BROADCAST) {
        if (portduino_config.sfpp_mode == sfppmode::Mode::Listen)
            return ProcessMessage::CONTINUE; // Listen stores nothing
        stored_object lo = ingestTextPacket(mp, currentEncrypted);
        const bool senderCopy = mp.relay_node == nodeDB->getLastByteOfNodeNum(lo.from);
        const uint8_t authClass = sfppLiveAuthClass(mp);

        if (store_.isInDB(lo.message_hash, lo.message_hash_len)) {
            LOG_DEBUG("StoreForwardpp Found text message in archive DB");
            return ProcessMessage::CONTINUE;
        }

        if (lo.root_hash_len != 0) {
            store_.insertCanonObject(lo.to, lo.from, lo.id, lo.encrypted_bytes, lo.encrypted_len, lo.message_hash,
                                     RowTime{lo.rx_time, lo.time_basis, lo.boot_id, lo.age_margin}, lo.root_hash, mp.channel,
                                     senderCopy, authClass);
            enumWritesSinceAdvert++;
        }
        return ProcessMessage::CONTINUE;
    }

    if (isSfppPort(mp.decoded.portnum)) {
        meshtastic_StoreForwardPlusPlus scratch;
        if (pb_decode_from_bytes(mp.decoded.payload.bytes, mp.decoded.payload.size, meshtastic_StoreForwardPlusPlus_fields,
                                 &scratch))
            handleReceivedProtobuf(mp, &scratch);
    }
    return ProcessMessage::CONTINUE;
}

bool StoreForwardPlusPlusModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t)
{
    // SF++ travels under the channel key only; a PKI frame is from an old build.
    if (mp.pki_encrypted)
        return true;
    // An advert addressed to another node is not ours to answer.
    if (t->sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT && !isBroadcast(mp.to) &&
        mp.to != nodeDB->getNodeNum())
        return true;
    puller_.expirePulls(); // a stalled request fails before this frame is read
    // Item frames are not a set-reconciliation type, so they are named explicitly. A REQUEST_DONE
    // is only the legacy refusal when it carries the set-reconciliation scope, not the client answer.
    const bool srType = (sfppsr::isSetReconciliationType(t->sfpp_message_type) &&
                         (t->sfpp_message_type != sfppsr::kLegacyRefusalType || sfppsr::isLegacyRefusal(*t))) ||
                        t->sfpp_message_type == meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME;
    if (srType) {
        switch (t->sfpp_message_type) {
        case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT:
            handleEnumAdvert(mp, t);
            break;
        case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST:
            handleEnumRequest(mp, t);
            break;
        case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE:
            handleEnumProvide(mp, t);
            break;
        case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST:
            handleItemRequest(mp, t);
            break;
        case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT_REQUEST:
            handleAdvertRequest(mp, t);
            break;
        case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_FRAME:
            handleItemFrame(mp, t);
            break;
        case sfppsr::kNotHeldType:
            handleNotHeld(mp, t);
            break;
        case sfppsr::kListingTooLargeType:
            handleListingTooLarge(mp, t);
            break;
        case sfppsr::kLegacyRefusalType: // older archives sent the placeholder for both refusals
            if (t->sr_short_ids_count == 0)
                handleListingTooLarge(mp, t);
            else
                handleNotHeld(mp, t);
            break;
        default:
            break; // retired or unbuilt types
        }
    }
    return true;
}

// A root every archive on a channel derives identically: channel name and key, no node number and no
// clock. The version tag makes a future rule change a clean break.
bool StoreForwardPlusPlusModule::deriveRootFromChannel(ChannelIndex index, uint8_t *_root_hash)
{
    // Keyed by index, never the 1-byte hash: two channels can share a hash. Only the primary is served.
    if (index != 0)
        return false;
    const int16_t channelHash = channels.getHash(index);
    if (channelHash < 0)
        return false;

    CryptoKey key = channels.getKey(index);
    if (key.length < 0)
        return false;

    const char *name = channels.getName(index);
    const std::string channelName = name ? name : "";
    const uint32_t keyLength = static_cast<uint32_t>(key.length);

    static constexpr char kRootDomain[] = "msh-sfpp-root-v1";
    SHA256 root;
    root.update(kRootDomain, sizeof(kRootDomain) - 1);

    const uint8_t hashByte = static_cast<uint8_t>(channelHash);
    root.update(&hashByte, sizeof(hashByte));

    uint8_t lengthBytes[4];
    auto updateLength = [&](uint32_t length) {
        lengthBytes[0] = length & 0xff;
        lengthBytes[1] = (length >> 8) & 0xff;
        lengthBytes[2] = (length >> 16) & 0xff;
        lengthBytes[3] = (length >> 24) & 0xff;
        root.update(lengthBytes, sizeof(lengthBytes));
    };

    updateLength(static_cast<uint32_t>(channelName.size()));
    if (!channelName.empty())
        root.update(channelName.data(), channelName.size());
    updateLength(keyLength);
    if (keyLength > 0)
        root.update(key.bytes, keyLength);

    root.finalize(_root_hash, SFPP_HASH_SIZE);
    return true;
}

// Returns the derived root, adding it on first use. The mapping is keyed by the root, so a second
// channel that happens to share the 1-byte hash keeps its own row instead of replacing this one.
size_t StoreForwardPlusPlusModule::getOrDeriveRootFromChannel(ChannelIndex index, uint8_t *_root_hash)
{
    uint8_t derived[SFPP_HASH_SIZE] = {0};
    if (!deriveRootFromChannel(index, derived))
        return 0;

    uint8_t mapped[SFPP_HASH_SIZE] = {0};
    if (!store_.lookUpFullRootHash(derived, SFPP_HASH_SIZE, mapped)) {
        LOG_INFO("StoreForwardpp Deriving root hash from the channel");
        store_.addRootToMappings(static_cast<ChannelHash>(channels.getHash(index)), derived);
    }

    memcpy(_root_hash, derived, SFPP_HASH_SIZE);
    return SFPP_HASH_SIZE;
}

void StoreForwardPlusPlusModule::countChannelTraffic(const meshtastic_MeshPacket &mp)
{
    if (mp.which_payload_variant != meshtastic_MeshPacket_decoded_tag) {
        opaquePackets[mp.channel & 0xFF]++; // an undecoded packet carries the wire hash
        return;
    }
    if (mp.decoded.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP || !isBroadcast(mp.to))
        return;
    const int16_t hash = channels.getHash(mp.channel); // a decoded packet carries its channel index
    if (hash >= 0)
        channelTexts[hash & 0xFF]++;
}

void StoreForwardPlusPlusModule::reportChannelStats()
{
    static constexpr uint32_t kChannelStatsPeriodMs = 60 * 60 * 1000;
    if (!portduino_config.sfpp_channel_stats)
        return;
    const uint32_t nowMs = clock_.monoNowMs();
    if (channelStatsStartMs == 0) {
        channelStatsStartMs = nowMs;
        return;
    }
    if (!clock_.elapsed(channelStatsStartMs, kChannelStatsPeriodMs))
        return;

    auto list = [](const uint32_t (&counts)[256]) {
        std::string out;
        char entry[24];
        for (int hash = 0; hash < 256; hash++) {
            if (counts[hash] == 0)
                continue;
            snprintf(entry, sizeof(entry), "%s%02x:%u", out.empty() ? "" : ",", hash, (unsigned)counts[hash]);
            out += entry;
        }
        return out;
    };
    const int16_t primary = channels.getHash(0);
    LOG_INFO("SFPP-CHSTAT minutes=%u primary=%02x texts=[%s] opaque=[%s]", (unsigned)((nowMs - channelStatsStartMs) / 60000),
             (unsigned)(primary & 0xFF), list(channelTexts).c_str(), list(opaquePackets).c_str());
    memset(channelTexts, 0, sizeof(channelTexts));
    memset(opaquePackets, 0, sizeof(opaquePackets));
    channelStatsStartMs = nowMs;
}

bool StoreForwardPlusPlusModule::rootForPacket(const meshtastic_MeshPacket &mp, uint8_t *root)
{
    return getOrDeriveRootFromChannel(mp.channel, root) != 0;
}

bool StoreForwardPlusPlusModule::cipherIsChannelText(ChannelIndex index, const std::vector<uint8_t> &cipher, uint32_t to,
                                                     uint32_t from, uint32_t id)
{
    uint8_t plain[MAX_BLOCKSIZE];
    size_t plainLen = 0;
    {
        // The same primitives as the receive path's channel decrypt, on a copy.
        concurrency::LockGuard g(cryptLock);
        if (!sfppDecryptChannelCipher(index, cipher, to, from, id, plain, plainLen))
            return false;
    }
    meshtastic_Data data = meshtastic_Data_init_zero;
    return pb_decode_from_bytes(plain, plainLen, &meshtastic_Data_msg, &data) &&
           data.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP;
}

// How a live capture was authenticated, from the router's verified flag, the channel's AEAD status
// and the sender-side size rule. Never read an inbound signature field to decide this.
static uint8_t sfppLiveAuthClass(const meshtastic_MeshPacket &mp)
{
    if (mp.xeddsa_signed)
        return SfppStore::AuthVerified;
    if (channels.isAEADEnabled(mp.channel))
        return SfppStore::AuthAead;
    return sfppDataFitsSignature(mp.decoded) ? SfppStore::AuthUnsigned : SfppStore::AuthTooLong;
}

int StoreForwardPlusPlusModule::channelIndexForRoot(const uint8_t *prefix, size_t prefixLen)
{
    if (prefixLen == 0 || prefixLen > SFPP_HASH_SIZE)
        return -1;
    for (ChannelIndex index = 0; index < channels.getNumChannels(); index++) {
        uint8_t root[SFPP_HASH_SIZE] = {0};
        if (deriveRootFromChannel(index, root) && memcmp(prefix, root, prefixLen) == 0)
            return index;
    }
    return -1;
}

// should not need size considerations
StoreForwardPlusPlusModule::stored_object
StoreForwardPlusPlusModule::ingestTextPacket(const meshtastic_MeshPacket &mp, const meshtastic_MeshPacket *encrypted_meshpacket)
{
    stored_object lo;
    lo.to = mp.to;
    lo.from = mp.from;
    lo.id = mp.id;
    // Keep the age the packet arrived with; a live packet is normally zero, but a replay or a
    // queued API packet can be older. rx_time is never trusted when it points into the future.
    RowTime live = store_.nowTime();
    RowTime stamped;
    const uint32_t heardAgo = (mp.rx_time != 0 && mp.rx_time <= live.stamp) ? live.stamp - mp.rx_time : 0;
    if (!store_.timeFromAge(heardAgo, stamped))
        stamped = live;
    lo.rx_time = stamped.stamp;
    lo.time_basis = stamped.basis;
    lo.boot_id = stamped.boot_id;
    lo.age_margin = stamped.margin;
    lo.channel_hash = encrypted_meshpacket->channel;
    memcpy(lo.encrypted_bytes, encrypted_meshpacket->encrypted.bytes, encrypted_meshpacket->encrypted.size);
    lo.encrypted_len = encrypted_meshpacket->encrypted.size;
    sfppframe::messageHash(encrypted_meshpacket->encrypted.bytes, encrypted_meshpacket->encrypted.size, mp.to, mp.from, mp.id,
                           lo.message_hash);
    lo.message_hash_len = SFPP_HASH_SIZE;
    lo.root_hash_len = getOrDeriveRootFromChannel(mp.channel, lo.root_hash); // the decoded index, never the hash
    return lo;
}

StoreForwardPlusPlusModule *storeForwardPlusPlusModule;

bool StoreForwardPlusPlusModule::writeAdvertSeqBlock(uint32_t block)
{
    const std::string path = portduino_config.sfpp_db_path + "storeforwardpp.seq";
    const std::string tmp = path + ".tmp";
    FILE *file = fopen(tmp.c_str(), "w");
    if (file == nullptr)
        return false;
    bool ok = fprintf(file, "%u\n", (unsigned)block) > 0;
    ok = fflush(file) == 0 && ok;
    ok = fsync(fileno(file)) == 0 && ok;
    ok = fclose(file) == 0 && ok;
    if (!ok) {
        remove(tmp.c_str());
        return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

void StoreForwardPlusPlusModule::warnAdvertSeqOnce()
{
    if (advertSeqWarned_)
        return;
    LOG_WARN("SF++ advert sequence file is not writable; adverts will omit advert_seq");
    advertSeqWarned_ = true;
    advertSeqWarns_++;
}

void StoreForwardPlusPlusModule::loadAdvertSeq()
{
    const std::string path = portduino_config.sfpp_db_path + "storeforwardpp.seq";
    uint32_t block = 1;
    std::ifstream in(path);
    if (in) {
        std::string line;
        if (std::getline(in, line)) {
            try {
                const unsigned long parsed = std::stoul(line);
                if (parsed > 0 && parsed < UINT32_MAX - kAdvertSeqBlock)
                    block = (uint32_t)parsed;
            } catch (...) {
                block = 1;
            }
        }
    }
    advertSeq_ = block;
    advertSeqBlockEnd_ = block + kAdvertSeqBlock;
    // Write the next block before this one is used: a crash only skips numbers, never reuses one.
    advertSeqWritable_ = writeAdvertSeqBlock(advertSeqBlockEnd_);
    if (!advertSeqWritable_)
        warnAdvertSeqOnce();
}

uint32_t StoreForwardPlusPlusModule::nextAdvertSeq()
{
    if (!advertSeqWritable_)
        return 0;
    if (advertSeq_ >= advertSeqBlockEnd_) {
        const uint32_t next = advertSeqBlockEnd_;
        if (!writeAdvertSeqBlock(next + kAdvertSeqBlock)) {
            advertSeqWritable_ = false;
            warnAdvertSeqOnce();
            return 0;
        }
        advertSeq_ = next;
        advertSeqBlockEnd_ = next + kAdvertSeqBlock;
    }
    return advertSeq_++;
}

bool StoreForwardPlusPlusModule::acceptAdvertSeq(const uint8_t *root, NodeNum peer, uint32_t seq, uint32_t nowMs)
{
    for (auto &record : advertSeqs_) {
        if (record.peer != peer || memcmp(record.root, root, SFPP_HASH_SIZE) != 0)
            continue;
        if (clock_.elapsed(record.acceptedMs, kAdvertSeqTtlMs)) {
            // A wiped archive after a day of silence starts again from the beginning.
            record.seq = seq;
            record.acceptedMs = nowMs;
            return true;
        }
        if ((int32_t)(seq - record.seq) > 0) {
            record.seq = seq;
            record.acceptedMs = nowMs;
            return true;
        }
        return false;
    }
    if (advertSeqs_.size() >= kAdvertSeqRecordsMax) {
        auto oldest = advertSeqs_.begin();
        for (auto it = advertSeqs_.begin(); it != advertSeqs_.end(); ++it)
            if ((int32_t)(it->acceptedMs - oldest->acceptedMs) < 0)
                oldest = it;
        advertSeqs_.erase(oldest);
    }
    AdvertSeqRecord record;
    record.peer = peer;
    memcpy(record.root, root, SFPP_HASH_SIZE);
    record.seq = seq;
    record.acceptedMs = nowMs;
    advertSeqs_.push_back(record);
    return true;
}

#endif // has include sqlite3