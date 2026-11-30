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
#include "SfppStore.h"
#include "SinglePortModule.h"
#include "mesh/generated/meshtastic/storeforward.pb.h"
#include "platform/portduino/PortduinoGlue.h"
#include "sfpp/SfppFrame.h"
#include "sfpp/SketchIndex.h"
#include "sfpp/SketchWire.h"

#include <deque>
#include <string>

// Every SF++ send spends one rolling archive budget. A lane reserves a share of the window so a
// serve backlog cannot starve control traffic; a client lane and a text-first rule extend this shape.
enum class SfppSendLane : uint8_t { Advert = 0, Reply = 1, Request = 2, Count = 3 };

// Store and forward ++: archives keep a channel's recent broadcast texts and reconcile them by
// advertising a sketch of their window; a hole ledger schedules every request for what is missing.
class StoreForwardPlusPlusModule : public ProtobufModule<meshtastic_StoreForwardPlusPlus>, private concurrency::OSThread
{
  public:
#ifdef PIO_UNIT_TESTING
    void testPromoteScratchMatches(const uint8_t *root, uint32_t bucket, std::vector<pinsketch::Element> &ids)
    {
        promoteScratchMatches(root, bucket, ids);
    }
    SfppStore &testStore() { return store_; }
    uint32_t testChannelTexts(uint8_t hash) const { return channelTexts[hash]; }
    uint32_t testOpaquePackets(uint8_t hash) const { return opaquePackets[hash]; }
    uint32_t testSketchSkips() const { return enumSketchSkips; }
    sfppledger::HoleLedger &testLedger() { return ledger_; }
    const sfppledger::HoleLedger &testLedger() const { return ledger_; }
    const sfpplink::PeerLinks &testPeerLinks() const { return peerLinks_; }
    size_t testPullsInFlight() const { return pulls_.size(); }
    uint32_t testPullDeadline(size_t index) const { return pulls_[index].deadlineMs; }
    size_t testServeWindowUsed() const { return serveWindowSends.size(); }
    uint32_t testPerRequesterIntervalMs() const { return perRequesterIntervalMs(); }
    uint32_t testPeerSignatureOverhead(NodeNum peer) const
    {
        for (const auto &entry : enumPeerScopes)
            if (entry.peer == peer)
                return entry.signatureOverhead;
        return UINT32_MAX;
    }
    uint32_t testHeldUndispensableCount() const { return heldUndispensableCount; }
    uint32_t testVerifiedHoleCount() const { return verifiedHoleCount; }
    uint32_t testServeWithheldCount() const { return serveWithheldCount; }
    bool testAdvertAnswerPending() const { return advertAnswerPending; }
    // Makes the scheduled advert due on the next tick, as if its interval had passed.
    void testAdvertNow() { advertScheduled = false; }
    size_t testRequesterSlots() const { return enumTxQueues.size(); }
    // Refuses the next N pulls at the gate, as a busy channel would.
    void testRefusePulls(uint32_t n) { testPullRefusals_ = n; }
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
    /** Called to handle a particular incoming message
    @return ProcessMessage::STOP if you've guaranteed you've handled this message and no other handlers should be considered for
    it
    */
    virtual ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override;
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t) override;

    virtual int32_t runOnce() override;

    // Summarises one content bucket: its short IDs, their XOR checksum and their count.
    bool buildBucketSummary(const uint8_t *root_hash, size_t root_hash_len, uint32_t bucket, sfppsr::BucketSummary &out);

  private:
    using stored_object = SfppStore::stored_object;
    using RowTime = SfppStore::RowTime;
    using RowAge = SfppStore::RowAge;
    using IdentityHit = SfppStore::IdentityHit;

    SfppClock clock_;
    SfppStore store_{clock_};

    bool linkIsFresh(const stored_object &lo) const;

    // Opt-in per-channel traffic counts, logged hourly: broadcast texts by channel hash, and packets
    // this node cannot decode by their wire hash. Counts only, never content.
    void countChannelTraffic(const meshtastic_MeshPacket &mp);
    void reportChannelStats();
    uint32_t channelTexts[256] = {};
    uint32_t opaquePackets[256] = {};
    uint32_t channelStatsStartMs = 0;

    // The module's single send boundary; EnumListenOnly drops every packet here.
    ErrorCode sendSfppPacket(meshtastic_MeshPacket *p, RxSource src, bool ccToPhone);
    // Channel and regional-airtime gate: polite uses the lower channel threshold.
    bool txAllowed(bool polite) const;

    // --- Arm C: detector + short-ID enumeration (StoreAndForward.Repair = enum) ---

    enum class SendOutcome : uint8_t { Sent, Dropped, Refused };
    SendOutcome advertiseWindow(uint8_t *root_hash, size_t root_hash_len,
                                meshtastic_PortNum port = meshtastic_PortNum_UNKNOWN_APP);
    static uint32_t ownSignatureOverhead();
    uint32_t perRequesterIntervalMs() const;
    void rememberPeerScope(NodeNum peer, const uint8_t *root_hash, const sfppsr::AdvertScope &scope);
    // The scope's in-memory root picks the channel the frame goes out on.
    // Sent went on air; Dropped never will (discard it, charge nothing); Refused may go later.
    SendOutcome sendEnumMessage(const meshtastic_StoreForwardPlusPlus &msg, NodeNum to, const char *type,
                                const sfppsr::Scope &scope, size_t sketchBytes = 0,
                                meshtastic_PortNum port = meshtastic_PortNum_UNKNOWN_APP,
                                SfppSendLane lane = SfppSendLane::Reply);
    void logEnum(const char *dir, const char *type, const sfppsr::Scope &scope, size_t payloadBytes, NodeNum peer, int ids,
                 int frameIndex, int frameTotal, size_t sketchBytes = 0);
    void handleEnumAdvert(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    // Decodes the advert's sketch against the peer's window and notes what we lack; false when it
    // does not decode to a believable difference.
    bool noteSketchHoles(const sfppsr::Advert &advert, sfppsr::BucketSummary &local, const uint8_t *root, NodeNum peer,
                         uint32_t windowS, uint32_t marginS);
    void handleEnumRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    void handleEnumProvide(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    // ages[i] is a lower bound on listed[i]'s age (its page's youngest object), 0 when unknown.
    void onListingComplete(const uint8_t *root, NodeNum peer, std::vector<pinsketch::Element> &listed,
                           const std::vector<uint32_t> &ages, bool answeredUs);
    void handleAdvertRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    uint32_t advertAnswerMs = 0;  // last advert sent in answer to a request
    bool advertScheduled = false; // false until the first advert: the first tick sends one
    uint32_t nextAdvertMs = 0;
    bool advertAnswerPending = false;
    uint8_t advertAnswerRoot[SFPP_HASH_SIZE] = {0};
    meshtastic_PortNum advertAnswerPort = meshtastic_PortNum_UNKNOWN_APP;
    void handleItemRequest(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    void handleItemFrame(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    // The source cannot serve these IDs: strike it for each without waiting out the pull deadline.
    void handleNotHeld(const meshtastic_MeshPacket &mp, meshtastic_StoreForwardPlusPlus *t);
    // The overhead this peer declared in its last advert, or UINT32_MAX when none was cached.
    uint32_t peerSignatureOverhead(NodeNum peer) const;
    // Hands a recovered original to the local phone once, when its row is deliverable.
    void deliverRecovered(ChannelIndex index, const sfppframe::Replay &replay);
    // One INFO line per channel on an advert tick: row counts by class and state.
    void logAuthSummary(ChannelIndex index, const uint8_t *root, size_t root_len);

    // --- The pull side: the hole ledger schedules every request ---
    struct SharedWindow {
        uint32_t windowS;
        uint32_t marginS;
    };
    SharedWindow sharedWindowWith(NodeNum peer, const uint8_t *root) const;
    bool summaryMatchesPeer(const uint8_t *root, NodeNum peer);
    bool windowMatches(const uint8_t *root, uint32_t windowS, uint32_t marginS, uint32_t count, uint64_t checksum,
                       bool *knownOnly = nullptr);
    bool holdsInWindow(const uint8_t *root, pinsketch::Element id);
    bool pullAllowed();
    bool ledgerDueNow() const;
    void pumpLedger();
    void settleQuarantinedHoles();
    void expirePulls();
    void sendDuePull();
    uint32_t pullDeadlineMs(uint32_t frames, NodeNum peer, const uint8_t *root) const;
    uint32_t peerDrainMs(NodeNum peer, const uint8_t *root) const;
    void finishProbeId(const uint8_t *root, NodeNum peer, pinsketch::Element id);

    // Item frames are queued per requester and drained from runOnce() round-robin, so a 32-object
    // request cannot overflow the radio's 16-entry TX queue and one requester cannot starve another.
    struct EnumOutgoing {
        meshtastic_StoreForwardPlusPlus msg;
        NodeNum to;
        sfppsr::Scope scope;
        const char *type;
        pinsketch::Element id = 0;
        uint32_t windowS = 0;                                     // the window a listing page covers, 0 for an object
        meshtastic_PortNum port = meshtastic_PortNum_UNKNOWN_APP; // the request's port, so a reply goes back the way it came
        SfppSendLane lane = SfppSendLane::Reply;
    };
    // Whether the whole reply fitted the per-requester queue: a truncated listing must be signalled,
    // not silently cut, and a refusal for a full table is not a size problem.
    enum class QueueResult : uint8_t { Queued, Truncated, Refused };
    struct EnumRequester {
        NodeNum to = 0;
        uint32_t lastUsedMs = 0;
        std::deque<EnumOutgoing> queue;
    };
    // The per-requester fair share outlives its queue, so a requester that empties and asks again
    // inside the same window keeps what it has already sent.
    struct RequesterShare {
        NodeNum to = 0;
        uint32_t windowStartMs = 0;
        uint8_t sentInWindow = 0;
    };
    struct EnumAdmission {
        NodeNum peer;
        uint32_t atMs;
    };
    bool admitRequester(NodeNum peer, uint32_t nowMs);
    QueueResult queueEnumFrames(const std::vector<meshtastic_StoreForwardPlusPlus> &frames, NodeNum requester, NodeNum dest,
                                const sfppsr::Scope &scope, const char *type, pinsketch::Element id = 0,
                                meshtastic_PortNum port = meshtastic_PortNum_UNKNOWN_APP, uint32_t windowS = 0,
                                SfppSendLane lane = SfppSendLane::Reply);
    void queueItemFrames(const std::vector<meshtastic_StoreForwardPlusPlus> &frames, NodeNum requester, NodeNum dest,
                         const sfppsr::Scope &scope, pinsketch::Element id = 0,
                         meshtastic_PortNum port = meshtastic_PortNum_UNKNOWN_APP);
    bool enumRequesterHasQueued(NodeNum to, pinsketch::Element id) const;
    bool enumRequesterHasListing(NodeNum to, const uint8_t *root, uint32_t windowS) const;
    // Tell a requester its window cannot be listed in one request instead of cutting the pages.
    void signalListingTooLarge(const meshtastic_MeshPacket &mp, const uint8_t *root, const sfppsr::Scope &scope);
    void noteRequesterActivity(NodeNum to);
    bool drainOneEnumFrame();
    bool serveBudgetAvailable(SfppSendLane lane = SfppSendLane::Reply);
    bool consumeServeBudget(SfppSendLane lane = SfppSendLane::Reply);
    bool anyEnumQueuePending() const;
    RequesterShare &shareFor(NodeNum to, uint32_t nowMs);

    // A scratch row whose short ID the peer also holds is already "held"; move it into
    // the bucket and drop it from the fetch list instead of re-fetching it.
    struct PromotedRow {
        pinsketch::Element id;
        uint8_t hash[SFPP_HASH_SIZE];
    };
    void promoteScratchMatches(const uint8_t *root_hash, uint32_t bucket, std::vector<pinsketch::Element> &ids,
                               std::vector<PromotedRow> *promoted = nullptr);

    // Derives a channel's root from its name and key, by channel index; only the primary is served.
    bool deriveRootFromChannel(ChannelIndex, uint8_t *);

    // Returns the derived root, adding its mapping on first use.
    size_t getOrDeriveRootFromChannel(ChannelIndex, uint8_t *);

    // The root a received frame belongs to: that of the channel it was decoded on.
    bool rootForPacket(const meshtastic_MeshPacket &mp, uint8_t *root);

    // The channel index whose root starts with this prefix, or -1 when no served channel has it.
    int channelIndexForRoot(const uint8_t *prefix, size_t prefixLen);

    // True when the ciphertext decrypts under this channel's key to a text. Only a scratch copy is
    // decrypted; the object is filed and served exactly as it arrived.
    bool cipherIsChannelText(ChannelIndex index, const std::vector<uint8_t> &cipher, uint32_t to, uint32_t from, uint32_t id);

    // Takes the decrypted MeshPacket and the encrypted packet copy, and builds a stored object.
    // Generates a message hash, but does not set the commit hash
    stored_object ingestTextPacket(const meshtastic_MeshPacket &, const meshtastic_MeshPacket *);

    uint32_t rebroadcastTimeout = 3600; // Messages older than this (in seconds) will not be rebroadcast
    bool doing_split_send = false;
    stored_object split_link_out;

    bool doing_split_receive = false;
    stored_object split_link_in;

    bool did_announce_last = false;

    uint32_t texts_rebroadcast = 0;
    uint32_t sent_from_scratch = 0;
    uint32_t received_from_scratch = 0;

    // Enumeration (arm C) state.
    sfppframe::Reassembler enumReassembler{16};
    // Canonical text writes since the previous advert; the next advert's sketch capacity follows it.
    uint32_t enumWritesSinceAdvert = 0;

    uint32_t enumSketchSkips = 0; // decodes skipped as known to exceed the sketch

    // Boot counters for the recovered-object states and serve filter.
    uint32_t heldUndispensableCount = 0;
    uint32_t verifiedHoleCount = 0;
    uint32_t serveWithheldCount = 0;
    uint32_t lastWithheldLogMs = 0;

    sfppledger::HoleLedger ledger_;
    sfpplink::PeerLinks peerLinks_;
    void notePeerLink(NodeNum peer); // hands the peer's measured loss to the ledger
    // One request in flight: a listing or up to a frame of item IDs, failed when its progress
    // deadline passes with no frame from that peer for it.
    struct PullRequest {
        uint8_t root[SFPP_HASH_SIZE];
        NodeNum peer;
        bool listing;
        std::vector<pinsketch::Element> ids; // item IDs still awaited
        uint32_t asked = 0;                  // item IDs the request named
        uint32_t fromPeer = 0;               // of those, filled by objects the asked peer sent
        uint32_t byOthers = 0;               // of those, filled first by another source
        uint32_t deadlineMs;
        uint32_t recovered = 0;
        uint32_t rx = 0;
        uint32_t rxBytes = 0;
        std::deque<uint32_t> rxMs; // frames received in the last serve window, oldest first
    };
    std::vector<PullRequest> pulls_;
    void notePullProgress(PullRequest &pull, NodeNum peer, const uint8_t *root);
    PullRequest *pullFrom(const uint8_t *root, NodeNum peer, bool listing);
    void endPull(size_t index, const char *result);
    void releasePull(size_t index);
    void settlePullSend(SendOutcome outcome);
    uint32_t testPullRefusals_ = 0;
    // Frames from a peer while our pull to it is active, in the last window, so a fresh request's
    // deadline knows when that peer's reply budget rolls over even when the new request has only
    // one ID; a frame to another requester still counts because the peer is busy, not silent.
    struct InboundReply {
        NodeNum from;
        uint32_t atMs;
    };
    std::deque<InboundReply> recentReplyFrames;
    void noteInboundReply(NodeNum from);
    uint32_t replyWindowPauseMs(NodeNum peer, uint32_t nowMs) const;

    // Listing pages from one lister, assembled whether they answer us or another archive.
    struct ListingAssembly {
        uint8_t root[SFPP_HASH_SIZE];
        NodeNum peer;
        uint8_t total;
        uint8_t seenCount;
        bool seen[255];
        std::vector<pinsketch::Element> ids;
        std::vector<uint32_t> ages; // each ID's page's youngest age
        uint32_t heardMs;
    };
    std::vector<ListingAssembly> listings_;

    // Shared short IDs being probed for a hidden collision: when the last resolves and the
    // checksum still differs, the difference is quarantined.
    struct ProbeId {
        uint8_t root[SFPP_HASH_SIZE];
        NodeNum peer;
        pinsketch::Element id;
    };
    std::vector<ProbeId> probes_;

    // What each peer last declared about its store: schema, retention, window and size.
    struct EnumPeerScope {
        uint8_t root[SFPP_HASH_SIZE];
        NodeNum peer;
        sfppsr::AdvertScope scope;
        uint32_t heardMs;
        uint32_t lastDifference = 0; // the last difference observed with this peer, 0 when unknown
        uint32_t advertCount = 0;    // the summary its last advert carried
        uint64_t advertChecksum = 0;
        pinsketch::Sketch advertSketch; // the set that summary describes, to verify a fold
        int advertShift = 0;            // the quantum shift that aligned the advert's window
        bool summaryKnown = false;
        uint32_t signatureOverhead = 0; // from its last advert: 0 accepts unsigned
    };
    void notePeerDifference(NodeNum peer, const uint8_t *root, uint32_t difference);
    uint32_t peerDifference(NodeNum peer, const uint8_t *root) const;

    // Serve-once: an object or a window listing served or queued to one requester is not sent to
    // another inside the cooldown; the first serve was overheard and filed by its neighbours. A
    // requester refused that way and asking again missed the overheard copy: it is served once more.
    enum class ServeMark : uint8_t { Served, Refused, Retried };
    struct RecentServe {
        uint8_t root[SFPP_HASH_SIZE];
        pinsketch::Element id; // the short ID, or 0 for a listing
        uint32_t windowS;      // the listed window, or 0 for an object
        NodeNum to;
        uint32_t atMs;
        ServeMark mark;
    };
    std::deque<RecentServe> recentServes;
    bool servedToAnother(const uint8_t *root, pinsketch::Element id, uint32_t windowS, NodeNum requester, uint32_t cooldownS);
    void noteServed(const uint8_t *root, pinsketch::Element id, uint32_t windowS, NodeNum requester,
                    ServeMark mark = ServeMark::Served);
    std::vector<EnumPeerScope> enumPeerScopes;

    std::vector<EnumRequester> enumTxQueues;
    std::deque<EnumAdmission> enumAdmissions;
    std::deque<RequesterShare> requesterShares;
    size_t enumQueueCursor = 0;
    uint32_t enumLastDrainMs = 0;
    // Rolling 10 min of every SF++ send, by lane: the one archive-wide transmission budget.
    struct ServeSpend {
        uint32_t atMs;
        SfppSendLane lane;
    };
    std::deque<ServeSpend> serveWindowSends;
};

extern StoreForwardPlusPlusModule *storeForwardPlusPlusModule;
#endif