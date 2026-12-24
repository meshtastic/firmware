#include "NodeInfoModule.h"
#include "Default.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "NodeStatus.h"
#include "RadioPathService.h"
#include "Router.h"
#include "TransmitHistory.h"
#include "UptimeClock.h"
#include "configuration.h"
#include "gps/RTC.h"
#include "main.h"
#include <Throttle.h>
#include <algorithm>

#ifndef USERPREFS_NODEINFO_REPLY_SUPPRESS_SECS
#define USERPREFS_NODEINFO_REPLY_SUPPRESS_SECS (12 * 60 * 60)
#endif

NodeInfoModule *nodeInfoModule;

static constexpr uint32_t NodeInfoReplySuppressSeconds = USERPREFS_NODEINFO_REPLY_SUPPRESS_SECS;

bool NodeInfoModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_User *pptr)
{
    suppressReplyForCurrentRequest = false;

    if (mp.from == nodeDB->getNodeNum()) {
        LOG_WARN("Ignoring packet supposed to be from our own node: 0x%08x", mp.from);
        return false;
    }

    auto p = *pptr;

    // Suppress replies to senders we've replied to recently (12H window); allocReply() records the reply.
    if (mp.decoded.want_response && !isFromUs(&mp)) {
        // A local dedup window, not a wall-clock reading - uptime avoids RTC jumps and replayed
        // packets' stale rx_time perturbing it. Seconds, not millis - this is a wide window.
        forgetReplacedPaths();
        auto it = lastNodeInfoSeen.find(seenKey(getFrom(&mp), ratePathForCurrentReply()));
        if (it != lastNodeInfoSeen.end() && (uint32_t)(Time::getUptimeSecs() - it->second) < NodeInfoReplySuppressSeconds) {
            suppressReplyForCurrentRequest = true;
        }
    }

    if (p.is_licensed != owner.is_licensed) {
        LOG_WARN("Invalid nodeInfo detected, is_licensed mismatch");
        return true;
    }
    NodeNum sourceNum = getFrom(&mp);
    // Broadcasts only: a unicast NodeInfo may be a reply TrafficManagement sent on the node's behalf,
    // which cannot be signed, so the exchange proceeds and updateUser refuses just the identity write.
    if (isBroadcast(mp.to) && nodeDB->refusesUnsignedIdentity(sourceNum, mp.channel, mp.xeddsa_signed)) {
        nodeDB->notifyRefusedIdentity(sourceNum, p);
        return true;
    }

    // Coerce user.id to be derived from the node number
    snprintf(p.id, sizeof(p.id), "!%08x", getFrom(&mp));

    // Outside Compatible, updateUser() refuses the identity write for a known signer sending unsigned,
    // so an unsigned unicast exchange still proceeds but cannot spoof the stored name.
    bool hasChanged = nodeDB->updateUser(getFrom(&mp), p, mp.channel, mp.xeddsa_signed, mp.pki_encrypted);

    bool wasBroadcast = isBroadcast(mp.to);

    // LOG_DEBUG("did encode");
    // if user has changed while packet was not for us, inform phone
    if (hasChanged && !wasBroadcast && !isToUs(&mp)) {
        auto packetCopy = packetPool.allocCopy(mp); // Keep a copy of the packet for later analysis
        if (packetCopy) {
            // Re-encode the user protobuf, as we have stripped out the user.id
            packetCopy->decoded.payload.size = pb_encode_to_bytes(
                packetCopy->decoded.payload.bytes, sizeof(packetCopy->decoded.payload.bytes), &meshtastic_User_msg, &p);

            service->sendToPhone(packetCopy);
        }
    }

    pruneLastNodeInfoCache();

    // LOG_DEBUG("did handleReceived");
    return false; // Let others look at this message also if they want
}

bool NodeInfoModule::sendOurNodeInfo(NodeNum dest, bool wantReplies, uint8_t channel, bool _shorterTimeout,
                                     const RxContext *arrival)
{
    forgetReplacedPaths();
    // cancel any not yet sent (now stale) NodeInfo
    if (radioPathService.singlePath() && prevPacketIds[0]) // a wrap to zero just means one is not cancelled
        service->cancelSending(prevPacketIds[0]);
    shorterTimeout = _shorterTimeout;
    deferHistoryStamp = true;
    const RxContext *replyArrival = (!radioPathService.singlePath() && arrival && rxContextIsValid(*arrival)) ? arrival : nullptr;
    RxContext replyRx;
    if (replyArrival) {
        replyRx = *replyArrival;
        replyRx.path = radioPathService.replyPathFor(replyRx.path, channel);
        replyArrival = &replyRx;
    }
    replyArrivalPending = replyArrival;
    DEBUG_HEAP_BEFORE;
    meshtastic_MeshPacket *p = allocReply();
    DEBUG_HEAP_AFTER("NodeInfoModule::sendOurNodeInfo", p);
    replyArrivalPending = nullptr;
    deferHistoryStamp = false;

    if (p) { // Check whether we didn't ignore it
        p->to = dest;
        bool requestWantResponse = (config.device.role != meshtastic_Config_DeviceConfig_Role_TRACKER &&
                                    config.device.role != meshtastic_Config_DeviceConfig_Role_SENSOR) &&
                                   wantReplies;

        p->decoded.want_response = requestWantResponse;
        if (_shorterTimeout)
            p->priority = meshtastic_MeshPacket_Priority_DEFAULT;
        else
            p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
        if (channel > 0) {
            LOG_DEBUG("Send ourNodeInfo to channel %d", channel);
            p->channel = channel;
        }

        if (replyArrival) {
            if (!radioPathService.validateRxContext(*replyArrival)) {
                LOG_WARN("Drop NodeInfo 0x%08x: stale arrival path", p->id);
                packetPool.release(p);
                shorterTimeout = false;
                return false;
            }
            const ChannelIndex replyChannel = radioPathService.channelForPath(replyArrival->path, p->channel);
            if (replyChannel == RADIO_PATH_CHANNEL_INVALID) {
                const uint8_t pathBit = replyArrival->path.id < MAX_RADIO_PATHS ? (uint8_t)(1u << replyArrival->path.id) : 0;
                if (!(noMemberWarnedMask & pathBit)) {
                    LOG_WARN("NodeInfo 0x%08x not sent: no channel member on arrival path %u", p->id,
                             (unsigned)replyArrival->path.id);
                    noMemberWarnedMask |= pathBit;
                }
                packetPool.release(p);
                shorterTimeout = false;
                return false;
            }
            if (!radioPathService.bindPacket(p, replyArrival->path, replyChannel)) {
                LOG_WARN("Drop NodeInfo 0x%08x: no arrival path", p->id);
                packetPool.release(p);
                shorterTimeout = false;
                return false;
            }
            p->channel = replyChannel;
            if (replyArrival->path.id < MAX_RADIO_PATHS)
                noMemberWarnedMask &= (uint8_t)~(1u << replyArrival->path.id);
        }

        const uint8_t pathId = (replyArrival && replyArrival->path.id < MAX_RADIO_PATHS) ? replyArrival->path.id : 0;
        // With several paths, only the one this replaces, and only now that it is certain to be sent
        if (!radioPathService.singlePath() && prevPacketIds[pathId])
            service->cancelSending(prevPacketIds[pathId]);
        prevPacketIds[pathId] = p->id;

        const ErrorCode res = service->sendToMesh(p);
        shorterTimeout = false;
        // A rejected send never reached the air, so it neither defers the routine broadcast nor
        // consumes a pending channel change. sendToMesh() has already released the packet.
        if (res != ERRNO_OK && res != ERRNO_SHOULD_RELEASE) {
            LOG_WARN("NodeInfo send rejected (err=%d)", res);
            return false;
        }
        stampNodeInfoSent(pathId);
        // Only a send on path 0 re-arms the routine broadcast; side answers must not postpone it.
        if (radioPathService.singlePath() || pathId == 0)
            setIntervalFromNow(
                Default::getConfiguredOrDefaultMs(config.device.node_info_broadcast_secs, default_node_info_broadcast_secs));
        return true;
    }
    return false;
}

void NodeInfoModule::forgetReplacedPaths()
{
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
    const uint32_t generation = radioPathService.generation();
    if (generation == pathGeneration)
        return;
    pathGeneration = generation;
    // Path 0 is still the configured one. Any other id can now stand for different radio settings.
    for (uint8_t i = 1; i < MAX_RADIO_PATHS; i++) {
        prevPacketIds[i] = 0;
        lastSentPathMsec[i] = 0;
    }
    noMemberWarnedMask = 0;
    std::erase_if(lastNodeInfoSeen, [](const auto &entry) { return entry.first.second != 0; });
#endif
}

uint8_t NodeInfoModule::ratePathForCurrentReply() const
{
    if (radioPathService.singlePath())
        return 0;
    RxContext rx;
    if (replyArrivalPending && rxContextIsValid(*replyArrivalPending))
        rx = *replyArrivalPending;
    else if (currentRequest)
        rx = radioPathService.rxContextFor(currentRequest);
    return (rxContextIsValid(rx) && rx.path.id < MAX_RADIO_PATHS) ? rx.path.id : 0;
}

void NodeInfoModule::stampNodeInfoSent(uint8_t pathId)
{
    if (radioPathService.singlePath() || pathId == 0) {
        if (transmitHistory)
            transmitHistory->setLastSentToMesh(meshtastic_PortNum_NODEINFO_APP);
    } else if (pathId < MAX_RADIO_PATHS) {
        lastSentPathMsec[pathId] = Time::skipZero(Time::getMillis());
    }
}

void NodeInfoModule::triggerImmediateNodeInfoCheck()
{
    LOG_DEBUG("NodeInfo: scheduling immediate periodic check");
    setIntervalFromNow(0);
}

meshtastic_MeshPacket *NodeInfoModule::allocReply()
{
    // Only apply suppression when actually replying to someone else's request, not for periodic broadcasts.
    const bool isReplyingToExternalRequest = currentRequest &&
                                             currentRequest->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
                                             currentRequest->decoded.portnum == meshtastic_PortNum_NODEINFO_APP &&
                                             currentRequest->decoded.want_response && !isFromUs(currentRequest);

    if (suppressReplyForCurrentRequest && isReplyingToExternalRequest) {
        LOG_DEBUG("Skip send NodeInfo since we heard the requester <12h ago");
        ignoreRequest = true;
        suppressReplyForCurrentRequest = false;
        return NULL;
    }

    if (!airTime->isTxAllowedChannelUtil(false)) {
        ignoreRequest = true; // Mark it as ignored for MeshModule
        LOG_DEBUG("Skip send NodeInfo > 40%% ch. util");
        return NULL;
    }

    // Use graduated scaling based on active mesh size (30 minute base, scales with congestion coefficient)
    uint32_t timeoutMs = Default::getConfiguredOrDefaultMsScaled(0, 30 * 60, nodeStatus->getNumOnline());
    // A licensed station's call-sign announcement is a regulatory interval, not a preference: ham mode
    // sets node_info_broadcast_secs to 600 s, which a set-config would otherwise clamp to an hour.
    // Never hold such a station past its own interval, whatever the floor and the scaling say.
    if (owner.is_licensed) {
        const uint32_t hamMs =
            Default::getConfiguredOrDefaultMs(config.device.node_info_broadcast_secs, default_node_info_broadcast_secs);
        if (hamMs < timeoutMs)
            timeoutMs = hamMs;
    }
    forgetReplacedPaths();
    const uint8_t ratePath = ratePathForCurrentReply();
    uint32_t lastNodeInfo =
        (radioPathService.singlePath() || ratePath == 0)
            ? (transmitHistory ? transmitHistory->getLastSentToMeshMillis(meshtastic_PortNum_NODEINFO_APP) : 0)
            : lastSentPathMsec[ratePath];
    if (!shorterTimeout && lastNodeInfo && Throttle::isWithinTimespanMs(lastNodeInfo, timeoutMs)) {
        LOG_DEBUG("Skip send NodeInfo since we sent it <%us ago", timeoutMs / 1000);
        ignoreRequest = true; // Mark it as ignored for MeshModule
        return NULL;
    } else if (shorterTimeout && lastNodeInfo && Throttle::isWithinTimespanMs(lastNodeInfo, 60 * 1000)) {
        // For interactive/urgent requests (e.g., user-triggered or implicit requests), use a shorter 60s timeout
        LOG_DEBUG("Skip send NodeInfo since we sent it <60s ago");
        ignoreRequest = true;
        return NULL;
    } else {
        ignoreRequest = false; // Don't ignore requests anymore
        meshtastic_User u = owner;

        // FIXME: Clear the user.id field since it should be derived from node number on the receiving end
        // u.id[0] = '\0';

        // Ensure our user.id is derived correctly
        strcpy(u.id, nodeDB->getNodeId().c_str());

        LOG_INFO("Send owner %s/%s/%s", u.id, u.long_name, u.short_name);
        meshtastic_MeshPacket *reply = allocDataProtobuf(u);
        if (!reply)
            return NULL; // no packet buffer: nothing goes out, so neither window below may start
        // The framework sends its own reply, so stamp here for that path. sendOurNodeInfo() stamps
        // after the router accepts the packet instead - a send that never went out must not throttle
        // the next one, and the floor it would sit out is 30 minutes.
        if (!deferHistoryStamp)
            stampNodeInfoSent(ratePath);
        // Only an answered request starts the 12-hour window: one the floor refused must be answered later.
        if (isReplyingToExternalRequest) {
            lastNodeInfoSeen[seenKey(getFrom(currentRequest), ratePath)] = Time::getUptimeSecs();
            pruneLastNodeInfoCache();
        }
        return reply;
    }
}

void NodeInfoModule::pruneLastNodeInfoCache()
{
    if (!nodeDB || !nodeDB->meshNodes)
        return;

    const size_t maxEntries = nodeDB->meshNodes->size();
    const uint32_t nowSecs = Time::getUptimeSecs();

    // Drop entries for nodes we no longer know, and any stamp already past the suppression window:
    // it can only decide "don't suppress", so keeping it buys nothing.
    std::erase_if(lastNodeInfoSeen, [nowSecs](const auto &entry) {
        return !nodeDB->getMeshNode(seenNode(entry.first)) || (uint32_t)(nowSecs - entry.second) >= NodeInfoReplySuppressSeconds;
    });

    // Evict by largest elapsed time rather than smallest stamp, so the victim is still the oldest
    // entry if the uptime counter ever wraps underneath us.
    while (!lastNodeInfoSeen.empty() && lastNodeInfoSeen.size() > maxEntries) {
        auto oldestIt =
            std::max_element(lastNodeInfoSeen.begin(), lastNodeInfoSeen.end(), [nowSecs](const auto &lhs, const auto &rhs) {
                return (uint32_t)(nowSecs - lhs.second) < (uint32_t)(nowSecs - rhs.second);
            });
        lastNodeInfoSeen.erase(oldestIt);
    }
}

NodeInfoModule::NodeInfoModule()
    : ProtobufModule("nodeinfo", meshtastic_PortNum_NODEINFO_APP, &meshtastic_User_msg), concurrency::OSThread("NodeInfo")
{
    isPromiscuous = true; // We always want to update our nodedb, even if we are sniffing on others

    setIntervalFromNow(setStartDelay()); // Send our initial owner announcement 30 seconds
                                         // after we start (to give network time to setup)
}

int32_t NodeInfoModule::runOnce()
{
    if (airTime->isTxAllowedAirUtil() && config.device.role != meshtastic_Config_DeviceConfig_Role_CLIENT_HIDDEN) {
        // If we changed channels, ask everyone else for their latest info
        bool requestReplies = currentGeneration != radioGeneration;
        LOG_INFO("Send our nodeinfo to mesh (wantReplies=%d)", requestReplies);
        if (sendOurNodeInfo(NODENUM_BROADCAST, requestReplies))
            currentGeneration = radioGeneration; // only a send that went out consumes the channel change
    }
    return Default::getConfiguredOrDefaultMs(config.device.node_info_broadcast_secs, default_node_info_broadcast_secs);
}
