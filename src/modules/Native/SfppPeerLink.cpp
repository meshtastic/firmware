#include "SfppPeerLink.h"

#include <algorithm>

namespace sfpplink
{

PeerLink *PeerLinks::entry(uint32_t peer)
{
    for (auto &link : links_)
        if (link.peer == peer)
            return &link;
    if (links_.size() >= kMaxPeers) // forget the peer heard from longest ago
        links_.erase(std::min_element(links_.begin(), links_.end(),
                                      [](const PeerLink &a, const PeerLink &b) { return a.lastAdvertMs < b.lastAdvertMs; }));
    PeerLink fresh;
    fresh.peer = peer;
    links_.push_back(fresh);
    return &links_.back();
}

const PeerLink *PeerLinks::find(uint32_t peer) const
{
    for (const auto &link : links_)
        if (link.peer == peer)
            return &link;
    return nullptr;
}

// A running mean until there are eight samples, then each new one moves the average by an eighth.
void PeerLinks::fold(float &average, uint16_t &samples, float sample, uint32_t weight)
{
    for (uint32_t i = 0; i < weight; i++) {
        if (samples < 0xFFFF)
            samples++;
        const float w = std::max(kMinWeight, 1.0f / samples);
        average += (sample - average) * w;
    }
}

// The median survives one odd gap and loss below a half, and follows a peer that changes its cadence.
uint32_t PeerLinks::medianGap(const PeerLink &link)
{
    uint32_t sorted[kGapHistory];
    std::copy(link.gapsMs, link.gapsMs + link.gapCount, sorted);
    std::sort(sorted, sorted + link.gapCount);
    return sorted[link.gapCount / 2];
}

void PeerLinks::noteAdvert(uint32_t peer, uint32_t nowMs)
{
    PeerLink *link = entry(peer);
    if (link->heard) {
        const uint32_t gap = nowMs - link->lastAdvertMs;
        if (gap >= kMinGapMs) {
            link->gapsMs[link->gapNext] = gap;
            link->gapNext = (link->gapNext + 1) % kGapHistory;
            if (link->gapCount < kGapHistory)
                link->gapCount++;
            link->baseIntervalMs = link->gapCount >= kMinGaps ? medianGap(*link) : 0;
        }
        if (link->baseIntervalMs > 0 && gap >= kMinGapMs) { // an extra advert is no sample either way
            const uint32_t intervals = std::min<uint32_t>(
                kMaxMissesPerGap + 1, std::max<uint32_t>(1, (gap + link->baseIntervalMs / 2) / link->baseIntervalMs));
            fold(link->inboundLoss, link->inboundSamples, 0.0f, 1);             // the advert that arrived
            fold(link->inboundLoss, link->inboundSamples, 1.0f, intervals - 1); // the ones that did not
        }
    }
    link->heard = true;
    link->lastAdvertMs = nowMs;
}

void PeerLinks::noteExchange(uint32_t peer, uint32_t expected, uint32_t arrived)
{
    if (expected == 0)
        return;
    PeerLink *link = entry(peer);
    const float sample = 1.0f - (float)std::min(arrived, expected) / (float)expected;
    fold(link->roundTripLoss, link->roundTripSamples, sample, 1);
}

bool PeerLinks::rated(uint32_t peer) const
{
    const PeerLink *link = find(peer);
    return link != nullptr && (link->inboundSamples >= kRatedSamples || link->roundTripSamples >= kRatedSamples);
}

uint8_t PeerLinks::lossPercent(uint32_t peer) const
{
    const PeerLink *link = find(peer);
    if (link == nullptr)
        return 0;
    float loss = 0;
    if (link->inboundSamples >= kRatedSamples)
        loss = std::max(loss, link->inboundLoss);
    if (link->roundTripSamples >= kRatedSamples)
        loss = std::max(loss, link->roundTripLoss);
    return (uint8_t)std::min(100.0f, loss * 100.0f + 0.5f);
}

} // namespace sfpplink
