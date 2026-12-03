#include "SketchWire.h"
#include "SfppFrame.h"

#include <algorithm>
#include <cstring>
#include <pb_encode.h>

namespace sfppsr
{

namespace
{

bool fitsSignedBody(const meshtastic_StoreForwardPlusPlus &msg, size_t bodyMax)
{
    size_t size = 0;
    // One byte under the item-frame body budget: the Data bitfield at its widest (0xFF) takes a
    // two-byte varint, one more than the item-frame envelope assumes.
    return pb_get_encoded_size(&size, &meshtastic_StoreForwardPlusPlus_msg, &msg) && size + 1 <= bodyMax;
}

// The fullest listing page, every field at its widest, that still fits the signed frame body.
size_t signedShortIdsPerFrame(size_t bodyMax)
{
    for (size_t n = kMaxShortIds; n > kMinShortIdsPerFrame; n--) {
        const std::vector<pinsketch::Element> ids(n, 0xFFFFFFFFu);
        meshtastic_StoreForwardPlusPlus msg;
        if (buildEnumProvide(ids, 254, 255, msg, sfppframe::kMaxAgeS, 0xFFFFu) && fitsSignedBody(msg, bodyMax))
            return n;
    }
    return kMinShortIdsPerFrame;
}

} // namespace

size_t maxAdvertCapacity(size_t bodyMax)
{
    for (size_t c = kMaxSketchCapacity; c > 1; c--) {
        SetSummary summary(c);
        summary.add(1, 1);
        AdvertScope scope;
        scope.retentionHours = 72;
        scope.windowEighths = 7;
        scope.storeSize = UINT32_MAX;
        scope.pacingCode = 7;
        meshtastic_StoreForwardPlusPlus msg;
        // The probe carries the sequence at its widest, so the ceiling leaves room for it on air.
        if (!buildWindowAdvert(scope, summary, msg, 0xFFFFu, 0x7Fu, 0xFFFFu, UINT32_MAX))
            continue;
        // Every optional field at its widest: the count and checksum cost their full varints.
        msg.sr_count = UINT32_MAX;
        msg.sr_checksum = UINT64_MAX;
        if (fitsSignedBody(msg, bodyMax))
            return c;
    }
    return (size_t)1;
}

} // namespace sfppsr

namespace sfppwire
{

size_t maxShortIdsPerFrame(const WireLimits &limits)
{
    const size_t configured = limits.maxIdsPerFrame;
    const size_t limit = sfppsr::signedShortIdsPerFrame(maxFrameBodyBytes(limits));
    if (configured < kMinShortIdsPerFrame)
        return kMinShortIdsPerFrame;
    if (configured > limit)
        return limit;
    return configured;
}

} // namespace sfppwire

namespace sfppsr
{

uint32_t codeToStoreSize(uint8_t code)
{
    const uint8_t exponent = (code >> 3) & 0xFu;
    const uint8_t mantissa = code & 0x7u;
    if (exponent == 0)
        return mantissa;
    return (8u + mantissa) << (exponent - 1);
}

uint8_t storeSizeToCode(uint32_t storeSize)
{
    const uint32_t largest = codeToStoreSize(127);
    if (storeSize >= largest)
        return 127;

    uint8_t best = 0;
    uint32_t bestDistance = UINT32_MAX;
    for (uint8_t code = 0; code < 128; code++) {
        const uint32_t value = codeToStoreSize(code);
        const uint32_t distance = value > storeSize ? value - storeSize : storeSize - value;
        if (distance < bestDistance) {
            bestDistance = distance;
            best = code;
        }
        // Values only grow from here, so this code is the nearest at or above the size and the
        // previous one was the nearest below it.
        if (value >= storeSize)
            break;
    }
    return best;
}

uint8_t drainToPacingCode(uint32_t drainMs)
{
    for (uint8_t code = 1; code < 7; code++)
        if (pacingCodeToDrainMs(code) >= drainMs)
            return code;
    return 7;
}

uint32_t pacingCodeToDrainMs(uint8_t code)
{
    return code == 0 ? 0 : 1000u << code;
}

uint32_t archivedClassBit(uint32_t contentClass)
{
    static const uint32_t table[] = {1, 3,  4, 67,
                                     8, 10, 66}; // text, position, nodeinfo, telemetry, waypoint, detection, range test
    for (uint32_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (table[i] == contentClass)
            return 1u << i;
    return 0;
}

uint32_t packAdvertScope(const AdvertScope &scope)
{
    return ((uint32_t)scope.version & 0x7u) | (((uint32_t)scope.retentionHours & 0x7Fu) << 3) |
           (((uint32_t)scope.windowEighths & 0x7u) << 10) | (((uint32_t)storeSizeToCode(scope.storeSize) & 0x7Fu) << 13) |
           (((uint32_t)scope.pacingCode & 0x7u) << 20);
}

bool parseAdvertScope(uint32_t packed, AdvertScope &out)
{
    if (packed > kAdvertScopeMask)
        return false;

    AdvertScope scope;
    scope.version = packed & 0x7u;
    if (scope.version == 0)
        return false;
    scope.retentionHours = (packed >> 3) & 0x7Fu;
    if (scope.retentionHours == 0)
        return false;
    scope.windowEighths = (packed >> 10) & 0x7u;
    scope.storeSize = codeToStoreSize((packed >> 13) & 0x7Fu);
    scope.pacingCode = (packed >> 20) & 0x7u;
    out = scope;
    return true;
}

namespace
{

void writeScope(meshtastic_StoreForwardPlusPlus &out, uint32_t contentClass)
{
    out.sr_version = kDerivationVersion;
    out.content_class = contentClass == kTextClass ? 0 : contentClass; // text is the absent field
}

uint32_t readContentClass(const meshtastic_StoreForwardPlusPlus &in)
{
    return in.content_class == 0 ? kTextClass : in.content_class;
}

uint32_t packFrame(uint8_t index, uint8_t total)
{
    return (uint32_t)index | (uint32_t)total << 8;
}

// A single frame is the absent-field case, so it never costs the two bytes.
bool readFrame(const meshtastic_StoreForwardPlusPlus &in, uint8_t &index, uint8_t &total)
{
    if (in.sr_frame == 0) {
        index = 0;
        total = 1;
        return true;
    }
    index = in.sr_frame & 0xFF;
    total = in.sr_frame >> 8 & 0xFF;
    return total != 0 && index < total;
}

// An object's hash fields mean nothing on a set-reconciliation message; one carrying them is
// malformed, or built to be read differently by two handlers.
bool carriesObjectHashFields(const meshtastic_StoreForwardPlusPlus &in)
{
    return in.message_hash.size != 0;
}

// Client-request fields never ride on a set-reconciliation message.
bool carriesClientFields(const meshtastic_StoreForwardPlusPlus &in)
{
    return in.request_id != 0 || in.since_s != 0 || in.max_items != 0 || in.cursor != 0 || in.served != 0 || in.deferred != 0 ||
           in.remaining != 0 || in.retry_after_s != 0;
}

// Everything a CLIENT_REQUEST or REQUEST_DONE must leave absent: object, item and advert fields.
bool carriesSetFields(const meshtastic_StoreForwardPlusPlus &in)
{
    return in.message_hash.size != 0 || in.root_hash.size != 0 || in.message.size != 0 || in.scope != 0 || in.bucket != 0 ||
           in.sr_version != 0 || in.sr_count != 0 || in.sr_frame != 0 || in.sr_checksum != 0 || in.sr_short_ids_count != 0 ||
           in.frame != 0 || in.origin_verified || in.age != 0 || in.archived_classes != 0 || in.signature_overhead != 0 ||
           in.advert_seq != 0 || in.encapsulated_to != 0;
}

bool commonHeaderValid(const meshtastic_StoreForwardPlusPlus &in, Scope &scope)
{
    if (in.sr_version != kDerivationVersion)
        return false;
    if (carriesClientFields(in))
        return false;
    if (in.root_hash.size != 0 || in.bucket != 0)
        return false; // the root and the bucket left the wire with versions 3 and 2
    if (in.archived_classes != 0 || in.signature_overhead != 0 || in.advert_seq != 0)
        return false; // advert-only fields

    scope = Scope();
    scope.bucket = kWholeSetBucket;
    scope.contentClass = readContentClass(in);
    return true;
}

bool readShortIds(const meshtastic_StoreForwardPlusPlus &in, std::vector<pinsketch::Element> &out)
{
    if (in.sr_short_ids_count == 0 || in.sr_short_ids_count > kMaxShortIds)
        return false;

    out.clear();
    out.reserve(in.sr_short_ids_count);
    for (pb_size_t i = 0; i < in.sr_short_ids_count; i++) {
        // Zero is not a representable sketch member, so it can only be malformed.
        if (in.sr_short_ids[i] == 0)
            return false;
        out.push_back(in.sr_short_ids[i]);
    }
    return true;
}

bool writeShortIds(const std::vector<pinsketch::Element> &ids, meshtastic_StoreForwardPlusPlus &out)
{
    if (ids.empty() || ids.size() > kMaxShortIds)
        return false;

    for (size_t i = 0; i < ids.size(); i++) {
        if (ids[i] == 0)
            return false;
        out.sr_short_ids[i] = ids[i];
    }
    out.sr_short_ids_count = (pb_size_t)ids.size();
    return true;
}

} // namespace

bool isSetReconciliationType(meshtastic_StoreForwardPlusPlus_SFPP_message_type type)
{
    switch (type) {
    case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT:
    case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST:
    case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST:
    case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE:
    case meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT_REQUEST:
    case kNotHeldType:
    case kListingTooLargeType:
    case kLegacyRefusalType:
        return true;
    default:
        return false; // includes the retired item provide (9) and retention checkpoint (12)
    }
}

bool hasSetReconciliationFields(const meshtastic_StoreForwardPlusPlus &msg)
{
    return msg.sr_version != 0 || msg.sr_count != 0 || msg.sr_frame != 0 || msg.sr_checksum != 0 || msg.sr_short_ids_count != 0 ||
           msg.archived_classes != 0 || msg.signature_overhead != 0 || msg.advert_seq != 0;
}

bool buildWindowAdvert(const AdvertScope &storeScope, const SetSummary &summary, meshtastic_StoreForwardPlusPlus &out,
                       uint32_t contentClass, uint32_t archivedClasses, uint32_t signatureOverhead, uint32_t advertSeq)
{
    const uint32_t packed = packAdvertScope(storeScope);
    AdvertScope checked;
    if (!parseAdvertScope(packed, checked))
        return false;

    const size_t sketchBytes = summary.sketch().serializedSize();
    if (sketchBytes == 0 || sketchBytes > kMaxSketchBytes || sketchBytes > sizeof(out.message.bytes))
        return false;

    // The packed scope replaces sr_version on an advert. Leaving sr_version at zero is what makes
    // an old build drop the message instead of reading it under the per-bucket rules.
    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT;
    out.scope = packed;
    out.sr_count = summary.count();
    out.sr_checksum = summary.checksum();
    summary.sketch().serialize(out.message.bytes);
    out.message.size = sketchBytes;
    out.content_class = contentClass == kTextClass ? 0 : contentClass;
    out.archived_classes = archivedClasses == 1 ? 0 : archivedClasses; // text only is the absent field
    out.signature_overhead = signatureOverhead;
    out.advert_seq = advertSeq;
    return true;
}

bool parseWindowAdvert(const meshtastic_StoreForwardPlusPlus &in, Advert &out)
{
    if (in.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT)
        return false;
    // sr_version is the legacy selector; the whole-window advert carries its version in the scope.
    if (in.sr_version != 0)
        return false;
    if (carriesObjectHashFields(in))
        return false;
    if (carriesClientFields(in))
        return false;
    if (in.root_hash.size != 0 || in.bucket != 0 || in.sr_short_ids_count != 0)
        return false;

    AdvertScope storeScope;
    if (!parseAdvertScope(in.scope, storeScope))
        return false;
    if (storeScope.version != kAdvertSchemaVersion)
        return false;
    if (!readFrame(in, out.frameIndex, out.frameTotal))
        return false;

    if (in.message.size == 0 || in.message.size > kMaxSketchBytes)
        return false;
    if (!out.sketch.deserialize(in.message.bytes, in.message.size))
        return false;

    out.scope = Scope();
    out.scope.bucket = kWholeSetBucket;
    out.scope.contentClass = readContentClass(in);
    out.storeScope = storeScope;
    out.count = in.sr_count;
    out.checksum = in.sr_checksum;
    out.archivedClasses = in.archived_classes == 0 ? 1 : in.archived_classes;
    // Any nonzero value is signed-only; a value below the XEdDSA overhead cannot widen what fits.
    out.signatureOverhead = in.signature_overhead == 0 ? 0 : std::max<uint32_t>(in.signature_overhead, kXeddsaSignatureOverhead);
    out.advertSeq = in.advert_seq;
    return true;
}

bool buildItemRequest(const std::vector<pinsketch::Element> &ids, meshtastic_StoreForwardPlusPlus &out, uint32_t contentClass)
{
    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST;
    writeScope(out, contentClass);
    return writeShortIds(ids, out);
}

bool buildEnumRequest(meshtastic_StoreForwardPlusPlus &out, uint32_t contentClass)
{
    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_REQUEST;
    writeScope(out, contentClass);
    return true;
}

bool buildEnumProvide(const std::vector<pinsketch::Element> &ids, uint8_t frameIndex, uint8_t frameTotal,
                      meshtastic_StoreForwardPlusPlus &out, uint32_t youngestAgeS, uint32_t contentClass)
{
    if (frameTotal == 0 || frameIndex >= frameTotal)
        return false;

    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE;
    writeScope(out, contentClass);
    if (frameTotal > 1)
        out.sr_frame = packFrame(frameIndex, frameTotal);
    out.age = sfppframe::encodeAge14(youngestAgeS);
    return writeShortIds(ids, out);
}

bool buildNotHeld(const std::vector<pinsketch::Element> &ids, meshtastic_StoreForwardPlusPlus &out, uint32_t contentClass)
{
    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = kNotHeldType;
    writeScope(out, contentClass);
    return writeShortIds(ids, out);
}

bool buildListingTooLarge(meshtastic_StoreForwardPlusPlus &out, uint32_t contentClass)
{
    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = kListingTooLargeType;
    writeScope(out, contentClass);
    return true;
}

bool buildAdvertRequest(uint32_t contentClass, meshtastic_StoreForwardPlusPlus &out)
{
    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT_REQUEST;
    writeScope(out, contentClass);
    return true;
}

bool buildClientRequest(const ClientRequest &request, meshtastic_StoreForwardPlusPlus &out)
{
    if (request.requestId == 0 || request.requestId > 127)
        return false;
    if (request.scope.contentClass != kTextClass)
        return false; // only text is archived so far
    if (request.specific) {
        if (request.from == 0 || request.id == 0 || request.sinceS != 0 || request.maxItems != 0 || request.cursor != 0)
            return false;
    } else if (request.from != 0 || request.id != 0) {
        return false;
    }

    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_CLIENT_REQUEST;
    out.request_id = request.requestId;
    out.since_s = request.sinceS;
    out.max_items = request.maxItems;
    out.cursor = request.cursor;
    if (request.specific) {
        out.encapsulated_from = request.from;
        out.encapsulated_id = request.id;
    }
    return true;
}

bool parseClientRequest(const meshtastic_StoreForwardPlusPlus &in, ClientRequest &out)
{
    if (in.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_CLIENT_REQUEST)
        return false;
    if (carriesSetFields(in) || in.served != 0 || in.deferred != 0 || in.remaining != 0 || in.retry_after_s != 0)
        return false;
    if (in.request_id == 0 || in.request_id > 127)
        return false;
    if (readContentClass(in) != kTextClass)
        return false; // only text is archived so far

    const bool hasFrom = in.encapsulated_from != 0;
    const bool hasId = in.encapsulated_id != 0;
    if (hasFrom != hasId)
        return false;
    const bool specific = hasFrom && hasId;
    if (specific && (in.since_s != 0 || in.max_items != 0 || in.cursor != 0))
        return false; // a specific request is refused with the window fields

    out = ClientRequest();
    out.requestId = in.request_id;
    out.sinceS = in.since_s;
    out.maxItems = in.max_items;
    out.cursor = in.cursor;
    out.specific = specific;
    out.from = in.encapsulated_from;
    out.id = in.encapsulated_id;
    out.scope.bucket = kWholeSetBucket;
    out.scope.contentClass = kTextClass;
    return true;
}

bool buildRequestDone(const RequestDone &done, meshtastic_StoreForwardPlusPlus &out)
{
    if (done.requestId == 0 || done.requestId > 127)
        return false;

    out = meshtastic_StoreForwardPlusPlus_init_default;
    out.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE;
    out.request_id = done.requestId;
    out.served = done.served;
    out.deferred = done.deferred;
    out.remaining = done.remaining;
    out.cursor = done.cursor;
    out.retry_after_s = done.retryAfterS;
    return true;
}

bool parseRequestDone(const meshtastic_StoreForwardPlusPlus &in, RequestDone &out)
{
    if (in.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE)
        return false;
    if (carriesSetFields(in))
        return false;
    if (in.since_s != 0 || in.max_items != 0 || in.encapsulated_from != 0 || in.encapsulated_id != 0 || in.content_class != 0)
        return false; // client-request-only fields never ride on the answer
    if (in.request_id == 0 || in.request_id > 127)
        return false;

    out = RequestDone();
    out.requestId = in.request_id;
    out.served = in.served;
    out.deferred = in.deferred;
    out.remaining = in.remaining;
    out.cursor = in.cursor;
    out.retryAfterS = in.retry_after_s;
    return true;
}

bool isLegacyRefusal(const meshtastic_StoreForwardPlusPlus &msg)
{
    return msg.sfpp_message_type == kLegacyRefusalType && msg.sr_version == kDerivationVersion && !carriesClientFields(msg);
}

bool parseAdvertRequest(const meshtastic_StoreForwardPlusPlus &in, uint32_t &contentClass)
{
    if (in.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT_REQUEST)
        return false;
    Scope scope;
    if (!parseScope(in, scope) || in.sr_short_ids_count != 0 || in.message.size != 0)
        return false;
    contentClass = scope.contentClass;
    return true;
}

bool parseScope(const meshtastic_StoreForwardPlusPlus &in, Scope &out)
{
    if (!isSetReconciliationType(in.sfpp_message_type))
        return false;
    // No set-reconciliation type carries an object's hash fields; one that does is malformed.
    if (carriesObjectHashFields(in))
        return false;
    return commonHeaderValid(in, out);
}

bool parseShortIds(const meshtastic_StoreForwardPlusPlus &in, ShortIdList &out)
{
    if (in.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ITEM_REQUEST &&
        in.sfpp_message_type != meshtastic_StoreForwardPlusPlus_SFPP_message_type_ENUM_PROVIDE &&
        in.sfpp_message_type != kNotHeldType && in.sfpp_message_type != kLegacyRefusalType)
        return false;
    if (!parseScope(in, out.scope))
        return false;
    if (in.message.size != 0 || in.sr_checksum != 0)
        return false;
    if (!readFrame(in, out.frameIndex, out.frameTotal))
        return false;
    if (in.age > sfppframe::kMaxAge14)
        return false;
    out.youngestAgeS = sfppframe::decodeAge14((uint16_t)in.age);

    return readShortIds(in, out.ids);
}

} // namespace sfppsr
