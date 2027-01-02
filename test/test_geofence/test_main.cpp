// GeofenceModule waypoint preferences and packet handling.
//
// Why: a fence is a safety feature; dropping or inventing a local preference changes when
// alerts fire.
// Regression guarded: a remote waypoint overwriting local fence preferences.

#include "TestUtil.h"
#include "meshUtils.h"
#include "modules/GeofenceModule.h"
#include <pb_encode.h>
#include <unity.h>

// These cover pure geofence helpers without device globals or a fake clock.
// Store and notification plumbing are not covered here.

using Crossing = GeofenceModule::Crossing;

// 0.001 deg of longitude at the equator is ~111 m; 0.001 deg = 10000 in degrees x 1e-7 units.
static const int32_t kLon111m = 10000;

static void test_insideRadius_centreIsInside()
{
    TEST_ASSERT_TRUE(GeofenceModule::insideRadius(123456, 654321, 123456, 654321, 10));
}

static void test_insideRadius_withinRadius()
{
    // ~111 m east of the centre, radius 200 m -> inside.
    TEST_ASSERT_TRUE(GeofenceModule::insideRadius(0, kLon111m, 0, 0, 200));
}

static void test_insideRadius_outsideRadius()
{
    // ~111 m east of the centre, radius 50 m -> outside.
    TEST_ASSERT_FALSE(GeofenceModule::insideRadius(0, kLon111m, 0, 0, 50));
}

static void test_insideRadius_zeroRadiusNeverInside()
{
    // radius 0 means "no circle" -> never inside, even exactly at the centre.
    TEST_ASSERT_FALSE(GeofenceModule::insideRadius(123456, 654321, 123456, 654321, 0));
}

static meshtastic_BoundingBox makeBox()
{
    meshtastic_BoundingBox box = meshtastic_BoundingBox_init_zero;
    box.longitude_west_i = -1000;
    box.latitude_south_i = -2000;
    box.longitude_east_i = 1000;
    box.latitude_north_i = 2000;
    return box;
}

static void test_insideBox_centreInside()
{
    TEST_ASSERT_TRUE(GeofenceModule::insideBox(0, 0, makeBox()));
}

static void test_insideBox_edgesInclusive()
{
    meshtastic_BoundingBox box = makeBox();
    TEST_ASSERT_TRUE(GeofenceModule::insideBox(box.latitude_north_i, box.longitude_east_i, box));
    TEST_ASSERT_TRUE(GeofenceModule::insideBox(box.latitude_south_i, box.longitude_west_i, box));
}

static void test_insideBox_outsideLat()
{
    TEST_ASSERT_FALSE(GeofenceModule::insideBox(2001, 0, makeBox()));
}

static void test_insideBox_outsideLon()
{
    TEST_ASSERT_FALSE(GeofenceModule::insideBox(0, 1001, makeBox()));
}

static void test_inside_circleOnly()
{
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.latitude_i = 0;
    wp.longitude_i = 0;
    wp.geofence_radius = 200;
    wp.has_bounding_box = false;
    TEST_ASSERT_TRUE(GeofenceModule::inside(wp, 0, kLon111m));
    TEST_ASSERT_FALSE(GeofenceModule::inside(wp, 0, kLon111m * 4)); // ~444 m east
}

static void test_inside_boxOnly()
{
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.geofence_radius = 0;
    wp.has_bounding_box = true;
    wp.bounding_box = makeBox();
    TEST_ASSERT_TRUE(GeofenceModule::inside(wp, 0, 0));
    TEST_ASSERT_FALSE(GeofenceModule::inside(wp, 5000, 0));
}

static void test_inside_eitherShapeCounts()
{
    // Circle is tiny (point far from centre is outside it) but the box still contains the point.
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.geofence_radius = 1; // 1 m circle
    wp.has_bounding_box = true;
    wp.bounding_box = makeBox();
    TEST_ASSERT_TRUE(GeofenceModule::inside(wp, 1500, 0)); // outside circle, inside box
}

static void test_inside_noGeofenceNeverInside()
{
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.geofence_radius = 0;
    wp.has_bounding_box = false;
    TEST_ASSERT_FALSE(GeofenceModule::inside(wp, 0, 0));
    TEST_ASSERT_FALSE(GeofenceModule::hasGeofence(wp));
}

static meshtastic_Waypoint makeNotifyingWaypoint()
{
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    return wp;
}

static void test_shouldTrack_circleWithCentre()
{
    meshtastic_Waypoint wp = makeNotifyingWaypoint();
    wp.geofence_radius = 100;
    wp.has_latitude_i = true;
    wp.has_longitude_i = true;
    TEST_ASSERT_TRUE(GeofenceModule::shouldTrack(wp, WAYPOINT_NOTIFY_ENTER, 0));
}

static void test_shouldTrack_circleWithoutCentreRejected()
{
    meshtastic_Waypoint wp = makeNotifyingWaypoint();
    wp.geofence_radius = 100; // circle needs a centre
    wp.has_latitude_i = false;
    wp.has_longitude_i = false;
    TEST_ASSERT_FALSE(GeofenceModule::shouldTrack(wp, WAYPOINT_NOTIFY_ENTER, 0));
}

static void test_shouldTrack_boxOnlyWithoutCentreAccepted()
{
    // A box-only geofence carries absolute corners, so it needs no waypoint centre.
    meshtastic_Waypoint wp = makeNotifyingWaypoint();
    wp.geofence_radius = 0;
    wp.has_bounding_box = true;
    wp.bounding_box = makeBox();
    wp.has_latitude_i = false;
    wp.has_longitude_i = false;
    TEST_ASSERT_TRUE(GeofenceModule::shouldTrack(wp, WAYPOINT_NOTIFY_ENTER, 0));
}

static void test_shouldTrack_noGeofenceRejected()
{
    meshtastic_Waypoint wp = makeNotifyingWaypoint(); // notify set, but no geofence shape
    TEST_ASSERT_FALSE(GeofenceModule::shouldTrack(wp, WAYPOINT_NOTIFY_ENTER, 0));
}

static void test_shouldTrack_noLocalPreferencesRejected()
{
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.geofence_radius = 100;
    wp.has_latitude_i = true;
    wp.has_longitude_i = true;
    wp.notify_on_enter = true;
    wp.notify_on_exit = true;
    TEST_ASSERT_FALSE(GeofenceModule::shouldTrack(wp, 0, 0));
}

static void test_shouldTrack_expiredRejectedButLiveAccepted()
{
    meshtastic_Waypoint wp = makeNotifyingWaypoint();
    wp.geofence_radius = 100;
    wp.has_latitude_i = true;
    wp.has_longitude_i = true;
    wp.expire = 1000;
    TEST_ASSERT_FALSE(GeofenceModule::shouldTrack(wp, WAYPOINT_NOTIFY_ENTER, 2000)); // expire <= now -> expired
    TEST_ASSERT_TRUE(GeofenceModule::shouldTrack(wp, WAYPOINT_NOTIFY_ENTER, 500));   // expire > now -> live
    TEST_ASSERT_TRUE(GeofenceModule::shouldTrack(wp, WAYPOINT_NOTIFY_ENTER, 0));     // no clock -> treat as live
}

static meshtastic_Waypoint makeWireNotificationWaypoint()
{
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.notify_on_enter = true;
    wp.notify_on_exit = true;
    wp.notify_favorites_only = true;
    return wp;
}

static void test_localWaypointInitializesPreferencesFromWireFields()
{
    const meshtastic_Waypoint wp = makeWireNotificationWaypoint();
    const uint8_t preferences = WaypointStore::mergeNotificationPreferences(true, false, 0, wp);
    TEST_ASSERT_EQUAL_UINT8(WAYPOINT_NOTIFY_ENTER | WAYPOINT_NOTIFY_EXIT | WAYPOINT_NOTIFY_FAVORITES_ONLY, preferences);
}

static void test_newRemoteWaypointIgnoresWirePreferences()
{
    const meshtastic_Waypoint wp = makeWireNotificationWaypoint();
    TEST_ASSERT_EQUAL_UINT8(0, WaypointStore::mergeNotificationPreferences(false, false, 0, wp));
}

static void test_remoteWaypointUpdatePreservesLocalPreferences()
{
    meshtastic_Waypoint wp = makeWireNotificationWaypoint();
    wp.notify_on_enter = false;
    const uint8_t existing = WAYPOINT_NOTIFY_ENTER | WAYPOINT_NOTIFY_FAVORITES_ONLY;
    TEST_ASSERT_EQUAL_UINT8(existing, WaypointStore::mergeNotificationPreferences(false, true, existing, wp));
}

static void test_storedWaypoint_clearsWirePreferences()
{
    meshtastic_Waypoint wp = makeWireNotificationWaypoint();
    WaypointStore::clearWireNotificationPreferences(wp);
    TEST_ASSERT_FALSE(wp.notify_on_enter);
    TEST_ASSERT_FALSE(wp.notify_on_exit);
    TEST_ASSERT_FALSE(wp.notify_favorites_only);
}

static void test_first_sighting_no_notification()
{
    // First sighting only baselines, regardless of inside state or notify flags.
    TEST_ASSERT_TRUE(GeofenceModule::classify(true, false, true, true, true) == Crossing::None);
    TEST_ASSERT_TRUE(GeofenceModule::classify(true, false, false, true, true) == Crossing::None);
}

static void test_classify_noTransitionNeverNotifies()
{
    TEST_ASSERT_TRUE(GeofenceModule::classify(false, true, true, true, true) == Crossing::None);
    TEST_ASSERT_TRUE(GeofenceModule::classify(false, false, false, true, true) == Crossing::None);
}

static void test_classify_enterFiresOnlyWhenEnabled()
{
    TEST_ASSERT_TRUE(GeofenceModule::classify(false, false, true, true, false) == Crossing::Enter);
    TEST_ASSERT_TRUE(GeofenceModule::classify(false, false, true, false, false) == Crossing::None);
}

static void test_classify_exitFiresOnlyWhenEnabled()
{
    TEST_ASSERT_TRUE(GeofenceModule::classify(false, true, false, false, true) == Crossing::Exit);
    TEST_ASSERT_TRUE(GeofenceModule::classify(false, true, false, false, false) == Crossing::None);
}

// --- Privacy zones: a local-only waypoint that holds our own position down ---

static const NodeNum kUs = 0x1111AAAA;
static const NodeNum kThem = 0x2222BBBB;

static StoredWaypoint makeZone(uint32_t id, uint32_t precision, uint32_t radius, NodeNum creator, bool localOnly)
{
    StoredWaypoint entry;
    entry.waypoint = meshtastic_Waypoint_init_zero;
    entry.waypoint.id = id;
    entry.waypoint.has_latitude_i = true;
    entry.waypoint.has_longitude_i = true;
    entry.waypoint.geofence_radius = radius;
    entry.waypoint.local_only = localOnly;
    entry.waypoint.has_inside_position_precision = true;
    entry.waypoint.inside_position_precision = precision;
    entry.creatorNodeNum = creator;
    return entry;
}

static void test_isPrivacyZone_acceptsOurOwnLocalOnlyZone()
{
    StoredWaypoint z = makeZone(1, 13, 200, kUs, true);
    TEST_ASSERT_TRUE(GeofenceModule::isPrivacyZone(z.waypoint, z.creatorNodeNum, kUs));
}

static void test_isPrivacyZone_rejectsWaypointFromTheMesh()
{
    // Same payload, but authored elsewhere: a remote node must not be able to mute our position.
    StoredWaypoint z = makeZone(1, 13, 200, kThem, true);
    TEST_ASSERT_FALSE(GeofenceModule::isPrivacyZone(z.waypoint, z.creatorNodeNum, kUs));
}

static void test_isPrivacyZone_rejectsSharedWaypoint()
{
    StoredWaypoint z = makeZone(1, 13, 200, kUs, false);
    TEST_ASSERT_FALSE(GeofenceModule::isPrivacyZone(z.waypoint, z.creatorNodeNum, kUs));
}

static void test_isPrivacyZone_rejectsZoneWithoutPrecision()
{
    StoredWaypoint z = makeZone(1, 13, 200, kUs, true);
    z.waypoint.has_inside_position_precision = false;
    TEST_ASSERT_FALSE(GeofenceModule::isPrivacyZone(z.waypoint, z.creatorNodeNum, kUs));
}

static void test_isPrivacyZone_rejectsZoneWithoutGeometry()
{
    StoredWaypoint z = makeZone(1, 13, 0, kUs, true);
    TEST_ASSERT_FALSE(GeofenceModule::isPrivacyZone(z.waypoint, z.creatorNodeNum, kUs));
}

static void test_resolvePrivacy_insideClampsToZonePrecision()
{
    std::deque<StoredWaypoint> wps{makeZone(1, 13, 200, kUs, true)};
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, 0, true, 0));
}

static void test_resolvePrivacy_outsideLeavesPrecisionAlone()
{
    // ~111 m east of a 50 m zone.
    std::deque<StoredWaypoint> wps{makeZone(1, 13, 50, kUs, true)};
    TEST_ASSERT_EQUAL_UINT32(POSITION_PRIVACY_CLAMP_NONE,
                             GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, kLon111m, true, 0));
}

static void test_resolvePrivacy_mostRestrictiveZoneWins()
{
    std::deque<StoredWaypoint> wps{makeZone(1, 16, 400, kUs, true), makeZone(2, 11, 400, kUs, true)};
    TEST_ASSERT_EQUAL_UINT32(11, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, 0, true, 0));
}

static void test_resolvePrivacy_zeroPrecisionWithholdsPosition()
{
    std::deque<StoredWaypoint> wps{makeZone(1, 0, 200, kUs, true)};
    TEST_ASSERT_EQUAL_UINT32(0, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, 0, true, 0));
}

static void test_resolvePrivacy_noFixFailsClosed()
{
    // Far outside the zone, but with no fix we cannot prove that, so the zone still applies.
    std::deque<StoredWaypoint> wps{makeZone(1, 13, 50, kUs, true)};
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, kLon111m * 100, false, 0));
}

static void test_resolvePrivacy_noFixWithNoZonesLeavesPrecisionAlone()
{
    std::deque<StoredWaypoint> wps;
    TEST_ASSERT_EQUAL_UINT32(POSITION_PRIVACY_CLAMP_NONE, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, 0, false, 0));
}

static void test_resolvePrivacy_exitMarginHoldsUsInside()
{
    // 111 m east of a 50 m zone: outside bare, inside once a 100 m exit margin is applied.
    std::deque<StoredWaypoint> wps{makeZone(1, 13, 50, kUs, true)};
    TEST_ASSERT_EQUAL_UINT32(POSITION_PRIVACY_CLAMP_NONE,
                             GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, kLon111m, true, 0));
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, kLon111m, true, 100));
}

static void test_resolvePrivacy_zoneAtNullIslandStillResolves()
{
    // resolvePrivacyPrecision itself is pure; the null-island guard lives in evaluateOurPosition. Pin the pure
    // behaviour so the guard cannot be quietly moved here and change what "no fix" means.
    std::deque<StoredWaypoint> wps{makeZone(1, 13, 200, kUs, true)};
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, 0, true, 0));
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, 0, false, 0));
}

static void test_resolvePrivacy_marginNeverRevivesAShapelessZone()
{
    // radius 0 means "no circle"; the margin must not turn it into one.
    std::deque<StoredWaypoint> wps{makeZone(1, 13, 0, kUs, true)};
    TEST_ASSERT_EQUAL_UINT32(POSITION_PRIVACY_CLAMP_NONE, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 0, 0, true, 100));
}

// --- Exit hysteresis: tighter at once, looser only after the dwell ---

static constexpr uint32_t kDwellMs = 60 * 1000;

static void test_privacyClamp_tighterAppliesAtOnce()
{
    GeofenceModule::PrivacyDwell dwell;
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::nextPrivacyClamp(POSITION_PRIVACY_CLAMP_NONE, 13, 5000, dwell));
    TEST_ASSERT_EQUAL_UINT32(0, GeofenceModule::nextPrivacyClamp(13, 0, 6000, dwell));
    TEST_ASSERT_FALSE(dwell.pending);
}

static void test_privacyClamp_dwellCountsFromTheFirstFixOutside()
{
    // Fixes a minute or more apart: the first one outside must not end the dwell just because the last one inside
    // was long ago.
    GeofenceModule::PrivacyDwell dwell;
    const uint32_t firstOutside = 61000;
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::nextPrivacyClamp(13, POSITION_PRIVACY_CLAMP_NONE, firstOutside, dwell));
    TEST_ASSERT_EQUAL_UINT32(
        13, GeofenceModule::nextPrivacyClamp(13, POSITION_PRIVACY_CLAMP_NONE, firstOutside + kDwellMs - 1, dwell));
    TEST_ASSERT_EQUAL_UINT32(POSITION_PRIVACY_CLAMP_NONE,
                             GeofenceModule::nextPrivacyClamp(13, POSITION_PRIVACY_CLAMP_NONE, firstOutside + kDwellMs, dwell));
}

static void test_privacyClamp_leavingTheStricterOfOverlappingZonesWaits()
{
    // Inside a precision 0 zone and a precision 13 zone, then out of the first: 13 is looser, so it waits too.
    GeofenceModule::PrivacyDwell dwell;
    TEST_ASSERT_EQUAL_UINT32(0, GeofenceModule::nextPrivacyClamp(0, 13, 1000, dwell));
    TEST_ASSERT_EQUAL_UINT32(0, GeofenceModule::nextPrivacyClamp(0, 13, 1000 + kDwellMs - 1, dwell));
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::nextPrivacyClamp(0, 13, 1000 + kDwellMs, dwell));
}

static void test_privacyClamp_leavingTheOuterZoneStartsItsOwnDwell()
{
    // Out of the precision 0 zone at 1 s, out of the precision 13 zone around it at 31 s. Full release waits a dwell
    // from 31 s; it must not inherit the timer the 13 started.
    GeofenceModule::PrivacyDwell dwell;
    TEST_ASSERT_EQUAL_UINT32(0, GeofenceModule::nextPrivacyClamp(0, 13, 1000, dwell));
    TEST_ASSERT_EQUAL_UINT32(0, GeofenceModule::nextPrivacyClamp(0, POSITION_PRIVACY_CLAMP_NONE, 31000, dwell));
    TEST_ASSERT_EQUAL_UINT32(0, GeofenceModule::nextPrivacyClamp(0, POSITION_PRIVACY_CLAMP_NONE, 1000 + kDwellMs, dwell));
    TEST_ASSERT_EQUAL_UINT32(POSITION_PRIVACY_CLAMP_NONE,
                             GeofenceModule::nextPrivacyClamp(0, POSITION_PRIVACY_CLAMP_NONE, 31000 + kDwellMs, dwell));
}

static void test_privacyClamp_comingBackInsideRestartsTheDwell()
{
    GeofenceModule::PrivacyDwell dwell;
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::nextPrivacyClamp(13, POSITION_PRIVACY_CLAMP_NONE, 0, dwell));
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::nextPrivacyClamp(13, 13, 30000, dwell));
    TEST_ASSERT_FALSE(dwell.pending);
    // A full dwell after the first exit, but only 40 s after the second: still held.
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::nextPrivacyClamp(13, POSITION_PRIVACY_CLAMP_NONE, 40000, dwell));
    TEST_ASSERT_EQUAL_UINT32(13, GeofenceModule::nextPrivacyClamp(13, POSITION_PRIVACY_CLAMP_NONE, 80000, dwell));
    TEST_ASSERT_EQUAL_UINT32(POSITION_PRIVACY_CLAMP_NONE,
                             GeofenceModule::nextPrivacyClamp(13, POSITION_PRIVACY_CLAMP_NONE, 100000, dwell));
}

// --- The store keeps a local-only zone away from the mesh ---

static meshtastic_MeshPacket waypointPacket(const meshtastic_Waypoint &wp, NodeNum from)
{
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.from = from;
    packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    packet.decoded.portnum = meshtastic_PortNum_WAYPOINT_APP;
    packet.decoded.payload.size = (uint16_t)pb_encode_to_bytes(packet.decoded.payload.bytes, sizeof(packet.decoded.payload.bytes),
                                                               &meshtastic_Waypoint_msg, &wp);
    return packet;
}

static void test_store_meshPacketCannotReplaceOrDeleteALocalOnlyZone()
{
    waypointStore.clearAllWaypoints();
    meshtastic_Waypoint zone = makeZone(77, 0, 200, kUs, true).waypoint;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(zone, kUs), true) == WaypointIngest::Applied);

    // Someone who knows the id sends an ordinary waypoint over it...
    meshtastic_Waypoint replacement = meshtastic_Waypoint_init_zero;
    replacement.id = 77;
    // Ignored, not Applied: the caller must not raise a "New Waypoint" banner for a packet that changed nothing.
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(replacement, kThem), false) == WaypointIngest::Ignored);
    // ...and then tries to delete it.
    replacement.expire = 1;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(replacement, kThem), false) == WaypointIngest::Ignored);

    const StoredWaypoint *stored = waypointStore.findWaypoint(77);
    TEST_ASSERT_NOT_NULL(stored);
    TEST_ASSERT_TRUE(stored->waypoint.local_only);
    TEST_ASSERT_TRUE(stored->waypoint.has_inside_position_precision);
    TEST_ASSERT_EQUAL_UINT32(0, stored->waypoint.inside_position_precision);
    waypointStore.clearAllWaypoints();
}

static void test_store_remoteWaypointsCannotEvictALocalOnlyZone()
{
    waypointStore.clearAllWaypoints();
    meshtastic_Waypoint zone = makeZone(77, 0, 200, kUs, true).waypoint;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(zone, kUs), true) == WaypointIngest::Applied);

    // More remote waypoints than the history holds. The zone is the oldest entry, so a plain pop_back would drop it.
    for (uint32_t i = 0; i < WAYPOINT_HISTORY_LIMIT + 5; i++) {
        meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
        wp.id = 1000 + i;
        TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(wp, kThem), false) == WaypointIngest::Applied);
    }

    TEST_ASSERT_NOT_NULL(waypointStore.findWaypoint(77));
    TEST_ASSERT_TRUE(waypointStore.getWaypoints().size() <= WAYPOINT_HISTORY_LIMIT);
    waypointStore.clearAllWaypoints();
}

static void test_store_ignoredLeavesTheCallersStoredEntryAlone()
{
    waypointStore.clearAllWaypoints();
    // Ignored means the store deliberately changed nothing, so *stored must still hold whatever the caller put there:
    // a caller trusting the header and announcing it would banner a waypoint that was refused.
    StoredWaypoint out;
    out.waypoint = meshtastic_Waypoint_init_zero;
    out.waypoint.id = 0xDEADBEEF;

    // 1. a mesh packet carrying the id of one of our zones
    meshtastic_Waypoint zone = makeZone(4242, 0, 200, kUs, true).waypoint;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(zone, kUs), true) == WaypointIngest::Applied);
    meshtastic_Waypoint over = meshtastic_Waypoint_init_zero;
    over.id = 4242;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(over, kThem), false, &out) == WaypointIngest::Ignored);
    TEST_ASSERT_EQUAL_UINT32(0xDEADBEEF, out.waypoint.id);

    // 2. a deletion of a waypoint locked to somebody else
    waypointStore.clearAllWaypoints();
    meshtastic_Waypoint locked = meshtastic_Waypoint_init_zero;
    locked.id = 4243;
    locked.locked_to = kThem;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(locked, kThem), false) == WaypointIngest::Applied);
    meshtastic_Waypoint del = meshtastic_Waypoint_init_zero;
    del.id = 4243;
    del.expire = 1;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(del, 0x3333CCCC), false, &out) == WaypointIngest::Ignored);
    TEST_ASSERT_EQUAL_UINT32(0xDEADBEEF, out.waypoint.id);

    // 3. no slot a mesh packet may take
    waypointStore.clearAllWaypoints();
    for (uint32_t i = 0; i < WAYPOINT_HISTORY_LIMIT; i++) {
        meshtastic_Waypoint z = makeZone(5000 + i, 0, 200, kUs, true).waypoint;
        TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(z, kUs), true) == WaypointIngest::Applied);
    }
    meshtastic_Waypoint fresh = meshtastic_Waypoint_init_zero;
    fresh.id = 5100;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(fresh, kThem), false, &out) == WaypointIngest::Ignored);
    TEST_ASSERT_EQUAL_UINT32(0xDEADBEEF, out.waypoint.id);
    waypointStore.clearAllWaypoints();
}

static void test_store_ourOwnWaypointPrefersAnOrdinarySlotOverAZone()
{
    waypointStore.clearAllWaypoints();
    // Zone oldest, ordinary waypoints above it. Our own eleventh must spend the oldest ordinary slot, not the zone:
    // destroying a zone to make room loosens our position precision with no banner to say so.
    meshtastic_Waypoint zone = makeZone(55, 0, 200, kUs, true).waypoint;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(zone, kUs), true) == WaypointIngest::Applied);
    for (uint32_t i = 0; i < WAYPOINT_HISTORY_LIMIT - 1; i++) {
        meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
        wp.id = 3000 + i;
        TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(wp, kUs), true) == WaypointIngest::Applied);
    }
    TEST_ASSERT_EQUAL_UINT32(WAYPOINT_HISTORY_LIMIT, waypointStore.getWaypoints().size());

    meshtastic_Waypoint mine = meshtastic_Waypoint_init_zero;
    mine.id = 3100;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(mine, kUs), true) == WaypointIngest::Applied);
    TEST_ASSERT_NOT_NULL(waypointStore.findWaypoint(55));
    TEST_ASSERT_NULL(waypointStore.findWaypoint(3000));
    waypointStore.clearAllWaypoints();
}

static void test_store_aStoreFullOfZonesRefusesARemoteWaypoint()
{
    waypointStore.clearAllWaypoints();
    for (uint32_t i = 0; i < WAYPOINT_HISTORY_LIMIT; i++) {
        meshtastic_Waypoint zone = makeZone(200 + i, 0, 200, kUs, true).waypoint;
        TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(zone, kUs), true) == WaypointIngest::Applied);
    }
    TEST_ASSERT_EQUAL_UINT32(WAYPOINT_HISTORY_LIMIT, waypointStore.getWaypoints().size());

    // No ordinary slot to take, and a remote packet may not have a zone's. Refused, not quietly dropped: reporting
    // Applied here would draw a "New Waypoint" banner for something the store never kept.
    meshtastic_Waypoint wp = meshtastic_Waypoint_init_zero;
    wp.id = 9001;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(wp, kThem), false) == WaypointIngest::Ignored);
    TEST_ASSERT_NULL(waypointStore.findWaypoint(9001));
    TEST_ASSERT_EQUAL_UINT32(WAYPOINT_HISTORY_LIMIT, waypointStore.getWaypoints().size());

    // Our own edit still manages its own slots, so an eleventh zone from us replaces the oldest.
    meshtastic_Waypoint mine = makeZone(9002, 0, 200, kUs, true).waypoint;
    TEST_ASSERT_TRUE(waypointStore.addFromPacket(waypointPacket(mine, kUs), true) == WaypointIngest::Applied);
    TEST_ASSERT_NOT_NULL(waypointStore.findWaypoint(9002));
    waypointStore.clearAllWaypoints();
}

static void test_resolvePrivacy_hugeRadiusSaturatesInsteadOfWrapping()
{
    // radius + the 50 m exit margin must not wrap to 0, which insideRadius() reads as "no circle at all".
    std::deque<StoredWaypoint> wps;
    wps.push_back(makeZone(1, 0, UINT32_MAX - 49, kUs, true));
    TEST_ASSERT_EQUAL_UINT32(0, GeofenceModule::resolvePrivacyPrecision(wps, kUs, 100, 100, true, 50));
}

void setUp(void) {}

void tearDown(void) {}

extern "C" {
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_insideRadius_centreIsInside);
    RUN_TEST(test_insideRadius_withinRadius);
    RUN_TEST(test_insideRadius_outsideRadius);
    RUN_TEST(test_insideRadius_zeroRadiusNeverInside);
    RUN_TEST(test_insideBox_centreInside);
    RUN_TEST(test_insideBox_edgesInclusive);
    RUN_TEST(test_insideBox_outsideLat);
    RUN_TEST(test_insideBox_outsideLon);
    RUN_TEST(test_inside_circleOnly);
    RUN_TEST(test_inside_boxOnly);
    RUN_TEST(test_inside_eitherShapeCounts);
    RUN_TEST(test_inside_noGeofenceNeverInside);
    RUN_TEST(test_shouldTrack_circleWithCentre);
    RUN_TEST(test_shouldTrack_circleWithoutCentreRejected);
    RUN_TEST(test_shouldTrack_boxOnlyWithoutCentreAccepted);
    RUN_TEST(test_shouldTrack_noGeofenceRejected);
    RUN_TEST(test_shouldTrack_noLocalPreferencesRejected);
    RUN_TEST(test_shouldTrack_expiredRejectedButLiveAccepted);
    RUN_TEST(test_localWaypointInitializesPreferencesFromWireFields);
    RUN_TEST(test_newRemoteWaypointIgnoresWirePreferences);
    RUN_TEST(test_remoteWaypointUpdatePreservesLocalPreferences);
    RUN_TEST(test_storedWaypoint_clearsWirePreferences);
    RUN_TEST(test_first_sighting_no_notification);
    RUN_TEST(test_classify_noTransitionNeverNotifies);
    RUN_TEST(test_classify_enterFiresOnlyWhenEnabled);
    RUN_TEST(test_classify_exitFiresOnlyWhenEnabled);
    RUN_TEST(test_isPrivacyZone_acceptsOurOwnLocalOnlyZone);
    RUN_TEST(test_isPrivacyZone_rejectsWaypointFromTheMesh);
    RUN_TEST(test_isPrivacyZone_rejectsSharedWaypoint);
    RUN_TEST(test_isPrivacyZone_rejectsZoneWithoutPrecision);
    RUN_TEST(test_isPrivacyZone_rejectsZoneWithoutGeometry);
    RUN_TEST(test_resolvePrivacy_insideClampsToZonePrecision);
    RUN_TEST(test_resolvePrivacy_outsideLeavesPrecisionAlone);
    RUN_TEST(test_resolvePrivacy_mostRestrictiveZoneWins);
    RUN_TEST(test_resolvePrivacy_zeroPrecisionWithholdsPosition);
    RUN_TEST(test_resolvePrivacy_noFixFailsClosed);
    RUN_TEST(test_resolvePrivacy_noFixWithNoZonesLeavesPrecisionAlone);
    RUN_TEST(test_resolvePrivacy_exitMarginHoldsUsInside);
    RUN_TEST(test_resolvePrivacy_zoneAtNullIslandStillResolves);
    RUN_TEST(test_resolvePrivacy_marginNeverRevivesAShapelessZone);
    RUN_TEST(test_privacyClamp_tighterAppliesAtOnce);
    RUN_TEST(test_privacyClamp_dwellCountsFromTheFirstFixOutside);
    RUN_TEST(test_privacyClamp_leavingTheStricterOfOverlappingZonesWaits);
    RUN_TEST(test_privacyClamp_leavingTheOuterZoneStartsItsOwnDwell);
    RUN_TEST(test_privacyClamp_comingBackInsideRestartsTheDwell);
    RUN_TEST(test_store_meshPacketCannotReplaceOrDeleteALocalOnlyZone);
    RUN_TEST(test_store_remoteWaypointsCannotEvictALocalOnlyZone);
    RUN_TEST(test_store_ignoredLeavesTheCallersStoredEntryAlone);
    RUN_TEST(test_store_ourOwnWaypointPrefersAnOrdinarySlotOverAZone);
    RUN_TEST(test_store_aStoreFullOfZonesRefusesARemoteWaypoint);
    RUN_TEST(test_resolvePrivacy_hugeRadiusSaturatesInsteadOfWrapping);
    exit(UNITY_END());
}

void loop() {}
}
