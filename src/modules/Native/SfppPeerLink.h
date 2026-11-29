#pragma once
// Measured link quality to each peer archive: inbound loss from advert spacing, round-trip loss from
// how much of each request arrived. Decaying averages; a peer is rated only after enough samples.
#include <cstdint>
#include <vector>

namespace sfpplink
{

struct PeerLink {
    uint32_t peer = 0;
    bool heard = false;
    uint32_t lastAdvertMs = 0;
    uint32_t baseIntervalMs = 0; // the shortest advert spacing seen: the peer's own cadence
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

    // An advert from this peer: a gap of n base intervals counts n - 1 missed adverts.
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
    std::vector<PeerLink> links_;
};

} // namespace sfpplink
