#if !MESHTASTIC_EXCLUDE_GPS
#include "PositionModule.h"
#include "Default.h"
#include "GPS.h"
#include "GeofenceModule.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "PositionPrecision.h"
#include "RadioPathService.h"
#include "Router.h"
#include "TransmitHistory.h"
#include "TypeConversions.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "configuration.h"
#if !MESHTASTIC_EXCLUDE_INPUTBROKER
#include "input/InputBroker.h"
#endif
#include <algorithm>

#include "gps/GPSLog.h"
#include "gps/GeoCoord.h"
#include "gps/RTC.h"
#include "main.h"
#include "meshUtils.h"
#include "modules/AtakPluginModule.h"
#include "sleep.h"
#include "target_specific.h"
#include <Throttle.h>

PositionModule *positionModule;

// Deep sleep reboots, so wait while the user is typing or reading; recent input holds off for the screen timeout
static bool recentInputHoldsOffSleep()
{
#if !MESHTASTIC_EXCLUDE_INPUTBROKER
    return inputBroker && inputBroker->hadInputWithinMs(
                              Default::getConfiguredOrDefaultMs(config.display.screen_on_secs, default_screen_on_secs));
#else
    return false;
#endif
}

PositionModule::PositionModule()
    : ProtobufModule("position", meshtastic_PortNum_POSITION_APP, &meshtastic_Position_msg), concurrency::OSThread("Position")
{
    precision = 0;        // safe starting value
    isPromiscuous = true; // We always want to update our nodedb, even if we are sniffing on others
    nodeStatusObserver.observe(&nodeStatus->onNewStatus);

    // Seed throttle timer from persisted transmit history so we don't re-broadcast immediately after reboot
    if (transmitHistory) {
        uint32_t restored = transmitHistory->getLastSentToMeshMillis(meshtastic_PortNum_POSITION_APP);
        if (restored != 0) {
            // unset-sentinel-ok: the enclosing restored != 0 already rules out the unset value
            lastGpsSend = restored;
            LOG_INFO("Position: restored lastGpsSend from transmit history");
        }
    }

    if (config.device.role != meshtastic_Config_DeviceConfig_Role_TRACKER &&
        config.device.role != meshtastic_Config_DeviceConfig_Role_TAK_TRACKER) {
        setIntervalFromNow(setStartDelay());
    }

    // Power saving trackers should clear their position on startup to avoid waking up and sending a stale position
    if ((config.device.role == meshtastic_Config_DeviceConfig_Role_TRACKER ||
         config.device.role == meshtastic_Config_DeviceConfig_Role_TAK_TRACKER) &&
        config.power.is_power_saving) {
        LOG_DEBUG("Clear position on startup for sleepy tracker (ー。ー) zzz");
        nodeDB->clearLocalPosition();
    }
}

bool PositionModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Position *pptr)
{
    auto p = *pptr;
    const NodeNum sender = getFrom(&mp);

    const auto transport = mp.transport_mechanism;
    if (isFromUs(&mp) && !IS_ONE_OF(transport, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_INTERNAL,
                                    meshtastic_MeshPacket_TransportMechanism_TRANSPORT_API)) {
        LOG_WARN("Ignoring packet supposedly from us over external transport");
        return true;
    }

    // FIXME this can in fact happen with packets sent from EUD (src=RX_SRC_USER)
    // to set fixed location, EUD-GPS location or just the time (see also issue #900)
    bool isLocal = false;
    if (isFromUs(&mp)) {
        isLocal = true;
        if (config.position.fixed_position) {
            LOG_DEBUG("Ignore own position update except time: position.fixed_position true");

#if defined(T_WATCH_S3) || defined(T_WATCH_ULTRA)
            // Since we return early if position.fixed_position is true, set the T-Watch's RTC to the time received from the
            // client device here
            if (p.time && channels.getByIndex(mp.channel).role == meshtastic_Channel_Role_PRIMARY) {
                trySetRtc(p, isLocal, true);
            }
#endif

            nodeDB->setLocalPosition(p, true);
            // Keep `precision` current for this channel on this early-return path too, as allocReply() reads it.
            // The on-wire truncation of our own positions is applied in Router::send().
            precision = getPositionPrecisionForChannel(mp.channel);
            return false;
        } else {
            LOG_TRACE("Incoming update from MYSELF");
            nodeDB->setLocalPosition(p);
        }
    }

    // Log packet size and data fields
    LOG_TRACE("POSITION node=0x%08x l=%d lat=%d lon=%d msl=%d hae=%d geo=%d pdop=%d hdop=%d vdop=%d siv=%d fxq=%d fxt=%d pts=%d "
              "time=%d",
              sender, mp.decoded.payload.size, p.latitude_i, p.longitude_i, p.altitude, p.altitude_hae,
              p.altitude_geoidal_separation, p.PDOP, p.HDOP, p.VDOP, p.sats_in_view, p.fix_quality, p.fix_type, p.timestamp,
              p.time);

    if (p.time && channels.getByIndex(mp.channel).role == meshtastic_Channel_Role_PRIMARY) {
        bool force = false;

#ifdef T_WATCH_S3
        // The T-Watch appears to "pause" its RTC when shut down, such that the time it reads upon powering on is the same as when
        // it was shut down. So we need to force the update here, since otherwise RTC::perhapsSetRTC will ignore it because it
        // will always be an equivalent or lesser RTCQuality (RTCQualityNTP or RTCQualityNet).
        force = true;
#endif
        // Set from phone RTC Quality to RTCQualityNTP since it should be approximately so
        trySetRtc(p, isLocal, force);
    }

    nodeDB->updatePosition(sender, p);

#if !MESHTASTIC_EXCLUDE_WAYPOINT
    if (geofenceModule) {
        // Other nodes' positions raise geofence alerts; our own decides whether a privacy zone holds our precision down.
        if (isLocal)
            geofenceModule->evaluateOurPosition(p.latitude_i, p.longitude_i, nodeDB->hasLocalPositionSinceBoot(),
                                                Time::stampMillis());
        else
            geofenceModule->evaluatePosition(sender, p);
    }
#endif
    // Read after the evaluation above, or allocReply() answers a request with the clamp this fix just replaced.
    precision = getPositionPrecisionForChannel(mp.channel);

    return false; // Let others look at this message also if they want
}

void PositionModule::trySetRtc(meshtastic_Position p, bool isLocal, bool forceUpdate)
{
    if (hasQualityTimesource() && !isLocal) {
        LOG_DEBUG("Ignore time from mesh: GPS/RTC/Phone/NTP time source in past day");
        return;
    }
    if (!isLocal && p.location_source < meshtastic_Position_LocSource_LOC_INTERNAL) {
        LOG_DEBUG("Ignore time from mesh: unknown or manual source");
        return;
    }
    struct timeval tv;
    uint32_t secs = p.time;

    tv.tv_sec = secs;
    tv.tv_usec = 0;

    perhapsSetRTC(isLocal ? RTCQualityNTP : RTCQualityFromNet, &tv, forceUpdate);
}

bool PositionModule::hasQualityTimesource()
{
    bool setFromPhoneOrNtpToday =
        lastSetFromPhoneNtpOrGps == 0 ? false : Throttle::isWithinTimespanMs(lastSetFromPhoneNtpOrGps, SEC_PER_DAY * 1000UL);
#if MESHTASTIC_EXCLUDE_GPS
    bool hasGpsOrRtc = (rtc_found.address != ScanI2C::ADDRESS_NONE.address);
#else
    bool hasGpsOrRtc = hasGPS() || (rtc_found.address != ScanI2C::ADDRESS_NONE.address);
#endif
    return hasGpsOrRtc || setFromPhoneOrNtpToday;
}

bool PositionModule::hasGPS()
{
#if MESHTASTIC_EXCLUDE_GPS
    return false;
#else
    return gps && gps->isConnected();
#endif
}

// Allocate a packet with our position data if we have one
meshtastic_MeshPacket *PositionModule::allocPositionPacket(uint32_t atPrecision)
{
    if (atPrecision == 0) {
        LOG_DEBUG("Skip location send: precision 0");
        return nullptr;
    }

    const meshtastic_NodeInfoLite *node = service->refreshLocalMeshNode(); // should guarantee there is now a position

    // configuration of POSITION packet
    //   consider making this a function argument?
    uint32_t pos_flags = config.position.position_flags;

    // Populate a Position struct with ONLY the requested fields
    meshtastic_Position p = meshtastic_Position_init_default; //   Start with an empty structure
    // if localPosition is totally empty, put our last saved position (lite) in there
    if (localPosition.latitude_i == 0 && localPosition.longitude_i == 0) {
        meshtastic_PositionLite cachedSelf;
        if (nodeDB->copyNodePosition(node->num, cachedSelf))
            nodeDB->setLocalPosition(TypeConversions::ConvertToPosition(cachedSelf));
    }

    if (localPosition.latitude_i == 0 && localPosition.longitude_i == 0) {
        LOG_WARN("Skip position send: lat/lon zero");
        return nullptr;
    }

    // lat/lon are unconditionally included - IF AVAILABLE!
    LOG_DEBUG("Send location with precision %i", atPrecision);
    p.latitude_i = localPosition.latitude_i;
    p.longitude_i = localPosition.longitude_i;
    p.has_latitude_i = true;
    p.has_longitude_i = true;
    applyPositionPrecision(p, atPrecision);
    // Always use NTP / GPS time if available
    if (getValidTime(RTCQualityNTP) > 0) {
        p.time = getValidTime(RTCQualityNTP);
    } else if (rtc_found.address != ScanI2C::ADDRESS_NONE.address) {
        LOG_INFO("Use RTC time for position");
        p.time = getValidTime(RTCQualityDevice);
    } else if (getRTCQuality() < RTCQualityNTP) {
        LOG_INFO("Strip low RTCQuality (%d) time from position", getRTCQuality());
        p.time = 0;
    }

    if (config.position.fixed_position) {
        p.location_source = meshtastic_Position_LocSource_LOC_MANUAL;
    } else {
        p.location_source = localPosition.location_source;
    }

    copyAltitudeFields(p, localPosition, pos_flags);

    if (pos_flags & meshtastic_Config_PositionConfig_PositionFlags_DOP) {
        if (pos_flags & meshtastic_Config_PositionConfig_PositionFlags_HVDOP) {
            p.HDOP = localPosition.HDOP;
            p.VDOP = localPosition.VDOP;
        } else
            p.PDOP = localPosition.PDOP;
    }

    if (pos_flags & meshtastic_Config_PositionConfig_PositionFlags_SATINVIEW)
        p.sats_in_view = localPosition.sats_in_view;

    if (pos_flags & meshtastic_Config_PositionConfig_PositionFlags_TIMESTAMP)
        p.timestamp = localPosition.timestamp;

    if (pos_flags & meshtastic_Config_PositionConfig_PositionFlags_SEQ_NO) {
        // Only count position packets that we actually put together, and only when the caller
        // asked for the field at all.
        //
        // Wraps from UINT32_MAX to 0 on the first packet after a boot, and a zero-valued field is
        // not serialized in proto3, so that packet omits seq_number and is recognisable as a
        // reboot. Every later packet counts up 1, 2, 3, ...
        positionSequenceNumber++;
        p.seq_number = positionSequenceNumber;
    }

    if (pos_flags & meshtastic_Config_PositionConfig_PositionFlags_HEADING) {
        p.ground_track = localPosition.ground_track;
        p.has_ground_track = true;
    }

    if (pos_flags & meshtastic_Config_PositionConfig_PositionFlags_SPEED) {
        p.ground_speed = localPosition.ground_speed;
        p.has_ground_speed = true;
    }

    LOG_INFO("Position packet: time=%i lat=%i lon=%i", p.time, p.latitude_i, p.longitude_i);

#ifndef MESHTASTIC_EXCLUDE_ATAK
    // TAK Tracker devices should send their position in a TAK packet over the ATAK port. That packet is built from
    // localPosition, not from p above, so a privacy zone is applied here to a copy. Channel precision has never applied
    // to TAK and still doesn't.
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_TAK_TRACKER) {
        const uint32_t privacyClamp = getPositionPrivacyClamp();
        if (privacyClamp == 0)
            return nullptr;
        meshtastic_Position takPosition = meshtastic_Position_init_default;
        takPosition.latitude_i = localPosition.latitude_i;
        takPosition.longitude_i = localPosition.longitude_i;
        applyPositionPrecision(takPosition, std::min<uint32_t>(32, privacyClamp));
        return allocAtakPli(takPosition.latitude_i, takPosition.longitude_i);
    }
#endif

    return allocDataProtobuf(p);
}

meshtastic_MeshPacket *PositionModule::allocReply()
{
#ifndef MESHTASTIC_EXCLUDE_ATAK
    // A TAK tracker would answer with a TAK PLI, which the Meshtastic clients that send position requests drop.
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_TAK_TRACKER) {
        LOG_DEBUG("Skip Position reply: TAK tracker");
        ignoreRequest = true; // no reply and no NAK, as for the throttle below
        return nullptr;
    }
#endif
    if (config.device.role != meshtastic_Config_DeviceConfig_Role_LOST_AND_FOUND && lastSentReply &&
        Throttle::isWithinTimespanMs(lastSentReply, 3 * 60 * 1000)) {
        LOG_DEBUG("Skip Position reply: sent one <3min ago");
        ignoreRequest = true; // Mark it as ignored for MeshModule
        return nullptr;
    }

    meshtastic_MeshPacket *reply = allocPositionPacket(precision);
    if (reply) {
        lastSentReply = Time::skipZero(Time::getMillis()); // Track when we sent this reply
    }
    return reply;
}

void PositionModule::replyOnPositionChannel(const meshtastic_MeshPacket &req)
{
    uint8_t positionChannel;
    if (!findPositionChannel(positionChannel)) {
        LOG_DEBUG("Skip position reply to 0x%08x: position sharing disabled on all channels", getFrom(&req));
        return;
    }
    if (!service)
        return;

    precision = getPositionPrecisionForChannel(positionChannel);
    meshtastic_MeshPacket *reply = allocReply(); // reply throttle + precision-0/no-fix guards live here
    if (!reply)
        return;

    if (!setReplyTo(reply, req)) {
        packetPool.release(reply);
        return;
    }
    const PathRef replyPath = radioPathService.pathOfPacket(*reply);
    // The position channel, if it can be used on the path the request came in on
    if (!replyPath.valid() || (channels.channelReceivesOnPath(positionChannel, replyPath) &&
                               radioPathService.bindPacket(reply, replyPath, positionChannel)))
        reply->channel = positionChannel;
    LOG_INFO("Reply to position request from 0x%08x on position channel %u", getFrom(&req), positionChannel);
    service->sendToMesh(reply);
}

meshtastic_MeshPacket *PositionModule::allocAtakPli(int32_t latitude_i, int32_t longitude_i)
{
    LOG_INFO("Send TAK V2 PLI packet");
    meshtastic_MeshPacket *mp = allocDataPacket();
    if (!mp)
        return nullptr;

    meshtastic_TAKPacketV2 takPacket = meshtastic_TAKPacketV2_init_zero;
    takPacket.cot_type_id = meshtastic_CotType_CotType_a_f_G_U_C;
    AtakPluginModule::fillSender(takPacket);
    takPacket.latitude_i = latitude_i;
    takPacket.longitude_i = longitude_i;
    takPacket.altitude = localPosition.altitude_hae;
    takPacket.speed = groundSpeedKmhToCmPerSec(localPosition.ground_speed);
    // ground_track is stored as degrees * 1e5, course field expects degrees * 100
    int32_t course = localPosition.ground_track / 1000;
    if (course < 0)
        course = 0;
    else if (course > 36000)
        course = 36000;
    takPacket.course = static_cast<uint16_t>(course);
    takPacket.battery = powerStatus->getBatteryChargePercent();

    // Map position source to CoT how/geo_src/alt_src
    if (config.position.fixed_position || localPosition.location_source == meshtastic_Position_LocSource_LOC_MANUAL) {
        takPacket.how = meshtastic_CotHow_CotHow_h_e;
        takPacket.geo_src = meshtastic_GeoPointSource_GeoPointSource_USER;
        takPacket.alt_src = meshtastic_GeoPointSource_GeoPointSource_USER;
    } else {
        takPacket.how = meshtastic_CotHow_CotHow_m_g;
        takPacket.geo_src = meshtastic_GeoPointSource_GeoPointSource_GPS;
        takPacket.alt_src = meshtastic_GeoPointSource_GeoPointSource_GPS;
    }

    strncpy(takPacket.device_callsign, owner.long_name, sizeof(takPacket.device_callsign) - 1);
    takPacket.device_callsign[sizeof(takPacket.device_callsign) - 1] = '\0';

    // CoT uid - ATAK drops PLI entities with empty uid; derive stable "!<nodenum>" id.
    snprintf(takPacket.uid, sizeof(takPacket.uid), "!%08x", nodeDB->getNodeNum());

    if (!AtakPluginModule::setPayload(mp, takPacket)) {
        LOG_ERROR("TAK V2 PLI packet encode failed");
        packetPool.release(mp);
        return nullptr;
    }

    LOG_TRACE("TAK V2 PLI payload: %u bytes", mp->decoded.payload.size);
    return mp;
}

bool PositionModule::sendOurPosition()
{
    bool requestReplies = currentGeneration != radioGeneration;

    uint8_t positionChannel;
    if (findPositionChannel(positionChannel)) {
        sharingOffAnnounced = false; // callers that bypass the runOnce() gate (AdminModule) must re-arm the off notice too
        LOG_INFO("Send pos@%x:6 to mesh (wantReplies=%d)", localPosition.timestamp, requestReplies);
        if (!sendOurPosition(NODENUM_BROADCAST, requestReplies, positionChannel))
            return false;
        currentGeneration = radioGeneration; // only a send that went out consumes the channel change
        return true;
    }
    LOG_INFO("Skip pos@%x:6 broadcast; position sharing disabled on all channels", localPosition.timestamp);
    return false;
}

// Position broadcasts are opt-in per channel in 2.8, but our own position still plays to the
// connected phone/UI at full precision, like telemetry does. This copy never touches the mesh,
// except that a privacy zone still applies: the point of a zone is that nothing leaves at full precision.
// Returns true only when a packet was actually handed to the phone queue, so the caller can
// hold off the cadence stamp (and retry soon) after a guard or allocation failure.
bool PositionModule::sendOurPositionToPhone()
{
    if (!config.position.fixed_position && !nodeDB->hasLocalPositionSinceBoot())
        return false; // Same stale-restored-position guard as sendOurPosition()

    const uint32_t phonePrecision = std::min<uint32_t>(32, getPositionPrivacyClamp());
    meshtastic_MeshPacket *p = allocPositionPacket(phonePrecision);
    if (p == nullptr)
        return false;

    p->to = NODENUM_BROADCAST;
    p->decoded.want_response = false;
    p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
    service->sendToPhone(p);
    return true;
}

bool PositionModule::sendOurPosition(NodeNum dest, bool wantReplies, uint8_t channel)
{
    if (!config.position.fixed_position && !nodeDB->hasLocalPositionSinceBoot()) {
        LOG_DEBUG("Skip position send; no fresh position since boot");
        return false;
    }

    // cancel any not yet sent (now stale) position packets
    if (prevPacketId) // if we wrap around to zero, we'll simply fail to cancel in that rare case (no big deal)
        service->cancelSending(prevPacketId);

    // Set the class precision value for this particular packet.
    precision = getPositionPrecisionForChannel(channel);

#ifndef MESHTASTIC_EXCLUDE_ATAK
    // A PLI can't say its fix is coarse, so a TAK Tracker sends one only at full precision (never on a public key)
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_TAK_TRACKER && precision < 32) {
        if (!sleepOnNextExecution) // keep an armed sleep's deadline: refusals can repeat faster than it
            armTrackerSleep();     // nothing to send until the channel changes, so a power-saving tracker still sleeps
        return false;
    }
#endif

    meshtastic_MeshPacket *p = allocPositionPacket(precision);
    if (p == nullptr) {
        LOG_DEBUG("allocPositionPacket returned a nullptr");
        return false;
    }

    p->to = dest;
    p->decoded.want_response = config.device.role == meshtastic_Config_DeviceConfig_Role_TRACKER ? false : wantReplies;
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_TRACKER ||
        config.device.role == meshtastic_Config_DeviceConfig_Role_TAK_TRACKER)
        p->priority = meshtastic_MeshPacket_Priority_RELIABLE;
    else
        p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
    prevPacketId = p->id;

    if (channel > 0)
        p->channel = channel;

    // Rejected (full TX queue, duty cycle abort) means released unsent: never stamp the cadence.
    ErrorCode res = service->sendToMesh(p, RX_SRC_LOCAL, true);
    if (res != ERRNO_OK && res != ERRNO_SHOULD_RELEASE) {
        LOG_WARN("Position send rejected by router: 0x%x", res);
        return false;
    }

    armTrackerSleep();
    return true;
}

void PositionModule::armTrackerSleep()
{
    if (!IS_ONE_OF(config.device.role, meshtastic_Config_DeviceConfig_Role_TRACKER,
                   meshtastic_Config_DeviceConfig_Role_TAK_TRACKER) ||
        !config.power.is_power_saving)
        return;
    sleepOnNextExecution = true;
    sleepHeldOff = recentInputHoldsOffSleep();
    if (sleepHeldOff)
        LOG_DEBUG("Sleep held off while user input is recent");
    else
        announceSleep();
    setIntervalFromNow(FIVE_SECONDS_MS);
}

void PositionModule::announceSleep()
{
    meshtastic_ClientNotification *notification = clientNotificationPool.allocZeroed();
    if (notification) {
        notification->level = meshtastic_LogRecord_Level_INFO;
        notification->type = meshtastic_ClientNotification_NotificationType_POSITION_SENT_SLEEPING;
        notification->time = getValidTime(RTCQualityFromNet);
        sprintf(notification->message, "Sleeping for %us in a moment",
                Default::getConfiguredOrDefaultMs(config.position.position_broadcast_secs, default_broadcast_interval_secs) /
                    1000U);
        service->sendClientNotification(notification);
    }
    LOG_DEBUG("Start next execution in 5s, then sleep");
}

#define RUNONCE_INTERVAL 5000;

bool PositionModule::positionUnchangedSinceLastSend(const meshtastic_PositionLite &selfPos, bool useConfiguredPrecision)
{
    if (lastGpsLatitude == 0 && lastGpsLongitude == 0)
        return false; // no prior broadcast to compare against

    // Broadcast channel = the one sendOurPosition() would pick (first with non-zero on-wire
    // precision). Default nodes gauge movement at that on-wire (public-clamped) resolution;
    // trackers use their own configured (unclamped) precision so finer moves still count.
    uint32_t precisionBits = 0;
    uint8_t ch;
    if (findPositionChannel(ch)) {
        precisionBits =
            useConfiguredPrecision ? getPositionPrecisionForChannel(channels.getByIndex(ch)) : getPositionPrecisionForChannel(ch);
    }

    return positionWithinPrecisionCell(selfPos.latitude_i, selfPos.longitude_i, lastGpsLatitude, lastGpsLongitude, precisionBits);
}

void PositionModule::copyAltitudeFields(meshtastic_Position &to, const meshtastic_Position &from, uint32_t flags)
{
    if (!(flags & meshtastic_Config_PositionConfig_PositionFlags_ALTITUDE))
        return;
    if (flags & meshtastic_Config_PositionConfig_PositionFlags_ALTITUDE_MSL) {
        to.altitude = from.altitude;
        to.has_altitude = from.has_altitude;
    } else {
        to.altitude_hae = from.altitude_hae;
        to.has_altitude_hae = from.has_altitude_hae;
    }
    if (flags & meshtastic_Config_PositionConfig_PositionFlags_GEOIDAL_SEPARATION) {
        to.altitude_geoidal_separation = from.altitude_geoidal_separation;
        to.has_altitude_geoidal_separation = from.has_altitude_geoidal_separation;
    }
}

bool PositionModule::positionWithinPrecisionCell(int32_t aLat, int32_t aLon, int32_t bLat, int32_t bLon, uint32_t precision)
{
    if (precision == 0 || precision >= 32)
        return false; // sharing disabled or full precision: no coarse cell to hold within

    return truncateCoordinate(aLat, precision) == truncateCoordinate(bLat, precision) &&
           truncateCoordinate(aLon, precision) == truncateCoordinate(bLon, precision);
}

bool PositionModule::shouldSendPositionToPhone(bool hasValidPosition, bool phoneQueueEmpty, bool everSentToPhone, uint32_t nowMs,
                                               uint32_t lastSentMs, uint32_t intervalMs)
{
    if (!hasValidPosition || !phoneQueueEmpty)
        return false;
    return !everSentToPhone || (nowMs - lastSentMs) >= intervalMs;
}

uint32_t PositionModule::effectiveBroadcastIntervalMs(uint32_t configuredIntervalMs, bool stationary, uint32_t stationaryFloorMs)
{
    if (stationary && stationaryFloorMs > configuredIntervalMs)
        return stationaryFloorMs;
    return configuredIntervalMs;
}

uint32_t PositionModule::groundSpeedKmhToCmPerSec(uint32_t kmh)
{
    // 1 km/h = 100000 cm / 3600 s = 250/9 cm/s
    const uint64_t cmPerSec = (static_cast<uint64_t>(kmh) * 250 + 4) / 9;
    return cmPerSec > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(cmPerSec);
}

int32_t PositionModule::runOnce()
{
    if (sleepOnNextExecution == true) {
        if (recentInputHoldsOffSleep()) {
            if (!sleepHeldOff)
                LOG_DEBUG("Hold off sleep, user input is recent");
            sleepHeldOff = true;
        } else if (sleepHeldOff) {
            // The phone was not told while sleep was held off: tell it now and sleep on the next run
            sleepHeldOff = false;
            announceSleep();
            return FIVE_SECONDS_MS;
        } else {
            sleepOnNextExecution = false;
            uint32_t nightyNightMs = Default::getConfiguredOrDefaultMs(config.position.position_broadcast_secs);
            LOG_DEBUG("Sleep %ims, then wake to send position", nightyNightMs);
            doDeepSleep(nightyNightMs, false, false);
        }
    }

    const meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(nodeDB->getNodeNum());
    if (node == nullptr)
        return RUNONCE_INTERVAL;

#if !MESHTASTIC_EXCLUDE_WAYPOINT
    // An exit dwell only ends on a later evaluation. Without GPS nothing else calls for one, so a fixed-position
    // node that deletes its last zone would hold the tighter clamp until it rebooted.
    if (geofenceModule && geofenceModule->privacyDwellPending())
        geofenceModule->reevaluateOurPosition();
#endif

    uint32_t now = Time::stampMillis();

    // Local-only delivery, so it runs regardless of mesh opt-in state or channel utilization.
    // Only send while the queue is empty (phone assumed connected), like telemetry. The cadence
    // stamp only advances when a packet was actually queued, so a guard or allocation failure
    // retries on the next tick instead of waiting out a full interval.
    if (shouldSendPositionToPhone(nodeDB->hasValidPosition(node), service->isToPhoneQueueEmpty(), hasSentPositionToPhone, now,
                                  lastPhoneSendMs, sendToPhoneIntervalMs) &&
        sendOurPositionToPhone()) {
        hasSentPositionToPhone = true;
        lastPhoneSendMs = now;
    }

    // We limit our GPS broadcasts to a max rate
    uint32_t intervalMs = Default::getConfiguredOrDefaultMsScaled(
        config.position.position_broadcast_secs, default_broadcast_interval_secs, numOnlineNodes, TrafficType::POSITION);
    uint32_t msSinceLastSend = now - lastGpsSend;
    positionSharingEnabled(false); // keeps the off-notice latch current on ticks the channel-util check below cuts short
    // Only send packets if the channel util. is less than 25% utilized or we're a tracker with less than 40% utilized.
    if (!airTime->isTxAllowedChannelUtil(config.device.role != meshtastic_Config_DeviceConfig_Role_TRACKER &&
                                         config.device.role != meshtastic_Config_DeviceConfig_Role_TAK_TRACKER)) {
        return RUNONCE_INTERVAL;
    }

    // Hold to the stationary floor when fixed_position (every role: pinning yourself forfeits the
    // exception) or when stationary. A real move still goes out early via smart-broadcast below.
    // Not-fixed exceptions: lost-and-found broadcasts freely; trackers judge movement at their
    // own (unclamped) precision rather than the on-wire one (useConfiguredPrecision).
    const auto role = config.device.role;
    bool stationary = config.position.fixed_position;
    if (!stationary && role != meshtastic_Config_DeviceConfig_Role_LOST_AND_FOUND && nodeDB->hasValidPosition(node)) {
        const bool isTracker =
            IS_ONE_OF(role, meshtastic_Config_DeviceConfig_Role_TRACKER, meshtastic_Config_DeviceConfig_Role_TAK_TRACKER);
        meshtastic_PositionLite selfPos;
        if (nodeDB->copyNodePosition(node->num, selfPos))
            stationary = positionUnchangedSinceLastSend(selfPos, /*useConfiguredPrecision=*/isTracker);
    }
    uint32_t effectiveIntervalMs =
        effectiveBroadcastIntervalMs(intervalMs, stationary, (uint32_t)default_position_stationary_broadcast_secs * 1000UL);

    if (lastGpsSend == 0 || msSinceLastSend >= effectiveIntervalMs) {
        // A policy skip leaves lastGpsSend alone: it does not advance the cadence, so a send already due goes on opt-in
        if (nodeDB->hasValidPosition(node) && positionSharingEnabled(true) && sendOurPosition()) {
            lastGpsSend = now;

            meshtastic_PositionLite selfPos;
            if (nodeDB->copyNodePosition(node->num, selfPos)) {
                lastGpsLatitude = selfPos.latitude_i;
                lastGpsLongitude = selfPos.longitude_i;
            }

            if (transmitHistory)
                transmitHistory->setLastSentToMesh(meshtastic_PortNum_POSITION_APP);
            if (config.device.role == meshtastic_Config_DeviceConfig_Role_LOST_AND_FOUND) {
                sendLostAndFoundText();
            }
        }
    } else if (config.position.position_broadcast_smart_enabled) {
        const meshtastic_NodeInfoLite *node2 = service->refreshLocalMeshNode(); // should guarantee there is now a position

        if (nodeDB->hasValidPosition(node2)) {
            meshtastic_PositionLite selfPos;
            if (!nodeDB->copyNodePosition(node->num, selfPos))
                return RUNONCE_INTERVAL; // Defensive: hasValidPosition should imply this is non-null
            trySmartBroadcast(selfPos, now);
        }
    }

    return RUNONCE_INTERVAL; // to save power only wake for our callback occasionally
}

void PositionModule::sendLostAndFoundText()
{
    // The position packet that precedes this text already honors a privacy zone, so the text has to as well -- otherwise
    // the beacon spells out in plain language exactly what the zone just withheld.
    const uint32_t privacyClamp = getPositionPrivacyClamp();
    if (privacyClamp == 0)
        return;
    const uint32_t textPrecision = std::min<uint32_t>(32, privacyClamp);

    meshtastic_MeshPacket *p = allocDataPacket();
    if (!p)
        return;
    p->to = NODENUM_BROADCAST;
    char message[128];
    int written = snprintf(message, sizeof(message), "🚨I'm lost! Lat / Lon: %f, %f\a",
                           (truncateCoordinate(lastGpsLatitude, textPrecision) * 1e-7),
                           (truncateCoordinate(lastGpsLongitude, textPrecision) * 1e-7));
    p->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    p->want_ack = false;
    if (written < 0) {
        // snprintf encoding error - send an empty payload rather than uninitialized bytes.
        p->decoded.payload.size = 0;
    } else {
        // Clamp to buffer capacity (snprintf returns "would-have-written" which can exceed the buffer).
        const size_t msg_len = std::min(static_cast<size_t>(written), sizeof(message) - 1);
        p->decoded.payload.size = msg_len;
        if (msg_len > 0) {
            memcpy(p->decoded.payload.bytes, message, msg_len);
        }
    }

    service->sendToMesh(p, RX_SRC_LOCAL, true);
}

// Helper: return imprecise (truncated + centered) lat/lon as int32 using current precision
static inline void computeImpreciseLatLon(int32_t inLat, int32_t inLon, uint8_t precisionBits, int32_t &outLat, int32_t &outLon)
{
    if (precisionBits > 0 && precisionBits < 32) {
        // Build mask for top 'precisionBits' bits of a 32-bit unsigned field
        const uint32_t mask = (precisionBits == 32) ? UINT32_MAX : (UINT32_MAX << (32 - precisionBits));
        // Note: latitude_i/longitude_i are stored as signed 32-bit in meshtastic code but
        // the bitmask logic used previously operated as unsigned-preserve that behavior by
        // casting to uint32_t for masking, then back to int32_t.
        uint32_t lat_u = static_cast<uint32_t>(inLat) & mask;
        uint32_t lon_u = static_cast<uint32_t>(inLon) & mask;

        // Add the "center of cell" offset used elsewhere:
        // The code previously added (1 << (31 - precision)) to produce the middle of the possible location.
        uint32_t center_offset = (1u << (31 - precisionBits));
        lat_u += center_offset;
        lon_u += center_offset;

        outLat = static_cast<int32_t>(lat_u);
        outLon = static_cast<int32_t>(lon_u);
    } else {
        // full precision: return input unchanged
        outLat = inLat;
        outLon = inLon;
    }
}

struct SmartPosition PositionModule::getDistanceTraveledSinceLastSend(meshtastic_PositionLite currentPosition)
{
    const uint32_t distanceTravelThreshold =
        Default::getConfiguredOrDefault(config.position.broadcast_smart_minimum_distance, 100);

    int32_t lastLatImprecise, lastLonImprecise;
    int32_t currentLatImprecise, currentLonImprecise;

    computeImpreciseLatLon(lastGpsLatitude, lastGpsLongitude, precision, lastLatImprecise, lastLonImprecise);
    computeImpreciseLatLon(currentPosition.latitude_i, currentPosition.longitude_i, precision, currentLatImprecise,
                           currentLonImprecise);

    float distMeters = GeoCoord::latLongToMeter(lastLatImprecise * 1e-7, lastLonImprecise * 1e-7, currentLatImprecise * 1e-7,
                                                currentLonImprecise * 1e-7);

    float distanceTraveled = fabsf(distMeters);

    return SmartPosition{.distanceTraveled = distanceTraveled,
                         .distanceThreshold = distanceTravelThreshold,
                         .hasTraveledOverThreshold = distanceTraveled >= distanceTravelThreshold};
}

bool PositionModule::positionSharingEnabled(bool announceOff)
{
    uint8_t channel;
    if (findPositionChannel(channel)) {
        sharingOffAnnounced = false;
        return true;
    }
    if (announceOff && !sharingOffAnnounced) {
        LOG_INFO("Position broadcasts off: no channel shares position");
        sharingOffAnnounced = true;
    }
    return false;
}

void PositionModule::trySmartBroadcast(const meshtastic_PositionLite &selfPos, uint32_t nowMs)
{
    if (!positionSharingEnabled(false))
        return; // quiet: runOnce() announces the policy skip

    auto smartPosition = getDistanceTraveledSinceLastSend(selfPos);
    if (!smartPosition.hasTraveledOverThreshold)
        return;

    if (!Throttle::hasElapsed(lastGpsSend, minimumTimeThreshold)) {
        LOG_DEBUG_GPS("Skip smart broadcast: time throttled");
        return;
    }

    uint32_t msSinceLastSend = nowMs - lastGpsSend;
    if (!sendOurPosition())
        return;

    lastGpsSend = Time::skipZero(nowMs); // nowMs is a parameter, so guard at the store as well
    if (transmitHistory)
        transmitHistory->setLastSentToMesh(meshtastic_PortNum_POSITION_APP);
    LOG_DEBUG("Sent smart pos@%x:6 to mesh (distanceTraveled=%fm, minDistanceThreshold=%im, timeElapsed=%ims, "
              "minTimeInterval=%ims)",
              localPosition.timestamp, smartPosition.distanceTraveled, smartPosition.distanceThreshold, msSinceLastSend,
              minimumTimeThreshold);
    lastGpsLatitude = selfPos.latitude_i;
    lastGpsLongitude = selfPos.longitude_i;
}

void PositionModule::handleNewPosition()
{
    const meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(nodeDB->getNodeNum());
    const meshtastic_NodeInfoLite *node2 = service->refreshLocalMeshNode(); // should guarantee there is now a position
#if !MESHTASTIC_EXCLUDE_WAYPOINT
    // Our own GPS moving is the main way we cross a privacy zone, so re-resolve the clamp before anything sends.
    if (geofenceModule)
        geofenceModule->reevaluateOurPosition();
#endif
    // We limit our GPS broadcasts to a max rate
    if (nodeDB->hasValidPosition(node2)) {
        meshtastic_PositionLite selfPos;
        if (!nodeDB->copyNodePosition(node->num, selfPos))
            return;
        trySmartBroadcast(selfPos, Time::stampMillis());
    }
}

#endif
