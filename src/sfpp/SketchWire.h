#pragma once

#include "SfppWireLimits.h"
#include "SketchIndex.h"
#include "mesh/generated/meshtastic/mesh.pb.h"

#include <cstddef>
#include <cstdint>
#include <vector>

/**
 * The set-reconciliation message types, on and off the wire.
 *
 * These share one protobuf with the item protocol. An advert's sketch rides in message. Neither the
 * root nor the bucket is sent: a receiver takes the root from the channel the frame was decoded on,
 * and a message carrying either field is refused. Each pairing is the same quantity named differently rather than
 * a borrowed slot, but the overloading has to be policed in both directions - a set-reconciliation message must not populate the
 * item's hash fields, and an item message must not carry these. Otherwise one packet can be read two ways by two handlers.
 *
 * Every parse here is a rejection point, not a convenience. A malformed sketch, a short ID of zero
 * or a fragment index past its total all produce a confident wrong answer downstream rather than an
 * error, so they are refused at the boundary.
 */
namespace sfppsr
{

// The derivation of hash, short-ID width, checksum domain and content class. A receiver discards a
// version it does not implement; zero is invalid, not a default.
constexpr uint32_t kDerivationVersion = 4; // 2: no bucket on the wire; 3: no root; 4: per content class

// The largest sketch an advert may carry on the wire; a parse accepts up to this.
constexpr size_t kMaxSketchCapacity = 48;
constexpr size_t kMaxSketchBytes = 4 * kMaxSketchCapacity;

// The largest capacity this node sends: its advert, every optional field at its widest, still fits
// the signed frame body, so a Strict peer can verify it.
size_t maxAdvertCapacity(size_t bodyMax = sfppwire::kMaxFrameBodyBytes);

// The advert's own schema version, packed into the scope's low three bits. Zero is not a version.
constexpr uint8_t kAdvertSchemaVersion = 3; // 2: no root on the wire; 3: wider store size, pacing class

// What an archive declares about its store: the schema it speaks, how long it retains, how much of
// that retention the advert covers, and how many objects it holds.
struct AdvertScope {
    uint8_t version = kAdvertSchemaVersion;
    uint8_t retentionHours = 0;
    uint8_t windowEighths = 0;
    uint32_t storeSize = 0;
    uint8_t pacingCode = 0; // 0 unknown; c >= 1: one frame per 1000 ms << c to a requester, 7 = 128 s or slower
};

// One 23-bit varint: bits 0-2 version, 3-9 retention hours, 10-12 window in eighths of the retention
// (0 = all), 13-19 store size as a 4+3-bit minifloat, 20-22 pacing class.
constexpr uint32_t kAdvertScopeMask = (1u << 23) - 1;

// The pacing class for a per-requester frame interval, rounded up so it is never declared shorter.
uint8_t drainToPacingCode(uint32_t drainMs);
uint32_t pacingCodeToDrainMs(uint8_t code);

// The bytes an XEdDSA signature adds to an encoded Data: tag, length and 64 bytes.
constexpr uint32_t kXeddsaSignatureOverhead = 66;

// Content classes are portnums; the text class is the default and is never written on the wire.
constexpr uint32_t kTextClass = 1;
// Bit in archived_classes for a class, or 0 for one outside the fixed table.
uint32_t archivedClassBit(uint32_t contentClass);

// The whole-window set has no bucket index. Requests, listings and item frames carry none on the
// wire; this reserved value names the whole window in memory only.
constexpr uint32_t kWholeSetBucket = 0xFFFFFFFFu;

uint32_t packAdvertScope(const AdvertScope &scope);
bool parseAdvertScope(uint32_t packed, AdvertScope &out);

// The store-size minifloat: code 0-7 is 0-7 exactly, then (8 + mantissa) << (exponent - 1); 0-15 is
// exact and the steps are at most one eighth, to a maximum of 245,760.
uint8_t storeSizeToCode(uint32_t storeSize);
uint32_t codeToStoreSize(uint8_t code);

// An addressed list of the requested short IDs this archive cannot serve.
constexpr meshtastic_StoreForwardPlusPlus_SFPP_message_type kNotHeldType =
    meshtastic_StoreForwardPlusPlus_SFPP_message_type_NOT_HELD;

// The answer to a listing request whose window does not fit one listing: no short IDs.
constexpr meshtastic_StoreForwardPlusPlus_SFPP_message_type kListingTooLargeType =
    meshtastic_StoreForwardPlusPlus_SFPP_message_type_LISTING_TOO_LARGE;

// The placeholder older archives used for either refusal; a receiver still reads it.
constexpr meshtastic_StoreForwardPlusPlus_SFPP_message_type kLegacyRefusalType =
    meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE;

using sfppwire::kMaxShortIds;
using sfppwire::kMinShortIdsPerFrame;

// In memory only: the root names the channel a frame is sent on, and never goes on the wire.
struct Scope {
    uint8_t rootPrefix[32] = {0};
    size_t rootPrefixLen = 0;
    uint32_t bucket = 0;
    uint32_t contentClass = kTextClass;
};

struct Advert {
    Scope scope;
    AdvertScope storeScope;
    uint32_t count = 0;
    uint64_t checksum = 0;
    pinsketch::Sketch sketch;
    uint8_t frameIndex = 0;
    uint8_t frameTotal = 1;
    uint32_t archivedClasses = 1;   // bit 0, text, when absent
    uint32_t signatureOverhead = 0; // 0 accepts unsigned broadcasts; nonzero is signed-only, at least 66
    uint32_t advertSeq = 0;         // 0 is absent (an old archive); a verified advert with a non-newer value is a replay
};

struct ShortIdList {
    Scope scope;
    std::vector<pinsketch::Element> ids;
    uint8_t frameIndex = 0;
    uint8_t frameTotal = 1;
    uint32_t youngestAgeS = 0; // on a listing page, the age of its youngest object; 0 unknown
};

// A client's window or specific request. A specific request names one message by its
// (from, id) pair and is refused together with sinceS, maxItems or cursor.
struct ClientRequest {
    Scope scope;
    uint32_t requestId = 0;
    uint32_t sinceS = 0;
    uint32_t maxItems = 0;
    uint32_t cursor = 0;
    bool specific = false;
    uint32_t from = 0;
    uint32_t id = 0;
};

// An archive's answer: what this page carries, what serve-once deferred, what remains, and when
// to ask again.
struct RequestDone {
    uint32_t requestId = 0;
    uint32_t served = 0;
    uint32_t deferred = 0;
    uint32_t remaining = 0;
    uint32_t cursor = 0;
    uint32_t retryAfterS = 0;
};

// Build. Each returns false rather than emitting a message that would be rejected on arrival.
bool buildWindowAdvert(const AdvertScope &storeScope, const SetSummary &summary, meshtastic_StoreForwardPlusPlus &out,
                       uint32_t contentClass = kTextClass, uint32_t archivedClasses = 1, uint32_t signatureOverhead = 0,
                       uint32_t advertSeq = 0);
bool buildItemRequest(const std::vector<pinsketch::Element> &ids, meshtastic_StoreForwardPlusPlus &out,
                      uint32_t contentClass = kTextClass);
bool buildEnumRequest(meshtastic_StoreForwardPlusPlus &out, uint32_t contentClass = kTextClass);
bool buildEnumProvide(const std::vector<pinsketch::Element> &ids, uint8_t frameIndex, uint8_t frameTotal,
                      meshtastic_StoreForwardPlusPlus &out, uint32_t youngestAgeS = 0, uint32_t contentClass = kTextClass);
bool buildAdvertRequest(uint32_t contentClass, meshtastic_StoreForwardPlusPlus &out);
bool buildNotHeld(const std::vector<pinsketch::Element> &ids, meshtastic_StoreForwardPlusPlus &out,
                  uint32_t contentClass = kTextClass);
bool buildClientRequest(const ClientRequest &request, meshtastic_StoreForwardPlusPlus &out);
bool buildRequestDone(const RequestDone &done, meshtastic_StoreForwardPlusPlus &out);
// A refusal with no IDs: the window is too large to list in one request and the requester must stop
// waiting for pages.
bool buildListingTooLarge(meshtastic_StoreForwardPlusPlus &out, uint32_t contentClass = kTextClass);

// Parse. False means the message must be discarded without an answer.
bool parseWindowAdvert(const meshtastic_StoreForwardPlusPlus &in, Advert &out);
bool parseShortIds(const meshtastic_StoreForwardPlusPlus &in, ShortIdList &out);
bool parseScope(const meshtastic_StoreForwardPlusPlus &in, Scope &out);
bool parseClientRequest(const meshtastic_StoreForwardPlusPlus &in, ClientRequest &out);
bool parseRequestDone(const meshtastic_StoreForwardPlusPlus &in, RequestDone &out);

// True when a REQUEST_DONE is the legacy set-reconciliation refusal, not a client response.
bool isLegacyRefusal(const meshtastic_StoreForwardPlusPlus &msg);

// True when a message carries any set-reconciliation field. The item handlers call this to refuse
// types 0-6 that arrive carrying them, which is the other half of the overloading guard.
bool hasSetReconciliationFields(const meshtastic_StoreForwardPlusPlus &msg);

// The class an advert request asks for; false when malformed.
bool parseAdvertRequest(const meshtastic_StoreForwardPlusPlus &in, uint32_t &contentClass);

// True for the set-reconciliation types.
bool isSetReconciliationType(meshtastic_StoreForwardPlusPlus_SFPP_message_type type);

} // namespace sfppsr
