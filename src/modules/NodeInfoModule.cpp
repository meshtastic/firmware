#include "NodeInfoModule.h"
#include "AdminKeys.h"
#include "Default.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "NodeStatus.h"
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
    adminRequestForCurrentRequest = false;

    if (mp.from == nodeDB->getNodeNum()) {
        LOG_WARN("Ignoring packet supposed to be from our own node: 0x%08x", mp.from);
        return false;
    }

    auto p = *pptr;

    // Suppress replies to senders we've replied to recently (12H window); allocReply() records the reply.
    if (mp.decoded.want_response && !isFromUs(&mp)) {
        const NodeNum sender = getFrom(&mp);
        // Only a verified signature proves `from`, and it verified against the key NodeDB now holds for it.
        meshtastic_NodeInfoLite_public_key_t senderKey = {0, {0}};
        adminRequestForCurrentRequest =
            mp.xeddsa_signed && nodeDB->copyPublicKeyAuthoritative(sender, senderKey) && AdminKeys::isAuthorized(senderKey.bytes);
        // A local dedup window, not a wall-clock reading - uptime avoids RTC jumps and replayed
        // packets' stale rx_time perturbing it. Seconds, not millis - this is a wide window.
        auto it = lastNodeInfoSeen.find(sender);
        if (!adminRequestForCurrentRequest && it != lastNodeInfoSeen.end() &&
            (uint32_t)(Time::getUptimeSecs() - it->second) < NodeInfoReplySuppressSeconds) {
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

bool NodeInfoModule::sendOurNodeInfo(NodeNum dest, bool wantReplies, uint8_t channel, bool _shorterTimeout)
{
    // cancel any not yet sent (now stale) position packets
    if (prevPacketId) // if we wrap around to zero, we'll simply fail to cancel in that rare case (no big deal)
        service->cancelSending(prevPacketId);
    shorterTimeout = _shorterTimeout;
    deferHistoryStamp = true;
    DEBUG_HEAP_BEFORE;
    meshtastic_MeshPacket *p = allocReply();
    DEBUG_HEAP_AFTER("NodeInfoModule::sendOurNodeInfo", p);
    deferHistoryStamp = false;
    shorterTimeout = false; // consumed by allocReply(); a refused send must not leave the next request on the interactive gate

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

        prevPacketId = p->id;

        const ErrorCode res = service->sendToMesh(p);
        // A rejected send never reached the air, so it neither defers the routine broadcast nor
        // consumes a pending channel change. sendToMesh() has already released the packet.
        if (res != ERRNO_OK && res != ERRNO_SHOULD_RELEASE) {
            LOG_WARN("NodeInfo send rejected (err=%d)", res);
            return false;
        }
        if (transmitHistory)
            transmitHistory->setLastSentToMesh(meshtastic_PortNum_NODEINFO_APP);
        // Our NodeInfo just went on the air, so the routine broadcast is due a full interval from now
        // rather than from the last tick - an ad-hoc send otherwise leaves the periodic copy right behind it.
        setIntervalFromNow(
            Default::getConfiguredOrDefaultMs(config.device.node_info_broadcast_secs, default_node_info_broadcast_secs));
        return true;
    }
    return false;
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
    uint32_t lastNodeInfo = transmitHistory ? transmitHistory->getLastSentToMeshMillis(meshtastic_PortNum_NODEINFO_APP) : 0;
    const bool interactive = shorterTimeout || (adminRequestForCurrentRequest && isReplyingToExternalRequest);
    if (!interactive && lastNodeInfo && Throttle::isWithinTimespanMs(lastNodeInfo, timeoutMs)) {
        LOG_DEBUG("Skip send NodeInfo since we sent it <%us ago", timeoutMs / 1000);
        ignoreRequest = true; // Mark it as ignored for MeshModule
        return NULL;
    } else if (interactive && lastNodeInfo && Throttle::isWithinTimespanMs(lastNodeInfo, 60 * 1000)) {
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
        if (transmitHistory && !deferHistoryStamp)
            transmitHistory->setLastSentToMesh(meshtastic_PortNum_NODEINFO_APP);
        // Only an answered request starts the 12-hour window: one the floor refused must be answered later.
        if (isReplyingToExternalRequest) {
            lastNodeInfoSeen[getFrom(currentRequest)] = Time::getUptimeSecs();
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
        return !nodeDB->getMeshNode(entry.first) || (uint32_t)(nowSecs - entry.second) >= NodeInfoReplySuppressSeconds;
    });

    // Evict by largest elapsed time rather than smallest stamp, so the victim is still the oldest
    // entry if the uptime counter ever wraps underneath us.
    while (!lastNodeInfoSeen.empty() && lastNodeInfoSeen.size() > maxEntries) {
        auto oldestIt = std::max_element(
            lastNodeInfoSeen.begin(), lastNodeInfoSeen.end(),
            [nowSecs](const std::pair<const NodeNum, uint32_t> &lhs, const std::pair<const NodeNum, uint32_t> &rhs) {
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
