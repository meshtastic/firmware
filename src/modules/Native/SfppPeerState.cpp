#if __has_include("sqlite3.h")

#include "SfppPeerState.h"
#include "SfppInternal.h"

#include <algorithm>
#include <cstring>

SfppPeerState::SfppPeerState(const SfppClock &clock) : clock_(clock) {}

EnumPeerScope &SfppPeerState::slotFor(NodeNum peer, const uint8_t *root, uint32_t nowMs)
{
    for (auto &entry : scopes_)
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
            entry.heardMs = nowMs;
            return entry;
        }
    if (scopes_.size() >= kEnumMaxPeerScopes) // the oldest peer/root pair is forgotten first
        scopes_.erase(scopes_.begin());
    EnumPeerScope entry = {};
    memcpy(entry.root, root, SFPP_HASH_SIZE);
    entry.peer = peer;
    entry.heardMs = nowMs;
    scopes_.push_back(entry);
    return scopes_.back();
}

SfppPeerState::AdvertUpdate SfppPeerState::noteAdvert(NodeNum peer, const uint8_t *root, const sfppsr::AdvertScope &scope,
                                                      const sfppsr::Advert &advert, uint32_t nowMs)
{
    EnumPeerScope &entry = slotFor(peer, root, nowMs);
    entry.scope = scope;
    AdvertUpdate update;
    update.summaryChanged = entry.summaryKnown && (entry.advertCount != advert.count || entry.advertChecksum != advert.checksum);
    entry.advertCount = advert.count;
    entry.advertChecksum = advert.checksum;
    entry.advertSketch = advert.sketch;
    entry.summaryKnown = true;
    entry.signatureOverhead = advert.signatureOverhead;
    return update;
}

void SfppPeerState::noteAdvertShift(NodeNum peer, const uint8_t *root, int shift)
{
    for (auto &entry : scopes_)
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
            entry.advertShift = shift;
            return;
        }
}

const EnumPeerScope *SfppPeerState::scopeFor(NodeNum peer, const uint8_t *root) const
{
    for (const auto &entry : scopes_)
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0)
            return &entry;
    return nullptr;
}

const EnumPeerScope *SfppPeerState::knownSummary(NodeNum peer, const uint8_t *root) const
{
    for (const auto &entry : scopes_)
        if (entry.peer == peer && entry.summaryKnown && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0)
            return &entry;
    return nullptr;
}

uint32_t SfppPeerState::signatureOverhead(NodeNum peer) const
{
    for (const auto &entry : scopes_)
        if (entry.peer == peer)
            return entry.signatureOverhead;
    return UINT32_MAX; // no declaration cached: not a 0-declaring peer
}

uint32_t SfppPeerState::peerWindowS(NodeNum peer, const uint8_t *root) const
{
    const EnumPeerScope *entry = scopeFor(peer, root);
    return entry ? peerWindowSeconds(entry->scope) : configuredWindowHours() * 60 * 60;
}

uint32_t SfppPeerState::drainMs(NodeNum peer, const uint8_t *root, uint32_t ownDrainMs) const
{
    uint32_t drainMs = ownDrainMs;
    for (const auto &entry : scopes_)
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0)
            drainMs = std::max(drainMs, sfppsr::pacingCodeToDrainMs(entry.scope.pacingCode));
    return drainMs;
}

SharedWindow SfppPeerState::sharedWindow(NodeNum peer, const uint8_t *root, uint32_t ownWindowS, uint32_t marginS) const
{
    const AgeWindow window = windowAges(clock_, std::min(ownWindowS, peerWindowS(peer, root)), marginS);
    return {window.windowS, window.marginS};
}

void SfppPeerState::noteDifference(NodeNum peer, const uint8_t *root, uint32_t difference)
{
    for (auto &entry : scopes_)
        if (entry.peer == peer && memcmp(entry.root, root, SFPP_HASH_SIZE) == 0) {
            entry.lastDifference = difference;
            return;
        }
}

uint32_t SfppPeerState::difference(NodeNum peer, const uint8_t *root) const
{
    const EnumPeerScope *entry = scopeFor(peer, root);
    return entry ? entry->lastDifference : 0;
}

void SfppPeerState::noteLink(NodeNum peer, sfppledger::HoleLedger &ledger)
{
    const sfpplink::PeerLink *link = links_.find(peer);
    const uint16_t samples = link == nullptr ? 0 : (uint16_t)(link->inboundSamples + link->roundTripSamples);
    ledger.setPeerLoss(peer, links_.lossPercent(peer), links_.rated(peer), samples);
}

#ifdef PIO_UNIT_TESTING
void SfppPeerState::testRememberScope(NodeNum peer, const uint8_t *root, const sfppsr::AdvertScope &scope, uint32_t nowMs)
{
    slotFor(peer, root, nowMs).scope = scope;
}
#endif

#endif // has include sqlite3
