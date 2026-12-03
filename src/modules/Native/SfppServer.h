#pragma once
// The serve side: the admission table, per-requester queues, the one rolling send budget, the
// serve-once record and the round-robin drain.
#if __has_include("sqlite3.h")

#include "SfppClock.h"
#include "mesh/MeshTypes.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include "mesh/generated/meshtastic/portnums.pb.h"
#include "mesh/generated/meshtastic/storeforward.pb.h"
#include "sfpp/PinSketch.h"
#include "sfpp/SfppHash.h"
#include "sfpp/SketchWire.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <vector>

// Every SF++ send spends one rolling archive budget. A lane reserves a share of the window so a
// serve backlog cannot starve control traffic; a client lane and a text-first rule extend this shape.
enum class SfppSendLane : uint8_t { Advert = 0, Reply = 1, Request = 2, Count = 3 };

// Sent went on air; Dropped never will; Refused may go later.
enum class SfppSendOutcome : uint8_t { Sent, Dropped, Refused };

// One-pacer budget, shared by every serving path: 30 frames in any rolling 10 min. A requester
// models it too, so a reply larger than the budget pauses rather than stalls.
static constexpr uint32_t kServeWindowMs = 10 * 60 * 1000;
static constexpr uint8_t kServeWindowFrames = 30;
// Adverts keep a reserved 10 frames of the window: replies and requests may spend only the rest,
// so a serve backlog cannot starve control traffic.
static constexpr uint8_t kAdvertLaneFrames = 10;
static constexpr uint8_t kServeReplyFrames = kServeWindowFrames - kAdvertLaneFrames;
static constexpr uint8_t kSfppLaneCaps[(size_t)SfppSendLane::Count] = {kAdvertLaneFrames, kServeReplyFrames, kServeReplyFrames};
// Per-requester fair-share records kept for the window, enough for every slot plus retries.
static constexpr size_t kRequesterSharesMax = 64;

class SfppServer
{
  public:
    using SendFn = std::function<SfppSendOutcome(const meshtastic_StoreForwardPlusPlus &, NodeNum, const char *,
                                                 const sfppsr::Scope &, size_t, meshtastic_PortNum, SfppSendLane)>;
    // Whether the whole reply fitted the per-requester queue: a truncated listing must be signalled,
    // not silently cut, and a refusal for a full table is not a size problem.
    enum class QueueResult : uint8_t { Queued, Truncated, Refused };
    // Serve-once: an object or a window listing served or queued to one requester is not sent to
    // another inside the cooldown; the first serve was overheard and filed by its neighbours.
    enum class ServeMark : uint8_t { Served, Refused, Retried };

    SfppServer(const SfppClock &clock, SendFn send);

    QueueResult queue(const std::vector<meshtastic_StoreForwardPlusPlus> &frames, NodeNum requester, NodeNum dest,
                      const sfppsr::Scope &scope, const char *type, pinsketch::Element id, meshtastic_PortNum port,
                      uint32_t windowS, SfppSendLane lane);
    void noteActivity(NodeNum to);
    // Drops every queued frame, requester share and serve-once record; keeps the archive-wide
    // serve window budget. Used when the served root changes.
    void forgetAll();
    bool hasQueued(NodeNum to, pinsketch::Element id) const;
    bool hasListing(NodeNum to, const uint8_t *root, uint32_t windowS) const;
    bool anyPending() const;
    bool budgetAvailable(SfppSendLane lane);
    bool consume(SfppSendLane lane);
    bool servedToAnother(const uint8_t *root, pinsketch::Element id, uint32_t windowS, NodeNum requester, uint32_t cooldownS);
    void noteServed(const uint8_t *root, pinsketch::Element id, uint32_t windowS, NodeNum requester,
                    ServeMark mark = ServeMark::Served);
    bool drainOne(uint32_t nowMs);
    uint32_t declaredIntervalMs() const;
    bool pacerFree(uint32_t nowMs) const;
    void notePacerUsed(uint32_t nowMs);

#ifdef PIO_UNIT_TESTING
    struct QueuedFrame {
        NodeNum requester;
        NodeNum to;
        std::string type;
        pinsketch::Element id;
        meshtastic_PortNum port;
        SfppSendLane lane;
        uint32_t windowS;
    };
    std::vector<QueuedFrame> queuedFrames() const;
    size_t queueLength(NodeNum requester) const;
    size_t slotCount() const { return txQueues_.size(); }
    size_t windowUsed() const { return serveWindowSends_.size(); }
    size_t serveOnceCount() const { return recentServes_.size(); }
    size_t requesterShareCount() const { return requesterShares_.size(); }
#endif

  private:
    // Item frames are queued per requester and drained round-robin, so a 32-object request cannot
    // overflow the radio's 16-entry TX queue and one requester cannot starve another.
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
    struct RecentServe {
        uint8_t root[SFPP_HASH_SIZE];
        pinsketch::Element id; // the short ID, or 0 for a listing
        uint32_t windowS;      // the listed window, or 0 for an object
        NodeNum to;
        uint32_t atMs;
        ServeMark mark;
    };
    // Rolling 10 min of every SF++ send, by lane: the one archive-wide transmission budget.
    struct ServeSpend {
        uint32_t atMs;
        SfppSendLane lane;
    };

    bool admitRequester(NodeNum peer, uint32_t nowMs);
    RequesterShare &shareFor(NodeNum to, uint32_t nowMs);

    const SfppClock &clock_;
    SendFn send_;

    std::vector<EnumRequester> txQueues_;
    std::deque<EnumAdmission> admissions_;
    std::deque<RequesterShare> requesterShares_;
    std::deque<RecentServe> recentServes_;
    std::deque<ServeSpend> serveWindowSends_;
    size_t queueCursor_ = 0;
    uint32_t lastDrainMs_ = 0;
};

#endif // has include sqlite3
