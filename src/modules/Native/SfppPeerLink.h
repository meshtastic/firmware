#pragma once
// Measured link quality to each peer archive: inbound loss from advert spacing, round-trip loss from
// how much of each request arrived. Decaying averages; a peer is rated only after enough samples.
#include <cstdint>
#include <vector>

namespace sfpplink
{

constexpr uint8_t kGapHistory = 7; // advert gaps kept per peer for its cadence

struct PeerLink {
    uint32_t peer = 0;
    bool heard = false;
    uint32_t lastAdvertMs = 0;
    uint32_t baseIntervalMs = 0;       // the peer's cadence: the median of its recent advert gaps, 0 until known
    uint32_t gapsMs[kGapHistory] = {}; // the last gaps of at least kMinGapMs, oldest overwritten first
    uint8_t gapCount = 0;
    uint8_t gapNext = 0;
    float inboundLoss = 0;
    float roundTripLoss = 0;
    uint16_t inboundSamples = 0;
    uint16_t roundTripSamples = 0;
};

class PeerLinks
{
  public:
    static constexpr uint16_t kRatedSamples = 3; // a peer heard twice is not rated
    static constexpr float kMinWeight = 1.0f / 8;
    static constexpr size_t kMaxPeers = 32;
    // A shorter gap is an extra advert (an answer or a retry), not the peer's cadence.
    static constexpr uint32_t kMinGapMs = 60 * 1000;
    // Gaps needed before misses are counted.
    static constexpr uint8_t kMinGaps = 3;
    // Misses counted for one gap at most: a peer that was away is not branded lossy for good.
    static constexpr uint32_t kMaxMissesPerGap = 8;

    // An advert from this peer: once its cadence is known, a gap of n cadences counts n - 1 missed adverts.
    void noteAdvert(uint32_t peer, uint32_t nowMs);
    // A request to this peer ended: `expected` items or pages asked for, `arrived` of them came.
    void noteExchange(uint32_t peer, uint32_t expected, uint32_t arrived);

    // The worse of the two losses, as a percentage; rated once either has enough samples.
    uint8_t lossPercent(uint32_t peer) const;
    bool rated(uint32_t peer) const;
    const PeerLink *find(uint32_t peer) const;

  private:
    PeerLink *entry(uint32_t peer);
    static void fold(float &average, uint16_t &samples, float sample, uint32_t weight);
    static uint32_t medianGap(const PeerLink &link);
    std::vector<PeerLink> links_;
};

} // namespace sfpplink
