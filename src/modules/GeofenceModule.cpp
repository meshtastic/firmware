#include "GeofenceModule.h"

#if !MESHTASTIC_EXCLUDE_WAYPOINT

#include "UptimeClock.h"
#include "WaypointStore.h"
#include "gps/GeoCoord.h"
#include "gps/RTC.h"
#include "mesh/NodeDB.h"
#include "mesh/PositionPrecision.h"
#include "mesh/Throttle.h"
#include <cstring>

#if HAS_SCREEN
#include "PowerFSM.h"
#include "graphics/Screen.h"
#include "main.h" // screen
#endif

#include "modules/ExternalNotificationModule.h"

GeofenceModule *geofenceModule;

static constexpr size_t GEOFENCE_MAX_CROSSING = 256;

// Hysteresis is asymmetric on purpose. A tighter precision applies on the first fix that calls for it; a looser one, whether
// clear of every zone or only out of the strictest of overlapping zones, applies only once it has held for the dwell: a
// precision that flaps at the boundary draws the boundary for anyone watching.
static constexpr uint32_t PRIVACY_ZONE_EXIT_DWELL_MS = 60 * 1000;
// Metres a circular zone must be cleared by before the dwell starts. Box zones rely on the dwell alone.
static constexpr uint32_t PRIVACY_ZONE_EXIT_MARGIN_M = 50;

GeofenceModule::GeofenceModule()
{
    waypointStoreObserver.observe(&waypointStore);
}

bool GeofenceModule::insideRadius(int32_t ptLat_i, int32_t ptLon_i, int32_t ctrLat_i, int32_t ctrLon_i, uint32_t radiusMeters)
{
    if (radiusMeters == 0)
        return false;
    float meters = GeoCoord::latLongToMeter((double)ptLat_i * 1e-7, (double)ptLon_i * 1e-7, (double)ctrLat_i * 1e-7,
                                            (double)ctrLon_i * 1e-7);
    return meters <= (float)radiusMeters;
}

bool GeofenceModule::insideBox(int32_t ptLat_i, int32_t ptLon_i, const meshtastic_BoundingBox &box)
{
    return ptLat_i >= box.latitude_south_i && ptLat_i <= box.latitude_north_i && ptLon_i >= box.longitude_west_i &&
           ptLon_i <= box.longitude_east_i;
}

bool GeofenceModule::insideAny(int32_t ptLat_i, int32_t ptLon_i, int32_t ctrLat_i, int32_t ctrLon_i, uint32_t radiusMeters,
                               bool hasBox, const meshtastic_BoundingBox &box)
{
    if (insideRadius(ptLat_i, ptLon_i, ctrLat_i, ctrLon_i, radiusMeters))
        return true;
    if (hasBox && insideBox(ptLat_i, ptLon_i, box))
        return true;
    return false;
}

bool GeofenceModule::inside(const meshtastic_Waypoint &wp, int32_t ptLat_i, int32_t ptLon_i)
{
    return insideAny(ptLat_i, ptLon_i, wp.latitude_i, wp.longitude_i, wp.geofence_radius, wp.has_bounding_box, wp.bounding_box);
}

bool GeofenceModule::hasGeofence(const meshtastic_Waypoint &wp)
{
    return wp.geofence_radius > 0 || wp.has_bounding_box;
}

GeofenceModule::Crossing GeofenceModule::classify(bool firstSighting, bool wasInside, bool isInside, bool notifyOnEnter,
                                                  bool notifyOnExit)
{
    if (firstSighting)
        return Crossing::None; // baseline only
    if (wasInside == isInside)
        return Crossing::None; // no transition
    if (isInside)
        return notifyOnEnter ? Crossing::Enter : Crossing::None;
    return notifyOnExit ? Crossing::Exit : Crossing::None;
}

/// One block for the whole cap on first use. malloc() refuses where a vector's operator new would abort,
/// so a refusal falls into the caller's bounded-drop path.
bool GeofenceModule::ensureCrossingCapacity()
{
    if (!crossingInside)
        crossingInside.reset(static_cast<CrossingState *>(malloc(GEOFENCE_MAX_CROSSING * sizeof(CrossingState))));
    return crossingInside != nullptr;
}

GeofenceModule::CrossingState *GeofenceModule::findCrossingState(uint64_t key)
{
    for (size_t i = 0; i < crossingCount; i++) {
        if (crossingInside[i].key == key)
            return &crossingInside[i];
    }

    return nullptr;
}

bool GeofenceModule::shouldTrack(const meshtastic_Waypoint &wp, uint8_t notificationPreferences, uint32_t now)
{
    if (!hasGeofence(wp))
        return false;
    if ((notificationPreferences & (WAYPOINT_NOTIFY_ENTER | WAYPOINT_NOTIFY_EXIT)) == 0)
        return false;
    // Only the circle is centred on the waypoint; the bounding box carries its own absolute
    // corners, so a box-only geofence does not need a latitude/longitude pin.
    if (wp.geofence_radius > 0 && !(wp.has_latitude_i && wp.has_longitude_i))
        return false;
    // Expired/deleted? (now == 0 means we have no trustworthy clock, so treat it as still live.)
    if (now != 0 && wp.expire != 0 && wp.expire <= now)
        return false;
    return true;
}

bool GeofenceModule::isPrivacyZone(const meshtastic_Waypoint &wp, NodeNum creator, NodeNum ourNode)
{
    // Anything that reached us over the air is geometry only. Honouring a remote precision would let any node mute
    // another node's position.
    if (!wp.local_only || creator != ourNode)
        return false;
    if (!wp.has_inside_position_precision)
        return false;
    return hasGeofence(wp);
}

uint32_t GeofenceModule::resolvePrivacyPrecision(const std::deque<StoredWaypoint> &waypoints, NodeNum ourNode, int32_t ptLat_i,
                                                 int32_t ptLon_i, bool haveFix, uint32_t extraRadiusMeters)
{
    uint32_t tightest = POSITION_PRIVACY_CLAMP_NONE;
    for (const StoredWaypoint &entry : waypoints) {
        const meshtastic_Waypoint &wp = entry.waypoint;
        if (!isPrivacyZone(wp, entry.creatorNodeNum, ourNode))
            continue;
        // Keep radius 0 meaning "no circle" even while the exit margin is applied, and saturate rather than wrap:
        // a radius near UINT32_MAX plus the margin would land on 0, which reads as no circle at all.
        const uint32_t grown = wp.geofence_radius + extraRadiusMeters;
        const uint32_t radius = wp.geofence_radius ? (grown < wp.geofence_radius ? UINT32_MAX : grown) : 0;
        const bool matched =
            !haveFix || insideAny(ptLat_i, ptLon_i, wp.latitude_i, wp.longitude_i, radius, wp.has_bounding_box, wp.bounding_box);
        if (matched && wp.inside_position_precision < tightest)
            tightest = wp.inside_position_precision;
    }
    return tightest;
}

void GeofenceModule::applyPrivacyClamp(uint32_t precisionBits)
{
    if (getPositionPrivacyClamp() == precisionBits)
        return;
    if (precisionBits == POSITION_PRIVACY_CLAMP_NONE)
        LOG_INFO("Privacy zone: clear, sharing our position at the configured precision again");
    else
        LOG_INFO("Privacy zone: hold our position to %u bits", precisionBits);
    setPositionPrivacyClamp(precisionBits);
}

void GeofenceModule::evaluateOurPosition(int32_t ptLat_i, int32_t ptLon_i, bool haveFix, uint32_t nowMs)
{
    // Same null-island convention as evaluatePosition(): no coordinates is not a position at (0, 0), and treating it
    // as one would place us outside every real zone and start the exit dwell.
    if (ptLat_i == 0 && ptLon_i == 0)
        haveFix = false;

    const uint32_t current = getPositionPrivacyClamp();
    const uint32_t margin = current != POSITION_PRIVACY_CLAMP_NONE ? PRIVACY_ZONE_EXIT_MARGIN_M : 0;
    const uint32_t matched =
        resolvePrivacyPrecision(waypointStore.getWaypoints(), nodeDB->getNodeNum(), ptLat_i, ptLon_i, haveFix, margin);
    applyPrivacyClamp(nextPrivacyClamp(current, matched, nowMs, privacyDwell));
}

void GeofenceModule::reevaluateOurPosition()
{
    evaluateOurPosition(localPosition.latitude_i, localPosition.longitude_i, nodeDB->hasLocalPositionSinceBoot(),
                        Time::stampMillis());
}

uint32_t GeofenceModule::nextPrivacyClamp(uint32_t current, uint32_t matched, uint32_t nowMs, PrivacyDwell &dwell)
{
    // Same or tighter: apply at once, and any exit under way is over.
    if (matched <= current) {
        dwell.pending = false;
        return matched;
    }
    // Looser: the dwell counts from the first fix that called for this value, not from the last one inside, so a fix
    // after a long gap can't end it the moment we are seen outside. A different looser value starts its own dwell --
    // leaving a precision 0 zone inside a precision 13 zone and then leaving that one too must wait out the second
    // exit, not finish the first one's timer.
    if (!dwell.pending || dwell.to != matched) {
        dwell.pending = true;
        dwell.to = matched;
        dwell.sinceMs = nowMs;
    }
    if (nowMs - dwell.sinceMs < PRIVACY_ZONE_EXIT_DWELL_MS)
        return current;
    dwell.pending = false;
    return matched;
}

int GeofenceModule::onWaypointStoreChanged(const WaypointStore *)
{
    crossingCount = 0;
    crossingInside.reset();
    // Zones may have just loaded from flash or changed under us. Re-resolve with whatever fix we have; before the first
    // fix of the boot this fails closed, so a node that wakes up at home does not announce it.
    reevaluateOurPosition();
    return 0;
}

void GeofenceModule::evaluatePosition(NodeNum node, const meshtastic_Position &p)
{
    if (waypointStore.getWaypoints().empty())
        return;
    if (!p.has_latitude_i || !p.has_longitude_i)
        return;
    if (p.latitude_i == 0 && p.longitude_i == 0)
        return; // treat the null island as "no fix"
    if (node == nodeDB->getNodeNum())
        return; // judge other nodes' positions only (per design#114)

    const int32_t lat = p.latitude_i;
    const int32_t lon = p.longitude_i;
    const uint32_t now = getTime();
    bool favoriteResolved = false;
    bool isFavorite = false;

    for (const StoredWaypoint &entry : waypointStore.getWaypoints()) {
        const meshtastic_Waypoint &wp = entry.waypoint;
        if (!shouldTrack(wp, entry.notificationPreferences, now))
            continue;

        const bool isInside = inside(wp, lat, lon);
        const uint64_t key = crossingKey(wp.id, node);
        CrossingState *state = findCrossingState(key);
        const bool hasTrackedState = (state != nullptr);
        const Crossing crossing =
            classify(!hasTrackedState, hasTrackedState ? state->inside : false, isInside,
                     entry.notificationEnabled(WAYPOINT_NOTIFY_ENTER), entry.notificationEnabled(WAYPOINT_NOTIFY_EXIT));

        // Record/baseline the current state (bounded - drop new pairs once the map is full).
        if (!hasTrackedState) {
            if (crossingCount >= GEOFENCE_MAX_CROSSING) {
                // Stays full until a waypoint goes away, so say it once.
                static bool warnedCrossingFull = false;
                if (!warnedCrossingFull) {
                    LOG_WARN("Geofence crossing-state full (%u max); new (waypoint,node) pairs will not alert until "
                             "space frees",
                             (unsigned)GEOFENCE_MAX_CROSSING);
                    warnedCrossingFull = true;
                }
            } else if (!ensureCrossingCapacity()) {
                // A refused malloc is a heap blip, not a full table: throttle it rather than spend the
                // one-shot above, because the next position may well find the memory.
                static uint32_t lastAllocWarning = 0;
                if (lastAllocWarning == 0 || !Throttle::isWithinTimespanMs(lastAllocWarning, 60000)) {
                    LOG_WARN("No heap for the geofence crossing-state (%u bytes); no (waypoint,node) pair will alert",
                             (unsigned)(GEOFENCE_MAX_CROSSING * sizeof(CrossingState)));
                    lastAllocWarning = Time::stampMillis();
                }
            } else {
                crossingInside[crossingCount++] = CrossingState{key, isInside};
            }
        } else {
            state->inside = isInside;
        }

        if (crossing == Crossing::None)
            continue;

        if (entry.notificationEnabled(WAYPOINT_NOTIFY_FAVORITES_ONLY)) {
            if (!favoriteResolved) {
                isFavorite = nodeDB->isFavorite(node);
                favoriteResolved = true;
            }
            if (!isFavorite)
                continue;
        }

        notify(wp, node, crossing == Crossing::Enter);
    }
}

void GeofenceModule::notify(const meshtastic_Waypoint &wp, NodeNum node, bool entered)
{
    // Resolve a display name for the crossing node.
    char who[40];
    const meshtastic_NodeInfoLite *info = nodeDB->getMeshNode(node);
    if (info && info->long_name[0]) {
        strncpy(who, info->long_name, sizeof(who) - 1);
        who[sizeof(who) - 1] = '\0';
    } else if (info && info->short_name[0]) {
        strncpy(who, info->short_name, sizeof(who) - 1);
        who[sizeof(who) - 1] = '\0';
    } else {
        snprintf(who, sizeof(who), "!%08x", (unsigned)node);
    }

    LOG_INFO("Geofence: %s %s '%s'", who, entered ? "entered" : "left", wp.name);

#if HAS_SCREEN
    if (screen)
        powerFSM.trigger(EVENT_RECEIVED_MSG); // wake the screen so the banner is seen
#endif

    GeofenceNotificationEvent event;
    event.waypointId = wp.id;
    strncpy(event.nodeName, who, sizeof(event.nodeName) - 1);
    event.nodeName[sizeof(event.nodeName) - 1] = '\0';
    event.entered = entered;
    strncpy(event.geofenceName, wp.name, sizeof(event.geofenceName) - 1);
    event.geofenceName[sizeof(event.geofenceName) - 1] = '\0';
    notifyObservers(&event);

#if HAS_SCREEN && !defined(MESHTASTIC_INCLUDE_INKHUD)
    if (screen) {
        char banner[120];
        snprintf(banner, sizeof(banner), "%s %s %s", who, entered ? "IN" : "OUT", wp.name);
        screen->showSimpleBanner(banner, 5000);
    }
#endif

    if (externalNotificationModule)
        externalNotificationModule->startNotification();
}

#endif
