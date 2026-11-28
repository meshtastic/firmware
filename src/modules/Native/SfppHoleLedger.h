#pragma once
// The hole ledger: one entry per object this archive knows it is missing, and the only thing that
// schedules requests for them. Adverts and listings add holes and sources; they never send.
#if __has_include("sqlite3.h") // SFPP_HASH_SIZE comes with the store
#include "PinSketch.h"
#include "SfppStore.h"

#include <cstdint>
#include <deque>
#include <vector>

namespace sfppledger
{

enum class HoleState : uint8_t { Open, InFlight, Quarantined };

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
    bool revived = false; // a quarantined hole reopens for a new source once
};

// The request the ledger wants sent now.
struct DueRequest {
    uint8_t root[SFPP_HASH_SIZE] = {0};
    pinsketch::Element id = 0;
    uint32_t peer = 0;
};

class HoleLedger
{
  public:
    static constexpr size_t kDefaultCapacity = 256;
    static constexpr uint32_t kBaseBackoffMs = 30 * 1000;
    static constexpr uint32_t kMaxBackoffMs = 2 * 60 * 60 * 1000;

    explicit HoleLedger(size_t capacity = kDefaultCapacity, uint32_t baseBackoffMs = kBaseBackoffMs,
                        uint32_t maxBackoffMs = kMaxBackoffMs)
        : capacity_(capacity), baseBackoffMs_(baseBackoffMs), maxBackoffMs_(maxBackoffMs)
    {
    }

    // Records a missing object, or adds a source to a known one. Never resets a backoff and never
    // schedules anything by itself. A new source reopens a quarantined hole once. False when the
    // ledger is full of holes that cannot be evicted.
    bool noteHole(const uint8_t *root, pinsketch::Element id, uint32_t source, uint32_t ageS, uint32_t nowMs);

    // The oldest due open hole and the source to ask (fewest attempts first); the hole goes in flight.
    bool nextDue(uint32_t nowMs, DueRequest &out);

    // The object arrived: the hole is closed.
    void filled(const uint8_t *root, pinsketch::Element id);

    // The in-flight request made no progress by its deadline: back off, keep the hole.
    void failed(const uint8_t *root, pinsketch::Element id, uint32_t nowMs);

    // The source will not serve this ID (silent past its attempts, says it lacks it, or served a hash
    // mismatch). When every source is struck the hole is quarantined.
    void strike(const uint8_t *root, pinsketch::Element id, uint32_t peer, uint32_t nowMs);

    // A quarantined hole counts as matched when summaries are compared.
    bool quarantined(const uint8_t *root, pinsketch::Element id) const;

    // Drops holes whose object has aged past the window; there is no attempt limit.
    void expire(uint32_t nowMs, uint32_t windowS);

    const Hole *find(const uint8_t *root, pinsketch::Element id) const;
    size_t size() const { return holes_.size(); }

  private:
    Hole *findMutable(const uint8_t *root, pinsketch::Element id);
    uint32_t backoffMs(uint16_t attempts) const;
    uint32_t ageS(const Hole &hole, uint32_t nowMs) const;
    bool evictOne(uint32_t nowMs);

    size_t capacity_;
    uint32_t baseBackoffMs_;
    uint32_t maxBackoffMs_;
    std::deque<Hole> holes_;
};

} // namespace sfppledger

#endif
