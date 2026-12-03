#pragma once
// Pulls, listings and collision probes: the requests this archive makes for what it lacks, the
// listings it assembles from peers, and the short-ID probes that resolve a hidden second object.
#if __has_include("sqlite3.h")

#include "SfppClock.h"
#include "SfppHoleLedger.h"
#include "SfppPeerLink.h"
#include "SfppServer.h"
#include "SfppStore.h"
#include "mesh/MeshTypes.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include "mesh/generated/meshtastic/portnums.pb.h"
#include "mesh/generated/meshtastic/storeforward.pb.h"
#include "sfpp/PinSketch.h"
#include "sfpp/SketchWire.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

class SfppPuller
{
  public:
    using SendFn = std::function<SfppSendOutcome(const meshtastic_StoreForwardPlusPlus &, NodeNum, const char *,
                                                 const sfppsr::Scope &, size_t, meshtastic_PortNum, SfppSendLane)>;

    struct SharedWindow {
        uint32_t windowS = 0;
        uint32_t marginS = 0;
    };
    // A snapshot of what a peer last declared, so the puller reads no module state.
    struct PeerAdvert {
        bool found = false;
        bool summaryKnown = false;
        uint32_t windowS = 0;
        uint32_t storeSize = 0;
        uint32_t advertCount = 0;
        uint64_t advertChecksum = 0;
        int advertShift = 0;
        pinsketch::Sketch sketch;
    };

    // The module-owned pieces the puller still asks through callbacks.
    struct Host {
        std::function<bool()> pullAllowed;
        std::function<bool(uint32_t)> pacerFree;
        std::function<void(uint32_t)> notePacerUsed;
        std::function<uint32_t(NodeNum, const uint8_t *)> peerDrainMs;
        std::function<SharedWindow(NodeNum, const uint8_t *)> sharedWindow;
        std::function<bool(const uint8_t *, NodeNum)> summaryMatchesPeer;
        std::function<void(NodeNum, const uint8_t *, uint32_t)> notePeerDifference;
        std::function<bool(const uint8_t *, pinsketch::Element)> holdsInWindow;
        std::function<void()> wakeSoon;
        std::function<void(NodeNum)> notePeerLink;
        std::function<PeerAdvert(NodeNum, const uint8_t *)> peerAdvert;
    };

    SfppPuller(SfppStore &store, sfppledger::HoleLedger &ledger, sfpplink::PeerLinks &peerLinks, SendFn send,
               const SfppClock &clock, Host host);

    // A decoded advert difference became holes; false when it does not decode to a believable one.
    bool noteAdvertDifference(const sfppsr::Advert &advert, sfppsr::SetSummary &local, const uint8_t *root, NodeNum peer,
                              uint32_t windowS, uint32_t marginS);
    // One listing page from a peer, assembled with its siblings and finished when the last arrives.
    void noteListingPage(const meshtastic_MeshPacket &mp, const sfppsr::ShortIdList &list, const uint8_t *root);
    // A stalled request fails before the next frame is read.
    void expirePulls();
    // Expire, send a due request, then settle the quarantined holes a peer's sketch proves.
    void pump();
    bool pullInFlight() const { return !pulls_.empty(); }
    // Drops every in-flight pull, listing and probe; used when the served root changes.
    void forgetAll() { pulls_.clear(); }
#ifdef PIO_UNIT_TESTING
    size_t pullCount() const { return pulls_.size(); }
    uint32_t pullDeadline(size_t index) const { return pulls_[index].deadlineMs; }
    void testNoteInboundReply(NodeNum from) { noteInboundReply(from); }
    size_t testRecentReplies(NodeNum peer) const
    {
        size_t count = 0;
        for (const auto &entry : recentReplyFrames)
            count += entry.from == peer;
        return count;
    }
    size_t testRecentRepliesTotal() const { return recentReplyFrames.size(); }
#endif

    // A frame arrived for a pull: count it, push the deadline out and pause a spent reply window.
    // Returns true when this frame answers a pull of ours.
    bool noteFrameProgress(NodeNum peer, const uint8_t *root, bool listing, size_t payloadBytes);
    NodeNum probePeerFor(const uint8_t *root, pinsketch::Element id) const;
    // A source served an object we cannot take: strike only the ID that object names, not the request.
    void strikeObject(NodeNum peer, const uint8_t *root, pinsketch::Element id);
    // An object was filed: close its probe or hole, then complete any request it filled.
    void noteObjectStored(const uint8_t *root, NodeNum from, pinsketch::Element id, bool isNew, NodeNum probePeer);
    // The source answered a listing request with "too large": release it without a lost-frame charge.
    bool releaseListing(const uint8_t *root, NodeNum peer);
    // The source says it does not hold these IDs: drop them from the request and strike it per ID.
    bool noteNotHeld(const uint8_t *root, NodeNum peer, const std::vector<pinsketch::Element> &ids);

  private:
    // One request in flight: a listing or up to a frame of item IDs, failed when its progress
    // deadline passes with no frame from that peer for it.
    struct PullRequest {
        uint8_t root[SFPP_HASH_SIZE] = {0};
        NodeNum peer = 0;
        bool listing = false;
        std::vector<pinsketch::Element> ids; // item IDs still awaited
        uint32_t asked = 0;                  // item IDs the request named
        uint32_t fromPeer = 0;               // of those, filled by objects the asked peer sent
        uint32_t notFromPeer = 0;            // of those, not delivered by the asked peer
        uint32_t deadlineMs = 0;
        uint32_t recovered = 0;
        uint32_t rx = 0;
        uint32_t rxBytes = 0;
        std::deque<uint32_t> rxMs; // frames received in the last serve window, oldest first
    };
    // Listing pages from one lister, assembled whether they answer us or another archive.
    struct ListingAssembly {
        uint8_t root[SFPP_HASH_SIZE] = {0};
        NodeNum peer = 0;
        uint8_t total = 0;
        uint8_t seenCount = 0;
        bool seen[255] = {};
        std::vector<pinsketch::Element> ids;
        std::vector<uint32_t> ages; // each ID's page's youngest age
        uint32_t heardMs = 0;
    };
    // Shared short IDs being probed for a hidden collision: when the last resolves and the
    // checksum still differs, the difference is quarantined.
    struct ProbeId {
        uint8_t root[SFPP_HASH_SIZE] = {0};
        NodeNum peer = 0;
        pinsketch::Element id = 0;
    };
    // Frames from a peer while our pull to it is active, in the last window.
    struct InboundReply {
        NodeNum from = 0;
        uint32_t atMs = 0;
    };

    void notePullProgress(PullRequest &pull, NodeNum peer, const uint8_t *root);
    PullRequest *pullFrom(const uint8_t *root, NodeNum peer, bool listing);
    void endPull(size_t index, const char *result);
    void releasePull(size_t index);
    void settlePullSend(SfppSendOutcome outcome);
    uint32_t pullDeadlineMs(uint32_t frames, NodeNum peer, const uint8_t *root) const;
    void noteInboundReply(NodeNum from);
    uint32_t replyWindowPauseMs(NodeNum peer, uint32_t nowMs) const;
    void finishProbeId(const uint8_t *root, NodeNum peer, pinsketch::Element id);
    bool ledgerDueNow() const;
    void sendDuePull();
    void settleQuarantinedHoles();
    void onListingComplete(const uint8_t *root, NodeNum peer, std::vector<pinsketch::Element> &listed,
                           const std::vector<uint32_t> &ages, bool answeredUs);

    SfppStore &store_;
    sfppledger::HoleLedger &ledger_;
    sfpplink::PeerLinks &peerLinks_;
    SendFn send_;
    const SfppClock &clock_;
    Host host_;

    std::vector<PullRequest> pulls_;
    std::deque<InboundReply> recentReplyFrames;
    std::vector<ListingAssembly> listings_;
    std::vector<ProbeId> probes_;
};

#endif // has include sqlite3
