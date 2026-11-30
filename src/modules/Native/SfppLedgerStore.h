#pragma once
// Persistence seam for the hole ledger: the record it saves and the interface a store implements.
// The ledger runs with no store attached; nothing is loaded or written until a store is given.
#include "sfpp/PinSketch.h"
#include "sfpp/SfppHash.h"

#include <cstdint>
#include <vector>

namespace sfppledger
{

enum class HoleState : uint8_t { Open, InFlight, Quarantined };

struct LedgerSourceRecord {
    uint32_t peer = 0;
    uint16_t attempts = 0;
    bool struck = false;
};

struct LedgerHoleRecord {
    uint8_t root[SFPP_HASH_SIZE] = {0};
    pinsketch::Element id = 0;
    uint32_t firstSeenMs = 0;
    uint32_t ageAtSeenS = 0;
    std::vector<LedgerSourceRecord> sources;
    uint16_t attempts = 0;
    uint32_t nextRetryMs = 0;
    HoleState state = HoleState::Open;
    uint32_t inFlightPeer = 0;
    bool revived = false;
    bool revivedOnSummary = false;
};

class LedgerStore
{
  public:
    virtual ~LedgerStore() = default;
    virtual bool loadHoles(std::vector<LedgerHoleRecord> &) = 0;
    virtual void saveHole(const LedgerHoleRecord &) = 0;
    virtual void dropHole(const uint8_t *root, pinsketch::Element id) = 0;
};

} // namespace sfppledger
