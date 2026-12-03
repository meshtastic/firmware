#pragma once
// Test-only fixture for SF++: the probe that is the only path to the module's components, and the
// harness the test suites reach it through.

#include "modules/Native/SfppInternal.h"
#include "modules/Native/StoreForwardPlusPlus.h"

#include <cstdint>
#include <vector>

#if ARCH_PORTDUINO && !ARCH_PORTDUINO_WASM && !MESHTASTIC_EXCLUDE_SFPP && defined(PIO_UNIT_TESTING)

// The only path into the module's private components. Production declares it a friend under
// PIO_UNIT_TESTING; no production code can construct or call it.
struct SfppTestProbe {
  public:
    explicit SfppTestProbe(StoreForwardPlusPlusModule &module) : module_(module) {}

    SfppStore &store() { return module_.store_; }
    const SfppStore &store() const { return module_.store_; }

    uint32_t channelTexts(uint8_t hash) const { return module_.channelTexts[hash]; }
    uint32_t opaquePackets(uint8_t hash) const { return module_.opaquePackets[hash]; }
    uint32_t sketchSkips() const { return module_.enumSketchSkips; }

    sfppledger::HoleLedger &ledger() { return module_.ledger_; }
    const sfppledger::HoleLedger &ledger() const { return module_.ledger_; }
    SfppPuller &puller() { return module_.puller_; }

    const sfpplink::PeerLinks &peerLinks() const { return module_.peerState_.links(); }

    size_t pullsInFlight() const { return module_.puller_.pullCount(); }
    uint32_t pullDeadline(size_t index) const { return module_.puller_.pullDeadline(index); }

    size_t advertSeqRecords() const { return module_.advertSeqs_.size(); }
    uint32_t advertSeqWarns() const { return module_.advertSeqWarns_; }
    uint32_t advertReplaysDropped() const { return module_.advertReplaysDropped_; }

    using QueuedFrame = SfppServer::QueuedFrame;
    std::vector<QueuedFrame> queuedFrames() const { return module_.server_.queuedFrames(); }
    size_t queueLength(NodeNum requester) const { return module_.server_.queueLength(requester); }
    size_t serveOnceCount() const { return module_.server_.serveOnceCount(); }
    size_t requesterShareCount() const { return module_.server_.requesterShareCount(); }
    size_t peerScopeCount() const { return module_.peerState_.scopeCount(); }
    size_t serveWindowUsed() const { return module_.server_.windowUsed(); }
    uint32_t perRequesterIntervalMs() const { return module_.server_.declaredIntervalMs(); }
    size_t requesterSlots() const { return module_.server_.slotCount(); }

    uint32_t peerSignatureOverhead(NodeNum peer) const { return module_.peerState_.signatureOverhead(peer); }
    uint32_t peerWindowS(NodeNum peer, const uint8_t *root) const
    {
        const EnumPeerScope *entry = module_.peerState_.scopeFor(peer, root);
        return entry ? peerWindowSeconds(entry->scope) : UINT32_MAX;
    }
    uint32_t peerDrainMs(NodeNum peer, const uint8_t *root) const
    {
        return module_.peerState_.drainMs(peer, root, enumDrainIntervalMs());
    }
    uint32_t peerDifference(NodeNum peer, const uint8_t *root) const { return module_.peerState_.difference(peer, root); }
    void peerSharedWindow(NodeNum peer, const uint8_t *root, uint32_t &windowS, uint32_t &marginS) const
    {
        const SharedWindow window = module_.peerState_.sharedWindow(peer, root, configuredWindowHours() * 60 * 60, kTimeMarginS);
        windowS = window.windowS;
        marginS = window.marginS;
    }
    void rememberPeerScope(NodeNum peer, const uint8_t *root, const sfppsr::AdvertScope &scope)
    {
        module_.peerState_.testRememberScope(peer, root, scope, module_.clock_.monoNowMs());
    }
    void notePeerDifference(NodeNum peer, const uint8_t *root, uint32_t difference)
    {
        module_.peerState_.noteDifference(peer, root, difference);
    }

    uint32_t heldUndispensableCount() const { return module_.heldUndispensableCount; }
    uint32_t verifiedHoleCount() const { return module_.verifiedHoleCount; }
    uint32_t serveWithheldCount() const { return module_.serveWithheldCount; }
    bool advertAnswerPending() const { return module_.scheduler_.advertAnswerPending(); }
    void advertNow() { module_.scheduler_.forceAdvertNow(); }
    void refusePulls(uint32_t n) { module_.testPullRefusals_ = n; }
    SfppClock &clock() { return module_.clock_; }

  private:
    StoreForwardPlusPlusModule &module_;
};

inline SfppTestProbe sfppProbe(StoreForwardPlusPlusModule &module)
{
    return SfppTestProbe(module);
}

// The test-facing harness. Tests never reach a component except through here.
class SfppHarness
{
  public:
    explicit SfppHarness(StoreForwardPlusPlusModule &module) : probe_(module) {}

    SfppTestProbe &probe() { return probe_; }

    SfppStore &store() { return probe_.store(); }
    const SfppStore &store() const { return probe_.store(); }
    uint32_t channelTexts(uint8_t hash) const { return probe_.channelTexts(hash); }
    uint32_t opaquePackets(uint8_t hash) const { return probe_.opaquePackets(hash); }
    uint32_t sketchSkips() const { return probe_.sketchSkips(); }
    sfppledger::HoleLedger &ledger() { return probe_.ledger(); }
    const sfppledger::HoleLedger &ledger() const { return probe_.ledger(); }
    const sfpplink::PeerLinks &peerLinks() const { return probe_.peerLinks(); }
    size_t pullsInFlight() const { return probe_.pullsInFlight(); }
    uint32_t pullDeadline(size_t index) const { return probe_.pullDeadline(index); }
    size_t advertSeqRecords() const { return probe_.advertSeqRecords(); }
    uint32_t advertSeqWarns() const { return probe_.advertSeqWarns(); }
    uint32_t advertReplaysDropped() const { return probe_.advertReplaysDropped(); }
    std::vector<SfppTestProbe::QueuedFrame> queuedFrames() const { return probe_.queuedFrames(); }
    size_t queueLength(NodeNum requester) const { return probe_.queueLength(requester); }
    size_t serveOnceCount() const { return probe_.serveOnceCount(); }
    size_t requesterShareCount() const { return probe_.requesterShareCount(); }
    size_t peerScopeCount() const { return probe_.peerScopeCount(); }
    size_t serveWindowUsed() const { return probe_.serveWindowUsed(); }
    uint32_t perRequesterIntervalMs() const { return probe_.perRequesterIntervalMs(); }
    size_t requesterSlots() const { return probe_.requesterSlots(); }
    uint32_t peerSignatureOverhead(NodeNum peer) const { return probe_.peerSignatureOverhead(peer); }
    uint32_t peerWindowS(NodeNum peer, const uint8_t *root) const { return probe_.peerWindowS(peer, root); }
    uint32_t peerDrainMs(NodeNum peer, const uint8_t *root) const { return probe_.peerDrainMs(peer, root); }
    uint32_t peerDifference(NodeNum peer, const uint8_t *root) const { return probe_.peerDifference(peer, root); }
    void peerSharedWindow(NodeNum peer, const uint8_t *root, uint32_t &windowS, uint32_t &marginS) const
    {
        probe_.peerSharedWindow(peer, root, windowS, marginS);
    }
    void rememberPeerScope(NodeNum peer, const uint8_t *root, const sfppsr::AdvertScope &scope)
    {
        probe_.rememberPeerScope(peer, root, scope);
    }
    void notePeerDifference(NodeNum peer, const uint8_t *root, uint32_t difference)
    {
        probe_.notePeerDifference(peer, root, difference);
    }
    uint32_t heldUndispensableCount() const { return probe_.heldUndispensableCount(); }
    uint32_t verifiedHoleCount() const { return probe_.verifiedHoleCount(); }
    uint32_t serveWithheldCount() const { return probe_.serveWithheldCount(); }
    bool advertAnswerPending() const { return probe_.advertAnswerPending(); }
    void advertNow() { probe_.advertNow(); }
    void refusePulls(uint32_t n) { probe_.refusePulls(n); }

    SfppClock &clock() { return probe_.clock(); }

  private:
    SfppTestProbe probe_;
};

inline SfppHarness sfppHarness(StoreForwardPlusPlusModule &module)
{
    return SfppHarness(module);
}

#endif
