#include "configuration.h" // for the extern "C" setup()/loop() the portduino runner links against
#include "platform/portduino/PortduinoGlue.h"
#include "sfpp/SfppFrame.h"
#include "sfpp/SfppMode.h"
#include "sfpp/SketchWire.h"

#include <pb_encode.h>

#include <unity.h>
#include <vector>

using pinsketch::Element;
using sfppsr::Advert;
using sfppsr::ClientRequest;
using sfppsr::RequestDone;
using sfppsr::Scope;
using sfppsr::SetSummary;
using sfppsr::ShortIdList;

void setUp(void) {}
void tearDown(void) {}

static sfppsr::AdvertScope aStoreScope()
{
    sfppsr::AdvertScope s;
    s.retentionHours = 48;
    s.windowEighths = 4;
    s.storeSize = 4;
    return s;
}

// Deterministic 16-byte object hashes, so a failure is always reproducible.
static void nthObject(uint32_t n, uint8_t out[16])
{
    for (size_t i = 0; i < 16; i += 4) {
        uint32_t x = (n + (uint32_t)i) * 2654435761u + 0x9E3779B9u;
        x ^= x >> 15;
        x *= 0x85EBCA6Bu;
        out[i] = (uint8_t)(x >> 24);
        out[i + 1] = (uint8_t)(x >> 16);
        out[i + 2] = (uint8_t)(x >> 8);
        out[i + 3] = (uint8_t)x;
    }
}

static SetSummary summaryOf(uint32_t first, uint32_t count, size_t capacity = sfppsr::kOneFrameSketchCapacity)
{
    SetSummary s(capacity);
    for (uint32_t i = 0; i < count; i++) {
        uint8_t id[16];
        nthObject(first + i, id);
        s.add(id, sizeof(id));
    }
    return s;
}

static std::vector<Element> someIds(size_t n)
{
    std::vector<Element> ids;
    for (size_t i = 0; i < n; i++)
        ids.push_back((Element)(0x1000 + i * 7));
    return ids;
}

// --- Round trips ---

void test_anAdvertResolvesADifferenceAfterTheRoundTrip()
{
    // The point of the whole exchange: what the peer sends is enough to name what this node lacks.
    const SetSummary peer = summaryOf(0, 15);
    const SetSummary mine = summaryOf(0, 13);

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), peer, msg));

    Advert heard;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT(0, msg.root_hash.size); // the root never goes on the wire
    TEST_ASSERT_EQUAL_UINT32(peer.count(), heard.count);
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kWholeSetBucket, heard.scope.bucket);

    std::vector<Element> difference;
    TEST_ASSERT_TRUE(mine.difference(heard.sketch, difference));
    TEST_ASSERT_EQUAL_UINT(2, difference.size());
    TEST_ASSERT_FALSE(mine.checksum() == heard.checksum);

    // And the request naming them round-trips too.
    meshtastic_StoreForwardPlusPlus request;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(difference, request));

    ShortIdList wanted;
    TEST_ASSERT_TRUE(sfppsr::parseShortIds(request, wanted));
    TEST_ASSERT_EQUAL_UINT(2, wanted.ids.size());
    TEST_ASSERT_EQUAL_UINT32(difference[0], wanted.ids[0]);
    TEST_ASSERT_EQUAL_UINT32(difference[1], wanted.ids[1]);
}

void test_anEnumProvideCarriesItsFramePosition()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide(someIds(40), 2, 5, msg));

    ShortIdList page;
    TEST_ASSERT_TRUE(sfppsr::parseShortIds(msg, page));
    TEST_ASSERT_EQUAL_UINT(40, page.ids.size());
    TEST_ASSERT_EQUAL_UINT32(2, page.frameIndex);
    TEST_ASSERT_EQUAL_UINT32(5, page.frameTotal);
}

void test_aSingleFrameSpendsNoFrameField()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide(someIds(3), 0, 1, msg));
    TEST_ASSERT_EQUAL_UINT32(0, msg.sr_frame);

    ShortIdList page;
    TEST_ASSERT_TRUE(sfppsr::parseShortIds(msg, page));
    TEST_ASSERT_EQUAL_UINT32(0, page.frameIndex);
    TEST_ASSERT_EQUAL_UINT32(1, page.frameTotal);
}

// A listing request carries the scope only: no bucket on the wire, the whole window in memory.
void test_anEnumRequestIsScopeOnly()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(msg));
    TEST_ASSERT_EQUAL_UINT32(0, msg.bucket);
    TEST_ASSERT_EQUAL_UINT(0, msg.message.size);
    TEST_ASSERT_EQUAL_UINT(0, msg.sr_short_ids_count);

    Scope scope;
    TEST_ASSERT_TRUE(sfppsr::parseScope(msg, scope));
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kWholeSetBucket, scope.bucket);
}

// Requests and listings carry no bucket, and one that still does is refused.
void test_requests_and_listings_carry_no_bucket()
{
    const std::vector<pinsketch::Element> ids = {11, 22};
    meshtastic_StoreForwardPlusPlus request, listing;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(ids, request));
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide(ids, 0, 1, listing));
    TEST_ASSERT_EQUAL_UINT32(0, request.bucket);
    TEST_ASSERT_EQUAL_UINT32(0, listing.bucket);

    ShortIdList heard;
    TEST_ASSERT_TRUE(sfppsr::parseShortIds(request, heard));
    request.bucket = 7;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(request, heard));
}

// A version 1 request (the bucketed layout) is refused even without a bucket.
void test_version_one_request_is_refused()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(msg));
    msg.sr_version = 1;
    Scope scope;
    TEST_ASSERT_FALSE(sfppsr::parseScope(msg, scope));
}

// --- The overloading guard, both directions ---

void test_aSetReconciliationMessageMayNotCarryAnObjectHash()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg));

    Advert heard;
    msg.message_hash.size = 16;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));
}

// The retired item provide (9) and retention checkpoint (12) are no longer set-reconciliation
// types, so a message naming either is refused even when it is otherwise well formed.
void test_retiredTypesAreRefused()
{
    for (int retired : {9, 12}) {
        meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
        msg.sfpp_message_type = (meshtastic_StoreForwardPlusPlus_SFPP_message_type)retired;
        msg.sr_version = sfppsr::kDerivationVersion;
        TEST_ASSERT_FALSE(sfppsr::isSetReconciliationType(msg.sfpp_message_type));
        Scope scope;
        TEST_ASSERT_FALSE(sfppsr::parseScope(msg, scope));
    }
}

void test_aMessageCarryingSetFieldsIsRecognisable()
{
    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_SFPP_MESSAGE_TYPE_UNSPECIFIED;
    msg.bucket = 12;
    TEST_ASSERT_FALSE(sfppsr::hasSetReconciliationFields(msg));
    TEST_ASSERT_FALSE(sfppsr::isSetReconciliationType(msg.sfpp_message_type));

    // bucket is shared, so it alone proves nothing; sr_checksum is ours and cannot be innocent.
    msg.sr_checksum = 1;
    TEST_ASSERT_TRUE(sfppsr::hasSetReconciliationFields(msg));
}

void test_theWrongTypeIsNeverParsedAsAnother()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(someIds(3), msg));

    Advert heard;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));

    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg));
    ShortIdList page;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, page));
}

// --- Malformed input ---

void test_aTruncatedSketchIsRefusedRatherThanDecoded()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 10), msg));

    Advert heard;
    msg.message.size -= 1; // no longer a whole number of elements
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));

    msg.message.size = 0;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));
}

void test_aSketchOverTheCapacityBoundIsRefused()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 10), msg));

    Advert heard;
    msg.message.size = sfppsr::kMaxSketchBytes + 4;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));
}

void test_anOversizedSketchIsNeverBuilt()
{
    // One past the whole-window capacity is 196 bytes, past the frame budget the bound keeps.
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_FALSE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 10, sfppsr::kMaxSketchCapacity + 1), msg));
}

// --- Packed advert scope ---

static sfppsr::AdvertScope someScope()
{
    sfppsr::AdvertScope s;
    s.version = sfppsr::kAdvertSchemaVersion;
    s.retentionHours = 48;
    s.windowEighths = 4;
    s.storeSize = 192;
    s.pacingCode = 6;
    return s;
}

void test_scope_packs_the_23_bit_layout()
{
    const uint32_t packed = sfppsr::packAdvertScope(someScope());

    // Version 3 in bits 0-2, retention 48 in 3-9, window 4 in 10-12, store size code 44 in 13-19,
    // pacing class 6 in 20-22.
    TEST_ASSERT_EQUAL_HEX32(0x659183u, packed);

    sfppsr::AdvertScope heard;
    TEST_ASSERT_TRUE(sfppsr::parseAdvertScope(packed, heard));
    TEST_ASSERT_EQUAL_UINT8(sfppsr::kAdvertSchemaVersion, heard.version);
    TEST_ASSERT_EQUAL_UINT8(48, heard.retentionHours);
    TEST_ASSERT_EQUAL_UINT8(4, heard.windowEighths);
    TEST_ASSERT_EQUAL_UINT32(192, heard.storeSize);
    TEST_ASSERT_EQUAL_UINT8(6, heard.pacingCode);
}

void test_scope_version_zero_is_invalid()
{
    sfppsr::AdvertScope scope = someScope();
    scope.version = 0;

    sfppsr::AdvertScope heard;
    TEST_ASSERT_FALSE(sfppsr::parseAdvertScope(sfppsr::packAdvertScope(scope), heard));

    scope.version = 7;
    TEST_ASSERT_TRUE(sfppsr::parseAdvertScope(sfppsr::packAdvertScope(scope), heard));
    TEST_ASSERT_EQUAL_UINT8(7, heard.version);
}

void test_scope_retention_and_window_ranges()
{
    sfppsr::AdvertScope scope = someScope();
    sfppsr::AdvertScope heard;

    scope.retentionHours = 1;
    scope.windowEighths = 0; // the whole retention
    TEST_ASSERT_TRUE(sfppsr::parseAdvertScope(sfppsr::packAdvertScope(scope), heard));
    TEST_ASSERT_EQUAL_UINT8(1, heard.retentionHours);
    TEST_ASSERT_EQUAL_UINT8(0, heard.windowEighths);

    scope.retentionHours = 127;
    scope.windowEighths = 7;
    TEST_ASSERT_TRUE(sfppsr::parseAdvertScope(sfppsr::packAdvertScope(scope), heard));
    TEST_ASSERT_EQUAL_UINT8(127, heard.retentionHours);
    TEST_ASSERT_EQUAL_UINT8(7, heard.windowEighths);

    // Retention zero is not an archive scope.
    scope.retentionHours = 0;
    TEST_ASSERT_FALSE(sfppsr::parseAdvertScope(sfppsr::packAdvertScope(scope), heard));

    // Nothing above the twenty-three bits belongs to the schema.
    const uint32_t packed = sfppsr::packAdvertScope(someScope());
    TEST_ASSERT_FALSE(sfppsr::parseAdvertScope(packed | (1u << 23), heard));
    TEST_ASSERT_FALSE(sfppsr::parseAdvertScope(packed | (1u << 31), heard));
}

void test_store_size_minifloat_is_exact_to_fifteen()
{
    for (uint32_t size = 0; size <= 15; size++)
        TEST_ASSERT_EQUAL_UINT16(size, sfppsr::codeToStoreSize(sfppsr::storeSizeToCode(size)));
}

void test_store_size_minifloat_steps_to_the_largest_code()
{
    TEST_ASSERT_EQUAL_UINT32(245760, sfppsr::codeToStoreSize(127));
    TEST_ASSERT_EQUAL_UINT8(127, sfppsr::storeSizeToCode(245760));
    TEST_ASSERT_EQUAL_UINT8(127, sfppsr::storeSizeToCode(1000000));                         // clamped to the largest code
    TEST_ASSERT_EQUAL_UINT32(2048, sfppsr::codeToStoreSize(sfppsr::storeSizeToCode(2000))); // within an eighth

    uint32_t previous = sfppsr::codeToStoreSize(0);
    for (uint8_t code = 1; code < 128; code++) {
        const uint32_t size = sfppsr::codeToStoreSize(code);
        TEST_ASSERT_GREATER_THAN_UINT32(previous, size);
        previous = size;
    }
}

// The pacing class rounds a per-requester interval up, so a server never declares itself faster than
// it is; it reaches 128 s, and anything slower is the top class.
void test_pacing_class_rounds_the_interval_up()
{
    TEST_ASSERT_EQUAL_UINT32(0, sfppsr::pacingCodeToDrainMs(0)); // unknown
    TEST_ASSERT_EQUAL_UINT32(2000, sfppsr::pacingCodeToDrainMs(1));
    TEST_ASSERT_EQUAL_UINT32(128000, sfppsr::pacingCodeToDrainMs(7));
    TEST_ASSERT_EQUAL_UINT8(1, sfppsr::drainToPacingCode(100));
    TEST_ASSERT_EQUAL_UINT8(1, sfppsr::drainToPacingCode(2000));
    TEST_ASSERT_EQUAL_UINT8(2, sfppsr::drainToPacingCode(2001));
    TEST_ASSERT_EQUAL_UINT8(5, sfppsr::drainToPacingCode(20000));
    TEST_ASSERT_EQUAL_UINT8(6, sfppsr::drainToPacingCode(60000)); // was declared 32 s before the wider classes
    TEST_ASSERT_EQUAL_UINT8(7, sfppsr::drainToPacingCode(128000));
    TEST_ASSERT_EQUAL_UINT8(7, sfppsr::drainToPacingCode(600000));
    for (uint32_t drain : {100u, 500u, 1500u, 2000u, 9000u, 20000u, 40000u, 60000u, 100000u, 128000u})
        TEST_ASSERT_TRUE(sfppsr::pacingCodeToDrainMs(sfppsr::drainToPacingCode(drain)) >= drain);
}

// The advert's signature overhead is absent for an archive that accepts unsigned broadcasts; a nonzero
// value is signed-only and never reads below the XEdDSA overhead, so it can only narrow.
void test_signature_overhead_round_trips_and_only_narrows()
{
    meshtastic_StoreForwardPlusPlus msg;
    Advert heard;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg));
    TEST_ASSERT_EQUAL_UINT32(0, msg.signature_overhead);
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT32(0, heard.signatureOverhead);

    TEST_ASSERT_TRUE(
        sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg, sfppsr::kTextClass, 1, sfppsr::kXeddsaSignatureOverhead));
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT32(66, heard.signatureOverhead);

    msg.signature_overhead = 5; // malformed small value
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT32(66, heard.signatureOverhead);
    msg.signature_overhead = 200; // a stricter future scheme is kept as declared
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT32(200, heard.signatureOverhead);
}

// The versions just before the current ones are refused, not read under the new rules: a request at the
// previous derivation and an advert with the previous scope schema.
void test_previous_versions_are_refused()
{
    meshtastic_StoreForwardPlusPlus msg;
    Scope scope;
    TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(msg));
    msg.sr_version = sfppsr::kDerivationVersion - 1;
    TEST_ASSERT_FALSE(sfppsr::parseScope(msg, scope));

    sfppsr::AdvertScope old = aStoreScope();
    old.version = sfppsr::kAdvertSchemaVersion - 1;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg));
    msg.scope = sfppsr::packAdvertScope(old);
    Advert heard;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));
}

// Advert-only fields on a request or listing mean the message was built for another reader.
void test_advert_only_fields_are_refused_elsewhere()
{
    meshtastic_StoreForwardPlusPlus msg;
    Scope scope;
    ShortIdList list;
    TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(msg));
    msg.signature_overhead = 66;
    TEST_ASSERT_FALSE(sfppsr::parseScope(msg, scope));
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest({7, 9}, msg));
    msg.archived_classes = 3;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, list));
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide({5, 6}, 0, 1, msg));
    msg.signature_overhead = 66;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, list));

    meshtastic_StoreForwardPlusPlus other = meshtastic_StoreForwardPlusPlus_init_default;
    other.signature_overhead = 66;
    TEST_ASSERT_TRUE(sfppsr::hasSetReconciliationFields(other));
}

// Text is the absent content class on every message, so a text-only archive pays nothing for classes;
// another class round-trips, and the archived-class mask names the fixed table.
void test_content_class_is_absent_for_text_and_round_trips()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(msg));
    TEST_ASSERT_EQUAL_UINT32(0, msg.content_class);
    Scope scope;
    TEST_ASSERT_TRUE(sfppsr::parseScope(msg, scope));
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kTextClass, scope.contentClass);

    TEST_ASSERT_TRUE(sfppsr::buildItemRequest({7, 9}, msg, 67));
    TEST_ASSERT_EQUAL_UINT32(67, msg.content_class);
    ShortIdList list;
    TEST_ASSERT_TRUE(sfppsr::parseShortIds(msg, list));
    TEST_ASSERT_EQUAL_UINT32(67, list.scope.contentClass);

    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg));
    TEST_ASSERT_EQUAL_UINT32(0, msg.archived_classes);
    Advert heard;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT32(1, heard.archivedClasses);
    const uint32_t mask = sfppsr::archivedClassBit(1) | sfppsr::archivedClassBit(67);
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg, sfppsr::kTextClass, mask));
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT32(mask, heard.archivedClasses);
    TEST_ASSERT_EQUAL_UINT32(0, sfppsr::archivedClassBit(35)); // outside the table: requestable, not advertised
}

void test_advert_request_round_trips_its_class()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildAdvertRequest(3, msg));
    uint32_t contentClass = 0;
    TEST_ASSERT_TRUE(sfppsr::parseAdvertRequest(msg, contentClass));
    TEST_ASSERT_EQUAL_UINT32(3, contentClass);
    TEST_ASSERT_TRUE(sfppsr::buildAdvertRequest(sfppsr::kTextClass, msg));
    TEST_ASSERT_TRUE(sfppsr::parseAdvertRequest(msg, contentClass));
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kTextClass, contentClass);
}

// A listing page carries its youngest object's age; one past the 14-bit range is refused.
void test_listing_page_carries_its_youngest_age()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide({5, 6, 7}, 0, 1, msg, 3600));
    ShortIdList list;
    TEST_ASSERT_TRUE(sfppsr::parseShortIds(msg, list));
    TEST_ASSERT_EQUAL_UINT32(sfppframe::decodeAge14(sfppframe::encodeAge14(3600)), list.youngestAgeS);
    msg.age = sfppframe::kMaxAge14 + 1;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, list));
}

// An advert carrying the old per-bucket shape sets sr_version and puts a content count in field 9.
void test_legacy_bucket_advert_is_not_parseable()
{
    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_ADVERT;
    msg.sr_version = sfppsr::kDerivationVersion;
    msg.root_hash.size = 4;
    memset(msg.root_hash.bytes, 0x42, msg.root_hash.size);
    msg.bucket = 9;
    msg.sr_count = 16;
    msg.sr_checksum = 0x1234;
    msg.message.size = 16; // a capacity-4 sketch of zeros
    memset(msg.message.bytes, 0, msg.message.size);

    Advert heard;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));
}

// The scope carries its own schema version; a version this build does not know is not read as v1.
void test_anUnknownScopeVersionIsRefused()
{
    sfppsr::AdvertScope store = someScope();
    store.version = sfppsr::kAdvertSchemaVersion + 1;
    const SetSummary summary = summaryOf(0, 9, 12);

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(store, summary, msg));

    Advert heard;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));

    store.version = 0;
    TEST_ASSERT_FALSE(sfppsr::buildWindowAdvert(store, summary, msg));
}

void test_largest_advert_sketch_fits_one_payload()
{
    const SetSummary largest = summaryOf(0, 64, sfppsr::kMaxSketchCapacity);
    TEST_ASSERT_EQUAL_UINT(sfppsr::kMaxSketchBytes, largest.sketch().serializedSize());

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), largest, msg));
    TEST_ASSERT_EQUAL_UINT(sfppsr::kMaxSketchBytes, msg.message.size);

    Advert heard;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT(largest.sketch().serializedSize(), heard.sketch.serializedSize());
}

void test_advert_scope_round_trips_in_field_nine()
{
    const sfppsr::AdvertScope store = someScope();
    const SetSummary summary = summaryOf(0, 9, 12);

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(store, summary, msg));
    TEST_ASSERT_EQUAL_UINT(0, msg.sr_version);
    TEST_ASSERT_EQUAL_UINT32(sfppsr::packAdvertScope(store), msg.scope);
    TEST_ASSERT_EQUAL_UINT32(0, msg.bucket);

    Advert heard;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(msg, heard));
    TEST_ASSERT_EQUAL_UINT8(store.version, heard.storeScope.version);
    TEST_ASSERT_EQUAL_UINT8(store.retentionHours, heard.storeScope.retentionHours);
    TEST_ASSERT_EQUAL_UINT8(store.windowEighths, heard.storeScope.windowEighths);
    TEST_ASSERT_EQUAL_UINT16(store.storeSize, heard.storeScope.storeSize);
    TEST_ASSERT_EQUAL_UINT32(summary.count(), heard.count);
    TEST_ASSERT_TRUE(summary.checksum() == heard.checksum);
    TEST_ASSERT_EQUAL_UINT(summary.sketch().serializedSize(), heard.sketch.serializedSize());
}

void test_aZeroShortIdIsRefusedBothWays()
{
    std::vector<Element> ids = someIds(3);
    ids[1] = 0;

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_FALSE(sfppsr::buildItemRequest(ids, msg));

    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(someIds(3), msg));
    msg.sr_short_ids[1] = 0;
    ShortIdList wanted;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, wanted));
}

void test_anEmptyOrOverfullIdListIsRefused()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_FALSE(sfppsr::buildItemRequest(std::vector<Element>(), msg));
    TEST_ASSERT_FALSE(sfppsr::buildItemRequest(someIds(sfppsr::kMaxShortIds + 1), msg));
}

void test_aFragmentPastItsTotalIsRefused()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_FALSE(sfppsr::buildEnumProvide(someIds(3), 5, 5, msg));
    TEST_ASSERT_FALSE(sfppsr::buildEnumProvide(someIds(3), 0, 0, msg));

    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide(someIds(3), 1, 3, msg));
    msg.sr_frame = 3 | 3 << 8; // index == total
    ShortIdList page;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, page));
}

// Neither adverts, requests nor listings carry a root, and one that does (an older layout) is refused.
void test_sr_messages_carry_no_root_and_one_that_does_is_refused()
{
    meshtastic_StoreForwardPlusPlus advert, request, listing;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), advert));
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(someIds(2), request));
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide(someIds(2), 0, 1, listing));
    TEST_ASSERT_EQUAL_UINT(0, advert.root_hash.size);
    TEST_ASSERT_EQUAL_UINT(0, request.root_hash.size);
    TEST_ASSERT_EQUAL_UINT(0, listing.root_hash.size);

    Advert heard;
    ShortIdList ids;
    TEST_ASSERT_TRUE(sfppsr::parseWindowAdvert(advert, heard));
    TEST_ASSERT_TRUE(sfppsr::parseShortIds(request, ids));
    advert.root_hash.size = 4;
    request.root_hash.size = 4;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(advert, heard));
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(request, ids));
}

// An advert in the version 1 layout (with a root) is refused, as is its version alone.
void test_version_one_advert_is_refused()
{
    sfppsr::AdvertScope old = aStoreScope();
    old.version = 1;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(old, summaryOf(0, 4), msg));
    Advert heard;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));
}

void test_fieldsBelongingToAnotherTypeAreRefused()
{
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg));
    msg.sr_short_ids_count = 1;
    msg.sr_short_ids[0] = 5;
    Advert heard;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, heard));

    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(someIds(2), msg));
    msg.sr_checksum = 99;
    ShortIdList wanted;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, wanted));
}

// The encoded Data around an SF++ body once signed: portnum, payload, the bitfield every originated
// packet carries, and the 64-byte signature, plus the packet header.
static size_t signedPacketBytes(const meshtastic_StoreForwardPlusPlus &msg)
{
    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    data.payload.size =
        pb_encode_to_bytes(data.payload.bytes, sizeof(data.payload.bytes), &meshtastic_StoreForwardPlusPlus_msg, &msg);
    data.has_bitfield = true;
    data.bitfield = 0xFF;
    data.xeddsa_signature.size = XEDDSA_SIGNATURE_SIZE;
    size_t size = 0;
    TEST_ASSERT_TRUE(pb_get_encoded_size(&size, &meshtastic_Data_msg, &data));
    return size + MESHTASTIC_HEADER_LENGTH;
}

// The largest advert this node sends and its fullest listing page, every optional field at its widest,
// still fit one LoRa frame once signed; one more sketch slot would not.
void test_largest_advert_and_fullest_listing_page_fit_signed()
{
    const size_t capacity = sfppsr::maxAdvertCapacity();
    TEST_ASSERT_TRUE(capacity >= 4);
    sfppsr::AdvertScope scope = aStoreScope();
    scope.storeSize = UINT32_MAX;
    scope.pacingCode = 7;
    meshtastic_StoreForwardPlusPlus advert;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(scope, summaryOf(0, 64, capacity), advert, 0xFFFFu, 0x7Fu, 0xFFFFu, UINT32_MAX));
    advert.sr_count = UINT32_MAX;
    advert.sr_checksum = UINT64_MAX;
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(MAX_LORA_PAYLOAD_LEN, signedPacketBytes(advert));
    TEST_ASSERT_TRUE(
        sfppsr::buildWindowAdvert(scope, summaryOf(0, 64, capacity + 1), advert, 0xFFFFu, 0x7Fu, 0xFFFFu, UINT32_MAX));
    advert.sr_count = UINT32_MAX;
    advert.sr_checksum = UINT64_MAX;
    TEST_ASSERT_GREATER_THAN_UINT32(MAX_LORA_PAYLOAD_LEN, signedPacketBytes(advert));

    portduino_config.sfpp_max_ids_per_frame = sfppsr::kMaxShortIds;
    const std::vector<Element> ids(sfppwire::maxShortIdsPerFrame(sfppWireLimits()), 0xFFFFFFFFu);
    meshtastic_StoreForwardPlusPlus page;
    TEST_ASSERT_TRUE(sfppsr::buildEnumProvide(ids, 254, 255, page, sfppframe::kMaxAgeS, 0xFFFFu));
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(MAX_LORA_PAYLOAD_LEN, signedPacketBytes(page));
}

// The sender's limits clamp in one place: body 48..166 bytes, short IDs 4..40 and then the signed
// page ceiling. The defaults are the widest values; parsing is not narrowed by any of this.
void test_wire_limits_clamp_the_sender_not_the_parser()
{
    const sfppwire::WireLimits defaults;
    TEST_ASSERT_EQUAL_UINT32(sfppwire::kMaxFrameBodyBytes, (uint32_t)defaults.itemBodyMax);
    TEST_ASSERT_EQUAL_UINT32(sfppwire::kMaxShortIds, (uint32_t)defaults.maxIdsPerFrame);
    TEST_ASSERT_EQUAL_UINT32(166, (uint32_t)sfppwire::maxFrameBodyBytes(defaults));

    TEST_ASSERT_EQUAL_UINT32(48, (uint32_t)sfppwire::maxFrameBodyBytes({0, 40}));
    TEST_ASSERT_EQUAL_UINT32(48, (uint32_t)sfppwire::maxFrameBodyBytes({47, 40}));
    TEST_ASSERT_EQUAL_UINT32(48, (uint32_t)sfppwire::maxFrameBodyBytes({48, 40}));
    TEST_ASSERT_EQUAL_UINT32(166, (uint32_t)sfppwire::maxFrameBodyBytes({166, 40}));
    TEST_ASSERT_EQUAL_UINT32(166, (uint32_t)sfppwire::maxFrameBodyBytes({167, 40}));
    TEST_ASSERT_EQUAL_UINT32(166, (uint32_t)sfppwire::maxFrameBodyBytes({SIZE_MAX, 40}));

    TEST_ASSERT_EQUAL_UINT32(4, (uint32_t)sfppwire::maxShortIdsPerFrame({166, 0}));
    TEST_ASSERT_EQUAL_UINT32(4, (uint32_t)sfppwire::maxShortIdsPerFrame({166, 4}));
    TEST_ASSERT_EQUAL_UINT32(8, (uint32_t)sfppwire::maxShortIdsPerFrame({166, 8}));
    const size_t pageCeiling = sfppwire::maxShortIdsPerFrame({166, sfppwire::kMaxShortIds});
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(4, (uint32_t)pageCeiling);
    TEST_ASSERT_LESS_THAN_UINT32(40, (uint32_t)pageCeiling);
    TEST_ASSERT_EQUAL_UINT32(pageCeiling, (uint32_t)sfppwire::maxShortIdsPerFrame({166, 1000}));
}

// The signed-body ceilings follow the current ItemBodyMax instead of a cache from a previous value.
void test_body_limits_are_not_cached()
{
    portduino_config.sfpp_item_body_max = sfppwire::kMinFrameBodyBytes;
    const size_t smallBody = sfppwire::maxFrameBodyBytes(sfppWireLimits());
    const size_t smallCapacity = sfppsr::maxAdvertCapacity(smallBody);
    const size_t smallPage = sfppwire::maxShortIdsPerFrame(sfppWireLimits());

    portduino_config.sfpp_item_body_max = sfppwire::kMaxFrameBodyBytes;
    const size_t fullBody = sfppwire::maxFrameBodyBytes(sfppWireLimits());
    const size_t fullCapacity = sfppsr::maxAdvertCapacity(fullBody);
    const size_t fullPage = sfppwire::maxShortIdsPerFrame(sfppWireLimits());

    TEST_ASSERT_TRUE(smallCapacity <= fullCapacity);
    TEST_ASSERT_TRUE(smallPage <= fullPage);
    TEST_ASSERT_EQUAL_UINT32(smallCapacity, (uint32_t)sfppsr::maxAdvertCapacity(smallBody));
    TEST_ASSERT_EQUAL_UINT32(fullCapacity, (uint32_t)sfppsr::maxAdvertCapacity(fullBody));
}

// --- Client request and request-done codec ---

static bool aClientRequestParses(const meshtastic_StoreForwardPlusPlus &msg)
{
    ClientRequest out;
    return sfppsr::parseClientRequest(msg, out);
}

static bool aRequestDoneParses(const meshtastic_StoreForwardPlusPlus &msg)
{
    RequestDone out;
    return sfppsr::parseRequestDone(msg, out);
}

void test_client_request_window_round_trips()
{
    ClientRequest request;
    request.requestId = 7;
    request.sinceS = 3600;
    request.maxItems = 20;
    request.cursor = 0x12345678;

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildClientRequest(request, msg));
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_CLIENT_REQUEST, msg.sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(0, msg.sr_version);
    TEST_ASSERT_EQUAL_UINT32(0, msg.root_hash.size);
    TEST_ASSERT_EQUAL_UINT32(0, msg.bucket);
    TEST_ASSERT_EQUAL_UINT32(0, msg.content_class);

    ClientRequest heard;
    TEST_ASSERT_TRUE(sfppsr::parseClientRequest(msg, heard));
    TEST_ASSERT_EQUAL_UINT32(7, heard.requestId);
    TEST_ASSERT_EQUAL_UINT32(3600, heard.sinceS);
    TEST_ASSERT_EQUAL_UINT32(20, heard.maxItems);
    TEST_ASSERT_EQUAL_UINT32(0x12345678, heard.cursor);
    TEST_ASSERT_FALSE(heard.specific);
    TEST_ASSERT_EQUAL_UINT32(sfppsr::kTextClass, heard.scope.contentClass);
}

void test_client_request_specific_round_trips()
{
    ClientRequest request;
    request.requestId = 3;
    request.specific = true;
    request.from = 0x11112222;
    request.id = 0x33445566;

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildClientRequest(request, msg));
    TEST_ASSERT_EQUAL_UINT32(0x11112222, msg.encapsulated_from);
    TEST_ASSERT_EQUAL_UINT32(0x33445566, msg.encapsulated_id);
    TEST_ASSERT_EQUAL_UINT32(0, msg.since_s);
    TEST_ASSERT_EQUAL_UINT32(0, msg.max_items);
    TEST_ASSERT_EQUAL_UINT32(0, msg.cursor);

    ClientRequest heard;
    TEST_ASSERT_TRUE(sfppsr::parseClientRequest(msg, heard));
    TEST_ASSERT_TRUE(heard.specific);
    TEST_ASSERT_EQUAL_UINT32(0x11112222, heard.from);
    TEST_ASSERT_EQUAL_UINT32(0x33445566, heard.id);
}

// A specific request is refused when it also carries a window field; a window request is refused
// when it also carries one half of an (from, id) pair.
void test_client_request_refuses_mixed_window_and_specific_fields()
{
    ClientRequest request;
    request.requestId = 1;
    request.specific = true;
    request.from = 0x10;
    request.id = 0x20;
    request.sinceS = 1;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_FALSE(sfppsr::buildClientRequest(request, msg));

    ClientRequest window;
    window.requestId = 1;
    window.sinceS = 1;
    TEST_ASSERT_TRUE(sfppsr::buildClientRequest(window, msg));
    msg.encapsulated_from = 0x10;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
}

// Only text is archived, so a client request naming another class is refused both ways.
void test_client_request_refuses_a_non_text_class()
{
    ClientRequest request;
    request.requestId = 1;
    request.scope.contentClass = 4;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_FALSE(sfppsr::buildClientRequest(request, msg));

    ClientRequest text;
    text.requestId = 1;
    TEST_ASSERT_TRUE(sfppsr::buildClientRequest(text, msg));
    msg.content_class = 4;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
}

// Every set-reconciliation, advert or item field is refused on a client request.
void test_client_request_refuses_set_fields()
{
    ClientRequest request;
    request.requestId = 1;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildClientRequest(request, msg));

    msg.sr_version = sfppsr::kDerivationVersion;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.sr_version = 0;
    msg.scope = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.scope = 0;
    msg.bucket = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.bucket = 0;
    msg.sr_short_ids_count = 1;
    msg.sr_short_ids[0] = 7;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.sr_short_ids_count = 0;
    msg.message.size = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.message.size = 0;
    msg.archived_classes = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.archived_classes = 0;
    msg.signature_overhead = 66;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.signature_overhead = 0;
    msg.age = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.age = 0;
    msg.frame = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.frame = 0;
    msg.origin_verified = true;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.origin_verified = false;
    msg.message_hash.size = 16;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.message_hash.size = 0;
    msg.root_hash.size = 16;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.root_hash.size = 0;
    msg.encapsulated_to = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.encapsulated_to = 0;

    // The answer's counters do not belong on the request.
    msg.served = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
    msg.served = 0;
    msg.retry_after_s = 1;
    TEST_ASSERT_FALSE(aClientRequestParses(msg));
}

void test_request_done_round_trips()
{
    RequestDone done;
    done.requestId = 9;
    done.served = 20;
    done.deferred = 2;
    done.remaining = 30;
    done.cursor = 0x42;
    done.retryAfterS = 60;

    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildRequestDone(done, msg));
    TEST_ASSERT_EQUAL(meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE, msg.sfpp_message_type);
    TEST_ASSERT_EQUAL_UINT32(0, msg.sr_version);

    RequestDone heard;
    TEST_ASSERT_TRUE(sfppsr::parseRequestDone(msg, heard));
    TEST_ASSERT_EQUAL_UINT32(9, heard.requestId);
    TEST_ASSERT_EQUAL_UINT32(20, heard.served);
    TEST_ASSERT_EQUAL_UINT32(2, heard.deferred);
    TEST_ASSERT_EQUAL_UINT32(30, heard.remaining);
    TEST_ASSERT_EQUAL_UINT32(0x42, heard.cursor);
    TEST_ASSERT_EQUAL_UINT32(60, heard.retryAfterS);
}

// The answer never carries the request's window or specific fields.
void test_request_done_refuses_client_request_fields()
{
    RequestDone done;
    done.requestId = 1;
    meshtastic_StoreForwardPlusPlus msg;
    TEST_ASSERT_TRUE(sfppsr::buildRequestDone(done, msg));

    msg.since_s = 1;
    TEST_ASSERT_FALSE(aRequestDoneParses(msg));
    msg.since_s = 0;
    msg.max_items = 1;
    TEST_ASSERT_FALSE(aRequestDoneParses(msg));
    msg.max_items = 0;
    msg.encapsulated_from = 1;
    TEST_ASSERT_FALSE(aRequestDoneParses(msg));
    msg.encapsulated_from = 0;
    msg.encapsulated_id = 1;
    TEST_ASSERT_FALSE(aRequestDoneParses(msg));
    msg.encapsulated_id = 0;
    msg.content_class = 1;
    TEST_ASSERT_FALSE(aRequestDoneParses(msg));
}

// A set-reconciliation message refuses every client field, so the two readers cannot overlap.
void test_set_types_refuse_client_fields()
{
    meshtastic_StoreForwardPlusPlus msg;
    ShortIdList ids;
    TEST_ASSERT_TRUE(sfppsr::buildItemRequest(someIds(2), msg));
    msg.request_id = 1;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, ids));
    msg.request_id = 0;
    msg.since_s = 1;
    TEST_ASSERT_FALSE(sfppsr::parseShortIds(msg, ids));

    Advert advert;
    TEST_ASSERT_TRUE(sfppsr::buildWindowAdvert(aStoreScope(), summaryOf(0, 4), msg));
    msg.request_id = 1;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, advert));
    msg.request_id = 0;
    msg.cursor = 1;
    TEST_ASSERT_FALSE(sfppsr::parseWindowAdvert(msg, advert));

    Scope scope;
    TEST_ASSERT_TRUE(sfppsr::buildEnumRequest(msg));
    msg.deferred = 1;
    TEST_ASSERT_FALSE(sfppsr::parseScope(msg, scope));
}

// The legacy placeholder is only the refusal when it carries the set-reconciliation scope; a client
// REQUEST_DONE with the same type number is not mistaken for one.
void test_legacy_refusal_needs_the_set_scope()
{
    meshtastic_StoreForwardPlusPlus msg = meshtastic_StoreForwardPlusPlus_init_default;
    msg.sfpp_message_type = meshtastic_StoreForwardPlusPlus_SFPP_message_type_REQUEST_DONE;
    msg.sr_version = sfppsr::kDerivationVersion;
    TEST_ASSERT_TRUE(sfppsr::isLegacyRefusal(msg));

    msg.request_id = 1;
    TEST_ASSERT_FALSE(sfppsr::isLegacyRefusal(msg));
    msg.request_id = 0;
    msg.sr_version = 0;
    TEST_ASSERT_FALSE(sfppsr::isLegacyRefusal(msg));

    RequestDone done;
    done.requestId = 1;
    TEST_ASSERT_TRUE(sfppsr::buildRequestDone(done, msg));
    TEST_ASSERT_FALSE(sfppsr::isLegacyRefusal(msg));
}

// --- The SF++ mode on the released store_forward fields ---

// The mode is read from enabled/is_server/heartbeat, and a node without a store never offers more
// than Listen. Heartbeat is the only bit between Collect and Archive.
void test_mode_maps_the_released_fields()
{
    using sfppmode::Mode;
    TEST_ASSERT_EQUAL(Mode::Off, sfppmode::fromConfig(false, false, false, true));
    TEST_ASSERT_EQUAL(Mode::Off, sfppmode::fromConfig(false, true, true, true));

    TEST_ASSERT_EQUAL(Mode::Listen, sfppmode::fromConfig(true, false, false, true));
    TEST_ASSERT_EQUAL(Mode::Listen, sfppmode::fromConfig(true, false, true, true));
    TEST_ASSERT_EQUAL(Mode::Collect, sfppmode::fromConfig(true, true, false, true));
    TEST_ASSERT_EQUAL(Mode::Archive, sfppmode::fromConfig(true, true, true, true));

    TEST_ASSERT_EQUAL(Mode::Listen, sfppmode::fromConfig(true, true, true, false));
    TEST_ASSERT_EQUAL(Mode::Listen, sfppmode::fromConfig(true, true, false, false));

    TEST_ASSERT_EQUAL_STRING("off", sfppmode::name(Mode::Off));
    TEST_ASSERT_EQUAL_STRING("listen", sfppmode::name(Mode::Listen));
    TEST_ASSERT_EQUAL_STRING("collect", sfppmode::name(Mode::Collect));
    TEST_ASSERT_EQUAL_STRING("archive", sfppmode::name(Mode::Archive));
}

void setup()
{
    UNITY_BEGIN();

    // Round trips
    RUN_TEST(test_anAdvertResolvesADifferenceAfterTheRoundTrip);
    RUN_TEST(test_anEnumProvideCarriesItsFramePosition);
    RUN_TEST(test_aSingleFrameSpendsNoFrameField);
    RUN_TEST(test_anEnumRequestIsScopeOnly);
    RUN_TEST(test_requests_and_listings_carry_no_bucket);
    RUN_TEST(test_version_one_request_is_refused);

    // Overloading guard
    RUN_TEST(test_aSetReconciliationMessageMayNotCarryAnObjectHash);
    RUN_TEST(test_retiredTypesAreRefused);
    RUN_TEST(test_aMessageCarryingSetFieldsIsRecognisable);
    RUN_TEST(test_theWrongTypeIsNeverParsedAsAnother);

    // Malformed input
    RUN_TEST(test_aTruncatedSketchIsRefusedRatherThanDecoded);
    RUN_TEST(test_aSketchOverTheCapacityBoundIsRefused);
    RUN_TEST(test_anOversizedSketchIsNeverBuilt);
    RUN_TEST(test_aZeroShortIdIsRefusedBothWays);
    RUN_TEST(test_anEmptyOrOverfullIdListIsRefused);
    RUN_TEST(test_aFragmentPastItsTotalIsRefused);
    RUN_TEST(test_sr_messages_carry_no_root_and_one_that_does_is_refused);
    RUN_TEST(test_version_one_advert_is_refused);
    RUN_TEST(test_fieldsBelongingToAnotherTypeAreRefused);

    // Packed advert scope
    RUN_TEST(test_scope_packs_the_23_bit_layout);
    RUN_TEST(test_scope_version_zero_is_invalid);
    RUN_TEST(test_scope_retention_and_window_ranges);
    RUN_TEST(test_anUnknownScopeVersionIsRefused);
    RUN_TEST(test_store_size_minifloat_is_exact_to_fifteen);
    RUN_TEST(test_store_size_minifloat_steps_to_the_largest_code);
    RUN_TEST(test_pacing_class_rounds_the_interval_up);
    RUN_TEST(test_signature_overhead_round_trips_and_only_narrows);
    RUN_TEST(test_advert_only_fields_are_refused_elsewhere);
    RUN_TEST(test_previous_versions_are_refused);
    RUN_TEST(test_content_class_is_absent_for_text_and_round_trips);
    RUN_TEST(test_advert_request_round_trips_its_class);
    RUN_TEST(test_listing_page_carries_its_youngest_age);
    RUN_TEST(test_largest_advert_sketch_fits_one_payload);
    RUN_TEST(test_advert_scope_round_trips_in_field_nine);
    RUN_TEST(test_legacy_bucket_advert_is_not_parseable);
    RUN_TEST(test_largest_advert_and_fullest_listing_page_fit_signed);
    RUN_TEST(test_wire_limits_clamp_the_sender_not_the_parser);
    RUN_TEST(test_body_limits_are_not_cached);

    // Client request and request-done codec
    RUN_TEST(test_client_request_window_round_trips);
    RUN_TEST(test_client_request_specific_round_trips);
    RUN_TEST(test_client_request_refuses_mixed_window_and_specific_fields);
    RUN_TEST(test_client_request_refuses_a_non_text_class);
    RUN_TEST(test_client_request_refuses_set_fields);
    RUN_TEST(test_request_done_round_trips);
    RUN_TEST(test_request_done_refuses_client_request_fields);
    RUN_TEST(test_set_types_refuse_client_fields);
    RUN_TEST(test_legacy_refusal_needs_the_set_scope);

    // The SF++ mode on the released store_forward fields
    RUN_TEST(test_mode_maps_the_released_fields);

    exit(UNITY_END());
}

void loop() {}
