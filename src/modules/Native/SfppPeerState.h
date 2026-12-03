#pragma once
// One owner for what each peer declared about its store and for the measured health of the link to it.
#if __has_include("sqlite3.h")

#include "SfppClock.h"
#include "SfppHoleLedger.h"
#include "SfppPeerLink.h"
#include "mesh/MeshTypes.h"
#include "sfpp/PinSketch.h"
#include "sfpp/SfppHash.h"
#include "sfpp/SketchWire.h"

#include <cstdint>
#include <vector>

// What each peer last declared about its store: schema, retention, window, size and summary.
struct EnumPeerScope {
    uint8_t root[SFPP_HASH_SIZE] = {0};
    NodeNum peer = 0;
    sfppsr::AdvertScope scope;
    uint32_t heardMs = 0;
    uint32_t lastDifference = 0; // the last difference observed with this peer, 0 when unknown
    uint32_t advertCount = 0;    // the summary its last advert carried
    uint64_t advertChecksum = 0;
    pinsketch::Sketch advertSketch; // the set that summary describes, to verify a fold
    int advertShift = 0;            // the quantum shift that aligned the advert's window
    bool summaryKnown = false;
    uint32_t signatureOverhead = 0; // from its last advert: 0 accepts unsigned
};

// The age interval a peer and this archive both cover in a request.
struct SharedWindow {
    uint32_t windowS = 0;
    uint32_t marginS = 0;
};

class SfppPeerState
{
  public:
    // What an advert changed about the peer's cached summary.
    struct AdvertUpdate {
        bool summaryChanged = false;
    };

    explicit SfppPeerState(const SfppClock &clock);

    // Remembers an advert's scope and summary; the update says whether a known summary changed.
    AdvertUpdate noteAdvert(NodeNum peer, const uint8_t *root, const sfppsr::AdvertScope &scope, const sfppsr::Advert &advert,
                            uint32_t nowMs);
    // The quantum shift that aligned the peer's last advertised window.
    void noteAdvertShift(NodeNum peer, const uint8_t *root, int shift);

    const EnumPeerScope *scopeFor(NodeNum peer, const uint8_t *root) const;
    // Drop cached scopes keyed to a root that is no longer served.
    void forgetRoots() { scopes_.clear(); }                                     // root-specific
    const EnumPeerScope *knownSummary(NodeNum peer, const uint8_t *root) const; // summaryKnown
    uint32_t signatureOverhead(NodeNum peer) const;                             // root-blind, as before
    uint32_t peerWindowS(NodeNum peer, const uint8_t *root) const;
    uint32_t drainMs(NodeNum peer, const uint8_t *root, uint32_t ownDrainMs) const;
    SharedWindow sharedWindow(NodeNum peer, const uint8_t *root, uint32_t ownWindowS, uint32_t marginS) const;
    void noteDifference(NodeNum peer, const uint8_t *root, uint32_t difference);
    uint32_t difference(NodeNum peer, const uint8_t *root) const;
    sfpplink::PeerLinks &links() { return links_; }
    const sfpplink::PeerLinks &links() const { return links_; }
    // Hands the peer's measured loss to the ledger.
    void noteLink(NodeNum peer, sfppledger::HoleLedger &ledger);

#ifdef PIO_UNIT_TESTING
    // Inserts or updates a scope without an advert's summary, so a test can pin the cache.
    void testRememberScope(NodeNum peer, const uint8_t *root, const sfppsr::AdvertScope &scope, uint32_t nowMs);
    size_t scopeCount() const { return scopes_.size(); }
#endif

  private:
    EnumPeerScope &slotFor(NodeNum peer, const uint8_t *root, uint32_t nowMs);

    const SfppClock &clock_;
    std::vector<EnumPeerScope> scopes_;
    sfpplink::PeerLinks links_;
};

#endif // has include sqlite3
