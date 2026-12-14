#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_WAYPOINT

#include "FSCommon.h"
#include "SPILock.h"
#include "SafeFile.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "WaypointStore.h"
#include "concurrency/LockGuard.h"
#include "gps/RTC.h"
#include "meshUtils.h"
#include <algorithm>
#include <cstring>
#include <iterator>
#include <pb_decode.h>
#include <pb_encode.h>

namespace
{

// 4: the two new Waypoint fields widened meshtastic_Waypoint_size, so StoredWaypointRecord's stride changed.
constexpr uint8_t WAYPOINT_STORE_VERSION = 4;
constexpr const char *WAYPOINT_STORE_FILENAME = "/Waypoints_default.wpts";

#ifndef WAYPOINT_AUTOSAVE_INTERVAL_SEC
#define WAYPOINT_AUTOSAVE_INTERVAL_SEC (2 * 60 * 60)
#endif

struct __attribute__((packed)) StoredWaypointRecord {
    uint32_t creatorNodeNum;
    uint32_t receivedTime;
    uint8_t notificationPreferences;
    uint16_t payloadLength;
    uint8_t payload[meshtastic_Waypoint_size];
};

bool decodeWaypointPayload(const uint8_t *payload, size_t payloadLength, meshtastic_Waypoint &wp)
{
    memset(&wp, 0, sizeof(wp));
    return pb_decode_from_bytes(payload, payloadLength, &meshtastic_Waypoint_msg, &wp);
}

uint16_t encodeWaypointPayload(const meshtastic_Waypoint &wp, uint8_t *payload, size_t payloadCapacity)
{
    return (uint16_t)pb_encode_to_bytes(payload, payloadCapacity, &meshtastic_Waypoint_msg, &wp);
}

static bool g_waypointStoreHasUnsavedChanges = false;
static uint32_t g_lastWaypointAutoSaveMs = 0;

uint32_t autosaveIntervalMs()
{
    uint32_t sec = (uint32_t)WAYPOINT_AUTOSAVE_INTERVAL_SEC;
    if (sec < 60)
        sec = 60;
    return sec * 1000UL;
}

void markWaypointStoreUnsaved()
{
    g_waypointStoreHasUnsavedChanges = true;
    if (g_lastWaypointAutoSaveMs == 0)
        g_lastWaypointAutoSaveMs = Time::getMillis();
}

void persistWaypointStore()
{
    LOG_INFO("Autosaving WaypointStore to flash");
    waypointStore.saveToFlash();
}

} // namespace

WaypointStore waypointStore;

void WaypointStore::notifyChanged()
{
    notifyObservers(this);
}

bool WaypointStore::isExpired(const meshtastic_Waypoint &wp, uint32_t now)
{
    // getTime() counts from boot until the RTC is set, which reads every real expiry as future.
    if (now == 0)
        now = getValidTime(RTCQuality::RTCQualityDevice);

    return !waypointIsActive(wp.expire, now);
}

bool WaypointStore::isExpired(const StoredWaypoint &entry, uint32_t now)
{
    return isExpired(entry.waypoint, now);
}

uint8_t WaypointStore::notificationPreferencesFromWaypoint(const meshtastic_Waypoint &wp)
{
    uint8_t preferences = 0;
    if (wp.notify_on_enter)
        preferences |= WAYPOINT_NOTIFY_ENTER;
    if (wp.notify_on_exit)
        preferences |= WAYPOINT_NOTIFY_EXIT;
    if (wp.notify_favorites_only)
        preferences |= WAYPOINT_NOTIFY_FAVORITES_ONLY;
    return preferences;
}

uint8_t WaypointStore::mergeNotificationPreferences(bool locallyAuthored, bool hasExisting, uint8_t existingPreferences,
                                                    const meshtastic_Waypoint &incoming)
{
    if (locallyAuthored)
        return notificationPreferencesFromWaypoint(incoming);
    return hasExisting ? existingPreferences : 0;
}

void WaypointStore::clearWireNotificationPreferences(meshtastic_Waypoint &wp)
{
    wp.notify_on_enter = false;
    wp.notify_on_exit = false;
    wp.notify_favorites_only = false;
}

const StoredWaypoint *WaypointStore::findWaypoint(uint32_t id) const
{
    for (const StoredWaypoint &entry : waypoints) {
        if (entry.waypoint.id == id)
            return &entry;
    }
    return nullptr;
}

bool WaypointStore::removeWaypointById(uint32_t id)
{
    for (auto it = waypoints.begin(); it != waypoints.end(); ++it) {
        if (it->waypoint.id == id) {
            waypoints.erase(it);
            return true;
        }
    }

    return false;
}

bool WaypointStore::removeWaypoint(uint32_t id)
{
    const bool removed = removeWaypointById(id);
    if (!removed)
        return false;

#if ENABLE_WAYPOINT_PERSISTENCE
    markWaypointStoreUnsaved();
#endif
    notifyChanged();

    return true;
}

bool WaypointStore::setNotificationPreference(uint32_t id, WaypointNotificationPreference preference, bool enabled)
{
    for (StoredWaypoint &entry : waypoints) {
        if (entry.waypoint.id != id)
            continue;

        const uint8_t previous = entry.notificationPreferences;
        if (enabled)
            entry.notificationPreferences |= preference;
        else
            entry.notificationPreferences &= ~preference;
        if (entry.notificationPreferences == previous)
            return true;

#if ENABLE_WAYPOINT_PERSISTENCE
        markWaypointStoreUnsaved();
#endif
        notifyChanged();
        return true;
    }

    return false;
}

// False when the store is full of privacy zones and this packet is not ours to make room with.
bool WaypointStore::addStoredWaypoint(const StoredWaypoint &entry, bool locallyAuthored)
{
    removeWaypointById(entry.waypoint.id);

    while (waypoints.size() >= WAYPOINT_HISTORY_LIMIT) {
        // Mesh traffic must not evict a privacy zone: ten remote waypoints would otherwise lift one without knowing
        // anything about it. Our own edits take a zone's slot only once every slot holds one.
        auto victim =
            std::find_if(waypoints.rbegin(), waypoints.rend(), [](const StoredWaypoint &e) { return !e.waypoint.local_only; });
        if (victim == waypoints.rend()) {
            if (!locallyAuthored)
                return false;
            victim = waypoints.rbegin();
        }
        waypoints.erase(std::next(victim).base());
    }

    waypoints.push_front(entry);
    return true;
}

WaypointIngest WaypointStore::addFromPacket(const meshtastic_MeshPacket &packet, bool locallyAuthored, StoredWaypoint *stored)
{
    StoredWaypoint entry;
    if (!decodeWaypointPayload(packet.decoded.payload.bytes, packet.decoded.payload.size, entry.waypoint))
        return WaypointIngest::Malformed;

    const StoredWaypoint *existing = findWaypoint(entry.waypoint.id);
    // A local-only waypoint is ours alone (remote packets can never set the flag, see below). A packet off the mesh with
    // its id, an edit or a deletion, must not touch it: that would let anyone who knows the id lift a privacy zone.
    if (!locallyAuthored && existing && existing->waypoint.local_only) {
        LOG_WARN("Ignore waypoint 0x%08x from 0x%08x: it matches a local-only waypoint", entry.waypoint.id, getFrom(&packet));
        return WaypointIngest::Ignored;
    }
    entry.notificationPreferences = mergeNotificationPreferences(
        locallyAuthored, existing != nullptr, existing ? existing->notificationPreferences : 0, entry.waypoint);
    clearWireNotificationPreferences(entry.waypoint);
    entry.receivedTime = packet.rx_time ? packet.rx_time : getTime();
    entry.creatorNodeNum = getFrom(&packet);
    if (!locallyAuthored) {
        // Local-only is a claim about where a waypoint came from, so only we can make it about our own. Dropping the
        // precision with it keeps a remote waypoint from shaping what we share.
        entry.waypoint.local_only = false;
        entry.waypoint.has_inside_position_precision = false;
        entry.waypoint.inside_position_precision = 0;
    }

    // rx_time holds uptime, not an epoch, when has_rx_time is false; pass 0 so isExpired() resolves
    // the clock itself rather than comparing an expiry against seconds since boot.
    if (isExpired(entry, packet.has_rx_time ? packet.rx_time : 0)) {
        // Respect the lock: only the node a waypoint is locked to may delete it on our device.
        // An unauthorized deletion attempt is ignored entirely, rather than applied locally.
        for (const auto &storedEntry : waypoints) {
            if (storedEntry.waypoint.id != entry.waypoint.id)
                continue;
            if (storedEntry.waypoint.locked_to != 0 && storedEntry.waypoint.locked_to != entry.creatorNodeNum)
                return WaypointIngest::Ignored; // Packet handled, but the deletion is not honored
            break;
        }

        if (stored)
            *stored = entry;
        removeWaypoint(entry.waypoint.id);
        return WaypointIngest::Applied;
    }

    if (!addStoredWaypoint(entry, locallyAuthored))
        return WaypointIngest::Ignored;

    if (stored)
        *stored = entry;

#if ENABLE_WAYPOINT_PERSISTENCE
    markWaypointStoreUnsaved();
#endif
    notifyChanged();

    return WaypointIngest::Applied;
}

bool WaypointStore::purgeExpired(uint32_t now)
{
    // No local clock normalization: isExpired() owns that policy, including the delete convention.
    const bool changed = std::erase_if(waypoints, [now](const StoredWaypoint &entry) { return isExpired(entry, now); }) > 0;

    if (changed) {
#if ENABLE_WAYPOINT_PERSISTENCE
        markWaypointStoreUnsaved();
#endif
        notifyChanged();
    }

    return changed;
}

void WaypointStore::saveToFlash()
{
    purgeExpired();

#if ENABLE_WAYPOINT_PERSISTENCE && defined(FSCom)
    if (!g_waypointStoreHasUnsavedChanges)
        return;

    spiLock->lock();
    FSCom.mkdir("/");
    spiLock->unlock();

    SafeFile f(WAYPOINT_STORE_FILENAME, false);

    spiLock->lock();
    const uint8_t version = WAYPOINT_STORE_VERSION;
    size_t countFull = waypoints.size();
    if (countFull > WAYPOINT_HISTORY_LIMIT)
        countFull = WAYPOINT_HISTORY_LIMIT;
    if (countFull > UINT8_MAX)
        countFull = UINT8_MAX;
    const uint8_t count = (uint8_t)countFull;

    f.write(&version, 1);
    f.write(&count, 1);

    for (uint8_t i = 0; i < count; ++i) {
        StoredWaypointRecord rec = {};
        rec.creatorNodeNum = waypoints[i].creatorNodeNum;
        rec.receivedTime = waypoints[i].receivedTime;
        rec.notificationPreferences = waypoints[i].notificationPreferences;
        rec.payloadLength = encodeWaypointPayload(waypoints[i].waypoint, rec.payload, sizeof(rec.payload));
        f.write(reinterpret_cast<const uint8_t *>(&rec), sizeof(rec));
    }
    spiLock->unlock();
    f.close();
#endif

#if ENABLE_WAYPOINT_PERSISTENCE
    g_waypointStoreHasUnsavedChanges = false;
    g_lastWaypointAutoSaveMs = Time::getMillis();
#endif
}

void WaypointStore::loadFromFlash()
{
    std::deque<StoredWaypoint>().swap(waypoints);

#if ENABLE_WAYPOINT_PERSISTENCE && defined(FSCom)
    {
        concurrency::LockGuard guard(spiLock);

        if (FSCom.exists(WAYPOINT_STORE_FILENAME)) {
            auto f = FSCom.open(WAYPOINT_STORE_FILENAME, FILE_O_READ);
            if (f) {
                uint8_t version = 0;
                uint8_t count = 0;
                f.readBytes(reinterpret_cast<char *>(&version), 1);
                f.readBytes(reinterpret_cast<char *>(&count), 1);

                if (version != WAYPOINT_STORE_VERSION) {
                    LOG_WARN("WaypointStore version mismatch (%u)", version);
                    f.close();
                } else {
                    if (count > WAYPOINT_HISTORY_LIMIT)
                        count = WAYPOINT_HISTORY_LIMIT;

                    for (uint8_t i = 0; i < count; ++i) {
                        StoredWaypoint entry;
                        StoredWaypointRecord rec = {};
                        if (f.readBytes(reinterpret_cast<char *>(&rec), sizeof(rec)) != sizeof(rec))
                            break;
                        if (rec.payloadLength == 0 || rec.payloadLength > sizeof(rec.payload)) {
                            LOG_WARN("WaypointStore skipping corrupt record %u", i);
                            continue;
                        }
                        if (!decodeWaypointPayload(rec.payload, rec.payloadLength, entry.waypoint))
                            continue;
                        entry.receivedTime = rec.receivedTime;
                        entry.creatorNodeNum = rec.creatorNodeNum;
                        entry.notificationPreferences = rec.notificationPreferences;

                        if (isExpired(entry.waypoint))
                            continue;
                        waypoints.push_back(entry);
                    }
                    f.close();
                }
            }
        }
    }
#endif

#if ENABLE_WAYPOINT_PERSISTENCE
    g_waypointStoreHasUnsavedChanges = false;
    g_lastWaypointAutoSaveMs = Time::getMillis();
#endif

    // Observers are built before the store is loaded, so without this a privacy zone restored from flash would not
    // reach GeofenceModule until the next waypoint change.
    notifyChanged();
}

void WaypointStore::clearAllWaypoints()
{
    const bool hadWaypoints = !waypoints.empty();

    std::deque<StoredWaypoint>().swap(waypoints);

#if ENABLE_WAYPOINT_PERSISTENCE && defined(FSCom)
    // Rewrite an existing store (stale or unreadable included) as empty; never create one just to
    // say so. Checked before SafeFile, which takes spiLock itself.
    bool onFlash;
    {
        concurrency::LockGuard guard(spiLock);
        onFlash = FSCom.exists(WAYPOINT_STORE_FILENAME);
    }
    if (onFlash) {
        SafeFile f(WAYPOINT_STORE_FILENAME, false);
        {
            concurrency::LockGuard guard(spiLock);
            const uint8_t version = WAYPOINT_STORE_VERSION;
            const uint8_t count = 0;
            f.write(&version, 1);
            f.write(&count, 1);
        }
        f.close();
    }
#endif

#if ENABLE_WAYPOINT_PERSISTENCE
    g_waypointStoreHasUnsavedChanges = false;
    g_lastWaypointAutoSaveMs = Time::getMillis();
#endif

    if (hadWaypoints)
        notifyChanged();
}

#if ENABLE_WAYPOINT_PERSISTENCE
void waypointStoreAutosaveTick()
{
    if (!g_waypointStoreHasUnsavedChanges) {
        if (g_lastWaypointAutoSaveMs == 0)
            g_lastWaypointAutoSaveMs = Time::getMillis();
        return;
    }

    if (g_lastWaypointAutoSaveMs == 0) {
        g_lastWaypointAutoSaveMs = Time::getMillis();
        return;
    }

    Throttle::execute(&g_lastWaypointAutoSaveMs, autosaveIntervalMs(), persistWaypointStore);
}
#endif

#endif
