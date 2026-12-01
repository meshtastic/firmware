#pragma once

#include "PinSketch.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

/**
 * The set layer between stored objects and a PinSketch: what a node summarises, and what two nodes
 * compare.
 *
 * An object is identified by its 16-byte message hash. A sketch costs four bytes per
 * unit of capacity, so members are the 32-bit short ID instead - a truncated hash of that object
 * hash, computed identically by every node with no shared key, no negotiation and no session. That
 * is what lets one broadcast summary be compared by everyone who hears it.
 *
 * Truncation collides, so a short ID cannot carry correctness. Each object also contributes 64
 * domain-separated bits to the set's checksum, XOR-accumulated so ingest and retention are one
 * XOR rather than a pass over the set. Two sketches that cancel prove nothing on their own; two
 * checksums that match do. The checksum is not an extra: without it a colliding pair cancels inside
 * the sketch and the object is silently lost, and an unsalted 32-bit short ID can be ground out in
 * under a second. It also covers the honest case - PinSketch decodes an over-capacity difference to
 * a wrong set at a rate near 1/c!, which no re-encoding detects.
 */
namespace sfppsr
{

// The sketch member. Derived from the object hash, so it is stable across nodes and stored beside
// the object rather than recomputed.
pinsketch::Element shortId(const uint8_t *objectId, size_t len);

// The object's contribution to its set's checksum. Domain-separated from the short ID so that
// grinding a short-ID collision does not also produce a matching contribution.
uint64_t checksumContribution(const uint8_t *objectId, size_t len);

// A sketch at this capacity is 128 bytes, which leaves room for the advert envelope in one frame.
constexpr uint32_t kOneFrameSketchCapacity = 32;

// The first byte of the object hash. Only the test fixtures file rows by it; the store leaves its
// bucket column at 0.
uint32_t contentBucket(const uint8_t *objectId, size_t len);

/**
 * A set's summary: what an advert carries, and what a peer's advert is compared against.
 */
class SetSummary
{
  public:
    explicit SetSummary(size_t capacity = kOneFrameSketchCapacity) : members(capacity) {}

    // Ingest and retention. Both identifiers are derived here; the store keeps them so a reload
    // does not rehash.
    void add(const uint8_t *objectId, size_t len);
    void add(pinsketch::Element id, uint64_t contribution);

    uint32_t count() const { return objects; }
    uint64_t checksum() const { return checksumAccumulator; }
    const pinsketch::Sketch &sketch() const { return members; }

    // The symmetric difference against a peer's sketch of the same set; false past the capacity. A true
    // return proves nothing until the objects arrive and the checksums match.
    bool difference(const pinsketch::Sketch &peer, std::vector<pinsketch::Element> &out) const;

    void clear();

  private:
    pinsketch::Sketch members;
    uint64_t checksumAccumulator = 0;
    uint32_t objects = 0;
    std::unordered_map<pinsketch::Element, uint32_t> multiplicity;
};

} // namespace sfppsr
