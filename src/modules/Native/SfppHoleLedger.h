#pragma once
// The hole ledger: one entry per object this archive knows it is missing, and the only thing that
// schedules requests for them. Adverts and listings add holes and sources; they never send.
#include "SfppLedgerStore.h"
#include "sfpp/PinSketch.h"

#include <cstdint>
#include <deque>
#include <vector>

namespace sfppledger
{

struct SourceTry {
    uint32_t peer = 0;
    uint16_t attempts = 0;
    bool struck = false;
};

struct Hole {
    uint8_t root[SFPP_HASH_SIZE] = {0};
    pinsketch::Element id = 0;
    uint32_t firstSeenMs = 0;
    uint32_t ageAtSeenS = 0; // the object's age when first learned, 0 when unknown
    std::vector<SourceTry> sources;
    uint16_t attempts = 0;
    uint32_t nextRetryMs = 0;
    HoleState state = HoleState::Open;
    uint32_t inFlightPeer = 0;
    bool revived = false;          // a quarantined hole reopens for a new source once
    bool revivedOnSummary = false; // a listing hole reopens once for a changed peer summary
};

// The request the ledger wants sent now.
struct DueRequest {
    uint8_t root[SFPP_HASH_SIZE] = {0};
    pinsketch::Element id = 0;
    uint32_t peer = 0;
    uint32_t ageS = 0;
};

class HoleLedger
{
  public:
    static constexpr size_t kDefaultCapacity = 256;
    static constexpr uint32_t kBaseBackoffMs = 30 * 1000;
    static constexpr uint32_t kMaxBackoffMs = 2 * 60 * 60 * 1000;
    // Requests one peer may be sent per window, halved for each recent strike against it.
    static constexpr uint8_t kPeerRequestsPerWindow = 12;
    static constexpr uint32_t kPeerWindowMs = 10 * 60 * 1000;
    static constexpr uint32_t kStrikeDecayMs = 60 * 60 * 1000;
    // Two strikes demote, so one bad object does not drop a whole peer below every measured source.
    static constexpr uint16_t kDemoteStrikes = 2;
    // Unanswered requests after which the only source of a hole is struck and the hole quarantined.
    static constexpr uint16_t kSoleSourceAttempts = 4;
    static constexpr size_t kMaxSourcesPerHole = 8;

    explicit HoleLedger(size_t capacity = kDefaultCapacity, uint32_t baseBackoffMs = kBaseBackoffMs,
                        uint32_t maxBackoffMs = kMaxBackoffMs, LedgerStore *store = nullptr)
        : capacity_(capacity), baseBackoffMs_(baseBackoffMs), maxBackoffMs_(maxBackoffMs), store_(store)
    {
    }

    // Attaches the archive store and restores the holes it saved; a null store stays in memory.
    void attachStore(LedgerStore *store);

#ifdef PIO_UNIT_TESTING
    // Attaches a store without enabling persistence, so a test can prove the hooks stay inert.
    void testAttachStore(LedgerStore *store)
    {
        store_ = store;
        persistent_ = false;
    }
#endif

    // Short ID 0 is not a representable short ID; a hole with it stands for a whole listing.
    static constexpr pinsketch::Element kListingId = 0;

    // Records a missing object or a new source for it, first due after delayMs; never resets a backoff.
    // A new source reopens a quarantined hole once. False when full of holes that cannot be evicted.
    bool noteHole(const uint8_t *root, pinsketch::Element id, uint32_t source, uint32_t ageS, uint32_t nowMs,
                  uint32_t delayMs = 0);

    // The oldest due open hole and the source to ask (fewest attempts first); the hole goes in flight.
    bool nextDue(uint32_t nowMs, DueRequest &out);

    // The oldest due open object hole under this root that can be asked of this peer; it goes in
    // flight to that peer. Groups a source's due holes into one request.
    bool nextDueFrom(uint32_t nowMs, const uint8_t *root, uint32_t peer, DueRequest &out);

    // When the next open hole falls due with a source inside its request budget, or false when none is open.
    bool nextDueAt(uint32_t &atMs, uint32_t nowMs) const;

    // A request went on air to this peer: it spends one of the peer's window budget.
    void chargePeer(uint32_t peer, uint32_t nowMs);
    // Requests this peer may still be sent in the current window.
    uint8_t peerBudgetLeft(uint32_t peer, uint32_t nowMs) const;

    // The peer's measured loss: sources are asked lowest loss first (an unrated peer counts as 50%),
    // and a failed request backs off longer from a lossier peer, up to twice as long.
    void setPeerLoss(uint32_t peer, uint8_t lossPercent, bool rated, uint16_t samples = 0);
    // A successful exchange: the peer is serving again and leaves the demoted rank.
    void notePeerServed(uint32_t peer);
    // True while the peer's decayed strike count keeps it below every measured source.
    bool isDemoted(uint32_t peer, uint32_t nowMs) const;
    bool anyInFlight() const;
    // True when this peer is a source of an open or in-flight hole under this root.
    bool hasHolesFrom(const uint8_t *root, uint32_t peer) const;

    // The request never went out: the hole is due again and the attempt is not counted.
    void release(const uint8_t *root, pinsketch::Element id);

    // The object arrived: the hole is closed.
    void filled(const uint8_t *root, pinsketch::Element id);
    // Drops every hole and its sources, in memory and in the ledger store.
    void forgetAll();

    // The request can never be answered: forget the hole instead of treating it as arrived.
    void forget(const uint8_t *root, pinsketch::Element id);

    // The in-flight request made no progress by its deadline: back off, keep the hole. A source that
    // failed twice is struck while another source remains; a sole source after kSoleSourceAttempts.
    void failed(const uint8_t *root, pinsketch::Element id, uint32_t nowMs);

    // The source will not serve this ID (silent past its attempts, says it lacks it, or served a hash
    // mismatch). When every source is struck the hole is quarantined.
    void strike(const uint8_t *root, pinsketch::Element id, uint32_t peer, uint32_t nowMs);

    // The source said it does not hold this ID: strike it for this hole only, not against the peer.
    void notHeld(const uint8_t *root, pinsketch::Element id, uint32_t peer, uint32_t nowMs);

    // A quarantined hole counts as matched when summaries are compared.
    bool quarantined(const uint8_t *root, pinsketch::Element id) const;

    // Every quarantined object hole, so the store can settle the ones that are its only difference.
    // A listing hole has no ID to settle.
    void collectQuarantined(uint32_t nowMs, std::vector<DueRequest> &out) const;

    // The peers that offered this hole; the store settles against one whose summary proves it.
    void sourcesFor(const uint8_t *root, pinsketch::Element id, std::vector<uint32_t> &out) const;

    // Reopens a quarantined listing hole once when its peer advertises a different summary.
    bool reviveQuarantinedOnSummary(const uint8_t *root, pinsketch::Element id, uint32_t nowMs);

    // Drops holes whose object has aged past the window; there is no attempt limit.
    void expire(uint32_t nowMs, uint32_t windowS);

    const Hole *find(const uint8_t *root, pinsketch::Element id) const;
    size_t size() const { return holes_.size(); }

  private:
    Hole *findMutable(const uint8_t *root, pinsketch::Element id);
    uint32_t backoffMs(uint16_t attempts) const;
    uint32_t ageS(const Hole &hole, uint32_t nowMs) const;
    bool evictOne(uint32_t nowMs);
    void sendTo(Hole &hole, SourceTry &source, DueRequest &out);
    void strikeSource(const uint8_t *root, pinsketch::Element id, uint32_t peer, uint32_t nowMs, bool againstPeer);
    // Persistence hooks; both are inert while no store is attached or persistence is off.
    void persistHole(const Hole &hole);
    void dropStoredHole(const Hole &hole);
    void loadStoredHoles();
    LedgerHoleRecord toRecord(const Hole &hole) const;

    struct PeerRecord {
        uint32_t peer = 0;
        uint16_t strikes = 0;
        uint32_t lastStrikeMs = 0;
        uint32_t windowStartMs = 0;
        bool windowSet = false;
        uint8_t used = 0;
        uint8_t lossPercent = 0;
        bool rated = false;
        uint16_t samples = 0;
        bool demoted = false; // stopped serving: ranked below every measured peer until it serves again
    };
    PeerRecord *peerRecord(uint32_t peer);
    const PeerRecord *findPeer(uint32_t peer) const;
    uint32_t decayedStrikes(const PeerRecord &record, uint32_t nowMs) const;
    void notePeerStrike(uint32_t peer, uint32_t nowMs);
    // When this peer's budget next has room: nowMs when it has some now.
    uint32_t peerReadyAt(uint32_t peer, uint32_t nowMs) const;
    // A peer's rank: demoted peers sort below every measured loss, then the measured loss, and a
    // peer with no rating counts as middling. Samples break a loss tie in favour of the better-measured peer.
    uint8_t rankedLoss(uint32_t peer, uint32_t nowMs) const;
    uint16_t rankedSamples(uint32_t peer) const;
    std::vector<PeerRecord> peers_;

    LedgerStore *store_ = nullptr;
    bool persistent_ = false;
    size_t capacity_;
    uint32_t baseBackoffMs_;
    uint32_t maxBackoffMs_;
    std::deque<Hole> holes_;
};

} // namespace sfppledger
