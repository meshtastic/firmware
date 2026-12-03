#pragma once
// Compiled into every Linux meshtasticd build: missing sqlite3 is a build error, never a silent omission.
#if ARCH_PORTDUINO && !ARCH_PORTDUINO_WASM && !MESHTASTIC_EXCLUDE_SFPP
#if !__has_include("sqlite3.h")
#error                                                                                                                           \
    "SF++ needs the sqlite3 headers: install libsqlite3-dev (Debian), sqlite-devel (Fedora) or sqlite-dev (Alpine), or build with -DMESHTASTIC_EXCLUDE_SFPP=1"
#endif
#define SFPP_ENABLED 1
#include "Channels.h"
#include "ProtobufModule.h"
#include "Router.h"
#include "SfppClock.h"
#include "SfppHoleLedger.h"
#include "SfppPeerLink.h"
#include "SfppPeerState.h"
#include "SfppPuller.h"
#include "SfppScheduler.h"
#include "SfppServer.h"
#include "SfppStore.h"
#include "SinglePortModule.h"
#include "mesh/generated/meshtastic/storeforward.pb.h"
#include "platform/portduino/PortduinoGlue.h"
#include "sfpp/SfppFrame.h"
#include "sfpp/SfppMode.h"
#include "sfpp/SketchIndex.h"
#include "sfpp/SketchWire.h"

#include <deque>
#include <string>
#include <vector>

// Store and forward ++: archives keep a channel's recent broadcast texts and reconcile them by
// advertising a sketch of their window; a hole ledger schedules every request for what is missing.
class StoreForwardPlusPlusModule : public ProtobufModule<meshtastic_StoreForwardPlusPlus>, private concurrency::OSThread
{
  public:
    // Sent went on air; Dropped never will (discard it, charge nothing); Refused may go later.
    using SendOutcome = SfppSendOutcome;
#ifdef PIO_UNIT_TESTING
    // The test fixture is the only way to reach the components; see test/sfpp_fixture.h.
    friend struct SfppTestProbe;
#endif

    // Stamped into PRAGMA user_version. A store with any other value is moved aside, never migrated.
    static constexpr int kSchemaVersion = SfppStore::kSchemaVersion;

    /** Constructor
     *
     */
    StoreForwardPlusPlusModule();

    /*
      -Override the wantPacket method.
    */
    virtual bool wantPacket(const meshtastic_MeshPacket *p) override
    {
        if (!store_.usable())
            return false; // the store could not be opened: SF++ is off
        // An undecoded packet has no portnum; only the channel stats count it.
        if (p->which_payload_variant != meshtastic_MeshPacket_decoded_tag)
            return portduino_config.sfpp_channel_stats;
        if (p->decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP || isSfppPort(p->decoded.portnum)) {
            return true;
        }
        return false;
    }

    void handleEncrypted(const meshtastic_MeshPacket *, const meshtastic_MeshPacket *);

  protected:
    virtual ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override;
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t) override;

    virtual int32_t runOnce() override;

  private:
    using stored_object = SfppStore::stored_object;
    using RowTime = SfppStore::RowTime;
    using RowAge = SfppStore::RowAge;
    using IdentityHit = SfppStore::IdentityHit;

    SfppClock clock_;
    SfppStore store_{clock_};

    // Opt-in per-channel traffic counts, logged hourly: broadcast texts by channel hash, and packets
    // this node cannot decode by their wire hash. Counts only, never content.
    void countChannelTraffic(const meshtastic_MeshPacket &mp);
    void reportChannelStats();
    uint32_t channelTexts[256] = {};
    uint32_t opaquePackets[256] = {};
    uint32_t channelStatsStartMs = 0;

    // The module's single send boundary; EnumListenOnly drops every packet here.
    ErrorCode sendSfppPacket(meshtastic_MeshPacket *p, RxSource src, bool ccToPhone, const char *type);
    // Channel and regional-airtime gate: polite uses the lower channel threshold.
    bool txAllowed(bool polite) const;

    // --- Repair exchange: adverts, listings, item requests and frames ---

    SendOutcome advertiseWindow(uint8_t *root_hash, size_t root_hash_len,
                                meshtastic_PortNum port = meshtastic_PortNum_UNKNOWN_APP);
    static uint32_t ownSignatureOverhead();
    // The scope's in-memory root picks the channel the frame goes out on.
    // Sent went on air; Dropped never will (discard it, charge nothing); Refused may go later.
    SendOutcome sendEnumMessage(const meshtastic_StoreForwardPlusPlus &msg, NodeNum to, const char *type,
                                const sfppsr::Scope &scope, size_t sketchBytes = 0,
                                meshtastic_PortNum port = meshtastic_PortNum_UNKNOWN_APP,
                                SfppSendLane lane = SfppSendLane::Reply);
    void logEnum(const char *dir, const char *type, const sfppsr::Scope &scope, size_t payloadBytes, NodeNum peer, int ids,
                 int frameIndex, int frameTotal, size_t sketchBytes = 0, uint32_t advertSeq = 0);
    void handleEnumAdvert(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    void handleEnumRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    void handleEnumProvide(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    void handleAdvertRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    void handleItemRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    // Tell a requester its window cannot be listed in one request instead of cutting the pages.
    void signalListingTooLarge(const meshtastic_MeshPacket &mp, const uint8_t *root, const sfppsr::Scope &scope);
    void handleItemFrame(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    // The source cannot serve these IDs: strike it for each without waiting out the pull deadline.
    void handleNotHeld(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    // The source cannot list its window in one request: stop waiting for pages.
    void handleListingTooLarge(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    // Hands a recovered original to the local phone once, when its row is deliverable.
    void deliverRecovered(ChannelIndex index, const sfppframe::Replay &replay, NodeNum via);
    // One INFO line per channel on an advert tick: row counts by class and state.
    void logAuthSummary(ChannelIndex index, const uint8_t *root, size_t root_len);

    // The mode the released store_forward fields ask for, reported once when it changes.
    sfppmode::Mode reportedMode_ = sfppmode::Mode::Off;
    // Clamp the requested mode to this node's capabilities, write it back and log a change.
    void reportMode(bool hasStore);

    // --- The pull side: the hole ledger schedules every request ---
    bool summaryMatchesPeer(const uint8_t *root, NodeNum peer);
    bool windowMatches(const uint8_t *root, uint32_t windowS, uint32_t marginS, uint32_t count, uint64_t checksum,
                       bool *knownOnly = nullptr);
    bool holdsInWindow(const uint8_t *root, pinsketch::Element id);
    bool pullAllowed();
    SfppPuller::Host pullHost();

    // Derives a channel's root from its name and key, by channel index; only the primary is served.
    bool deriveRootFromChannel(ChannelIndex, uint8_t *);

    // Returns the derived root, adding its mapping on first use.
    size_t getOrDeriveRootFromChannel(ChannelIndex, uint8_t *);

    // The root a received frame belongs to: that of the channel it was decoded on.
    bool rootForPacket(const meshtastic_MeshPacket &mp, uint8_t *root);

    // The channel index whose root starts with this prefix, or -1 when no served channel has it.
    int channelIndexForRoot(const uint8_t *prefix, size_t prefixLen);

    // True when the ciphertext decrypts under this channel's key to a text. Only a recovered copy is
    // decrypted; the object is filed and served exactly as it arrived.
    bool cipherIsChannelText(ChannelIndex index, const std::vector<uint8_t> &cipher, uint32_t to, uint32_t from, uint32_t id);

    // Takes the decrypted MeshPacket and the encrypted packet copy, and builds a stored object with
    // its message hash.
    stored_object ingestTextPacket(const meshtastic_MeshPacket &, const meshtastic_MeshPacket *);

    // Repair exchange state; split objects being reassembled at once, shared between peers.
    static constexpr size_t kReassemblySlots = 16;
    sfppframe::Reassembler enumReassembler{kReassemblySlots};
    // Canonical text writes since the previous advert; the next advert's sketch capacity follows it.
    uint32_t enumWritesSinceAdvert = 0;

    uint32_t enumSketchSkips = 0; // decodes skipped as known to exceed the sketch

    // Boot counters for the recovered-object states and serve filter.
    uint32_t heldUndispensableCount = 0;
    uint32_t verifiedHoleCount = 0;
    uint32_t serveWithheldCount = 0;
    uint32_t lastWithheldLogMs = 0;

    sfppledger::HoleLedger ledger_;
    SfppPeerState peerState_{clock_};
    SfppScheduler scheduler_;
    SfppServer server_;
    SfppPuller puller_;
    uint8_t lastClockQuality_ = 0; // RTCQualityNone: a rise to NTP starts a healing sweep
    uint32_t testPullRefusals_ = 0;

    // The root the puller and ledger are keyed to; a change drops their pending work.
    uint8_t activeRoot_[SFPP_HASH_SIZE] = {0};
    bool haveActiveRoot_ = false;
    // Advert replay guard: the last accepted sequence per (peer, root), verified adverts only.
    struct AdvertSeqRecord {
        NodeNum peer = 0;
        uint8_t root[SFPP_HASH_SIZE] = {0};
        uint32_t seq = 0;
        uint32_t acceptedMs = 0;
    };
    static constexpr size_t kAdvertSeqRecordsMax = 32;
    static constexpr uint32_t kAdvertSeqTtlMs = 24u * 60u * 60u * 1000u;
    std::vector<AdvertSeqRecord> advertSeqs_;
    uint32_t advertReplaysDropped_ = 0;
    bool acceptAdvertSeq(const uint8_t *root, NodeNum peer, uint32_t seq, uint32_t nowMs);

    // Persistent sender sequence: `next_block` in storeforwardpp.seq, one write per 256 adverts.
    static constexpr uint32_t kAdvertSeqBlock = 256;
    bool advertSeqWritable_ = true;
    bool advertSeqWarned_ = false;
    uint32_t advertSeqWarns_ = 0;
    uint32_t advertSeq_ = 0;
    uint32_t advertSeqBlockEnd_ = 0;
    void warnAdvertSeqOnce();
    void loadAdvertSeq();
    uint32_t nextAdvertSeq();
    bool writeAdvertSeqBlock(uint32_t block);
};

extern StoreForwardPlusPlusModule *storeForwardPlusPlusModule;
#endif