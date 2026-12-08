#pragma once

#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_WAYPOINT

#include "Observer.h"
#include "WaypointStore.h"
#include "mesh/MeshTypes.h"
#include "mesh/PositionPrecision.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <memory>

struct GeofenceNotificationEvent {
    uint32_t waypointId = 0;
    char nodeName[sizeof(meshtastic_User::long_name)] = {};
    bool entered = false;
    char geofenceName[sizeof(meshtastic_Waypoint::name)] = {};
};

// Tracks other nodes crossing waypoint geofences and emits enter/exit notifications on the waypoint creator's device.
class GeofenceModule : public Observable<const GeofenceNotificationEvent *>
{
  public:
    GeofenceModule();

    enum class Crossing { None, Enter, Exit };

    static bool insideRadius(int32_t ptLat_i, int32_t ptLon_i, int32_t ctrLat_i, int32_t ctrLon_i, uint32_t radiusMeters);

    static bool insideBox(int32_t ptLat_i, int32_t ptLon_i, const meshtastic_BoundingBox &box);

    static bool insideAny(int32_t ptLat_i, int32_t ptLon_i, int32_t ctrLat_i, int32_t ctrLon_i, uint32_t radiusMeters,
                          bool hasBox, const meshtastic_BoundingBox &box);

    static bool inside(const meshtastic_Waypoint &wp, int32_t ptLat_i, int32_t ptLon_i);

    static bool hasGeofence(const meshtastic_Waypoint &wp);

    // A waypoint shapes what WE share only when it is local-only, authored here, and carries a precision. A waypoint off
    // the mesh must never be able to change what another node reports about itself.
    static bool isPrivacyZone(const meshtastic_Waypoint &wp, NodeNum creator, NodeNum ourNode);

    // Lowest precision among the privacy zones holding this point, or POSITION_PRIVACY_CLAMP_NONE when none do.
    // haveFix == false fails closed: with no fix we cannot prove we are outside, so every zone counts.
    static uint32_t resolvePrivacyPrecision(const std::deque<StoredWaypoint> &waypoints, NodeNum ourNode, int32_t ptLat_i,
                                            int32_t ptLon_i, bool haveFix, uint32_t extraRadiusMeters);

    // Re-resolves our own position against the privacy zones and publishes the clamp every send path reads.
    void evaluateOurPosition(int32_t ptLat_i, int32_t ptLon_i, bool haveFix, uint32_t nowMs);

    // The clamp to hold given the current one and the one the latest fix calls for. Tighter applies at once; looser only
    // after it has been called for continuously for the exit dwell, timed from the first fix that called for it.
    static uint32_t nextPrivacyClamp(uint32_t current, uint32_t matched, uint32_t nowMs, bool &loosening,
                                     uint32_t &looseningSinceMs);

    // Box-only geofences do not require a waypoint center because their corners are absolute.
    static bool shouldTrack(const meshtastic_Waypoint &wp, uint8_t notificationPreferences, uint32_t now);

    // The first sighting establishes a baseline without notifying.
    static Crossing classify(bool firstSighting, bool wasInside, bool isInside, bool notifyOnEnter, bool notifyOnExit);

    void evaluatePosition(NodeNum node, const meshtastic_Position &p);

  private:
    struct CrossingState {
        uint64_t key;
        bool inside;
    };

    // malloc()ed, so it must be released with free(), not delete[].
    struct CFreeDeleter {
        void operator()(CrossingState *p) const noexcept { free(p); }
    };

    static uint64_t crossingKey(uint32_t waypointId, NodeNum node) { return ((uint64_t)waypointId << 32) | node; }

    CrossingState *findCrossingState(uint64_t key);
    bool ensureCrossingCapacity();
    void notify(const meshtastic_Waypoint &wp, NodeNum node, bool entered);
    int onWaypointStoreChanged(const WaypointStore *store);

    // Bounded (waypointId, nodeNum) state; new pairs are skipped until an old waypoint frees space.
    // Unallocated until the first crossing, so a node with no geofenced waypoints never pays for it.
    std::unique_ptr<CrossingState[], CFreeDeleter> crossingInside;
    size_t crossingCount = 0;

    void applyPrivacyClamp(uint32_t precisionBits);

    // Exit dwell: whether a looser clamp is being called for, and since when.
    bool privacyLoosening = false;
    uint32_t privacyLooseningSinceMs = 0;
    CallbackObserver<GeofenceModule, const WaypointStore *> waypointStoreObserver =
        CallbackObserver<GeofenceModule, const WaypointStore *>(this, &GeofenceModule::onWaypointStoreChanged);
};

extern GeofenceModule *geofenceModule;

#endif
