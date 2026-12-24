#include "FloodingRouter.h"
#include "MeshTypes.h"
#include "NodeDB.h"
#include "RadioPathService.h"
#include "configuration.h"
#include "mesh-pb-constants.h"
#include "meshUtils.h"
#include "modules/RepeatScalingModule.h"
#include "modules/TextMessageModule.h"
#if !MESHTASTIC_EXCLUDE_TRACEROUTE
#include "modules/TraceRouteModule.h"
#endif

FloodingRouter::FloodingRouter() {}

/**
 * Send a packet on a suitable interface.  This routine will
 * later free() the packet to pool.  This routine is not allowed to stall.
 * If the txmit queue is full it might return an error
 */
ErrorCode FloodingRouter::send(meshtastic_MeshPacket *p)
{
    // Add any messages _we_ send to the seen message list (so we will ignore all retransmissions we see)
    p->relay_node = nodeDB->getLastByteOfNodeNum(getNodeNum()); // First set the relayer to us
    wasSeenRecently(p);                                         // FIXME, move this to a sniffSent method

    return Router::send(p);
}

bool FloodingRouter::shouldFilterReceived(const meshtastic_MeshPacket *p, const RxContext *rx)
{
    bool wasUpgraded = false;
    // Updates history; seenRecently stays true for a remembered packet even when its hop limit rose.
    bool seenRecently = wasSeenRecently(p, true, nullptr, nullptr, &wasUpgraded);

    // Handle hop_limit upgrade scenario for rebroadcasters
    if (wasUpgraded && perhapsHandleUpgradedPacket(p, rx)) {
        return true; // we handled it, so stop processing
    }

    if (!seenRecently && !wasUpgraded && textMessageModule) {
        seenRecently = textMessageModule->recentlySeen(p->id);
    }

    if (seenRecently) {
        printPacket("Ignore dupe incoming msg", p);
        rxDupe++;

        /* If the original transmitter is doing retransmissions (hopStart equals hopLimit) for a reliable transmission, e.g., when
        the ACK got lost, we will handle the packet again to make sure it gets an implicit ACK. */
        bool isRepeated = p->hop_start > 0 && p->hop_start == p->hop_limit;
        if (isRepeated) {
            LOG_DEBUG("Repeated reliable tx");
            // Check if it's still in the Tx queue on this path, if not, we have to relay it again
            if (!findInTxQueueOnPath(p->from, p->id, radioPathOfPacket(p))) {
                ReceivedFrameScope frame(*this, p, true); // reprocessPacket() decodes p in place
                if (reprocessPacket(p, rx))
                    perhapsRebroadcast(p);
            }
        } else {
            perhapsCancelDupe(p);
        }

        return true;
    }

    return Router::shouldFilterReceived(p);
}

bool FloodingRouter::perhapsHandleUpgradedPacket(const meshtastic_MeshPacket *p, const RxContext *rx)
{
    // We never relay our own packets: consume an upgraded copy with our number without touching the TX
    // queue, rather than let it fall through to the dupe handling (perhapsCancelDupe) as well.
    if (isFromUs(p))
        return true;

    // isRebroadcaster() is duplicated in perhapsRebroadcast(), but this avoids confusing log messages
    if (isRebroadcaster() && iface && p->hop_limit > 0) {
        // Verify the replacement before deleting the valid lower-hop copy waiting in the TX queue.
        // This is intentionally redundant with ReliableRouter's ingress gate: it keeps this helper
        // safe if another caller is introduced later.
        if (passesRoutingAuthGate(const_cast<meshtastic_MeshPacket *>(p), rx) != RoutingAuthVerdict::ACCEPT)
            return true;

        // An unknown physical capture cannot prove which path was heard: never remove a path-bound relay.
        // Declining here falls through to the caller's dupe branch, which filters the copy without delivering or
        // relaying it, as on one path when no queued copy exists.
        if (radioPathService.hasUnknownRxCapture(p))
            return false;

        // If we overhear a duplicate copy of the packet with more hops left than the one we are waiting to
        // rebroadcast, then remove the matching packet currently sitting in the TX queue and use this one instead.
        uint8_t dropThreshold = p->hop_limit; // remove queued packets that have fewer hops remaining
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
        const PathRef path = radioPathOfPacket(p);
        bool relayIt = path.valid() ? iface->removePendingTXPacketOnPath(getFrom(p), p->id, dropThreshold, path)
                                    : iface->removePendingTXPacket(getFrom(p), p->id, dropThreshold);
        // Each path relays for itself: one still queued on another path stays, and this copy is relayed on its own.
        if (!relayIt && path.valid())
            relayIt = findInTxQueue(getFrom(p), p->id) && !findInTxQueueOnPath(getFrom(p), p->id, path);
#else
        const bool relayIt = iface->removePendingTXPacket(getFrom(p), p->id, dropThreshold);
#endif
        if (relayIt) {
            LOG_DEBUG("Processing upgraded packet 0x%08x for rebroadcast with hop limit %d (dropping queued < %d)", p->id,
                      p->hop_limit, dropThreshold);

            ReceivedFrameScope frame(*this, p, true); // reprocessPacket() decodes p in place
            if (!reprocessPacket(p, rx))
                return true;
            perhapsRebroadcast(p);

            rxDupe++;
            // We already enqueued the improved copy, so make sure the incoming packet stops here.
            return true;
        }
    }

    // A declined upgrade (unknown capture, no matching queued copy) is still a remembered
    // duplicate. Returning false lets shouldFilterReceived's seenRecently branch consume it as a dupe.
    return false;
}

bool FloodingRouter::reprocessPacket(const meshtastic_MeshPacket *p, const RxContext *rx)
{
    // Reprocessing a dupe is for relaying it; our own packets are never relayed, and their implicit ACK
    // is generated in ReliableRouter::shouldFilterReceived before any dupe handling.
    if (isFromUs(p))
        return false;

    if (p->which_payload_variant != meshtastic_MeshPacket_decoded_tag) {
        auto decodedState = perhapsDecode(const_cast<meshtastic_MeshPacket *>(p), rx);
        if (decodedState != DecodeState::DECODE_SUCCESS && decodedState != DecodeState::DECODE_OPAQUE)
            return false;
    }

    if (nodeDB)
        nodeDB->updateFrom(*p, rx);

#if !MESHTASTIC_EXCLUDE_TRACEROUTE
    if (traceRouteModule)
        traceRouteModule->updateRoute(*const_cast<meshtastic_MeshPacket *>(p));
#endif
    return true;
}

bool FloodingRouter::roleAllowsCancelingDupe(const meshtastic_MeshPacket *p)
{
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER ||
        config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE) {
        // ROUTER, ROUTER_LATE should never cancel relaying a packet (i.e. we should always rebroadcast),
        // even if we've heard another station rebroadcast it already.
        return false;
    }

    if (config.device.role == meshtastic_Config_DeviceConfig_Role_CLIENT_BASE) {
        // CLIENT_BASE: if the packet is from or to a favorited node,
        // we should act like a ROUTER and should never cancel a rebroadcast (i.e. we should always rebroadcast),
        // even if we've heard another station rebroadcast it already.
        return !nodeDB->isFromOrToFavoritedNode(*p);
    }

    // All other roles (such as CLIENT) should cancel a rebroadcast if they hear another station's rebroadcast.
    return true;
}

void FloodingRouter::perhapsCancelDupe(const meshtastic_MeshPacket *p)
{
    // Only LoRa duplicates mean another node has already rebroadcast this packet over RF.
    if (p->transport_mechanism != meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA)
        return;
    // An unknown physical capture cannot prove which path was relaid; never cancel or clamp on it.
    if (radioPathService.hasUnknownRxCapture(p))
        return;

    const PathRef path = radioPathOfPacket(p);
    const auto clampQueued = [&]() {
        if (!iface)
            return;
        if (path.valid())
            iface->clampToLateRebroadcastWindowOnPath(getFrom(p), p->id, path);
        else
            iface->clampToLateRebroadcastWindow(getFrom(p), p->id);
    };

    // Only a duplicate of a packet we still have queued on this path can cancel anything, or take a tracker slot
    if (roleAllowsCancelingDupe(p) && findInTxQueueOnPath(p->from, p->id, path)) {
        if (favoriteMayHaveMissedBroadcast(p)) {
            // The relayer we just heard may be out of our favorite's range, so fill in late instead of dropping
            clampQueued();
        } else if (!repeatScalingModule || repeatScalingModule->shouldCancelDupe(p)) {
            // Without the module, cancel on the first duplicate
            // cancel rebroadcast of this message *if* there was already one, unless we're a router!
            if (Router::cancelSendingOnPath(p->from, p->id, path))
                txRelayCanceled++;
        }
    }
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE && iface) {
        clampQueued();
    }
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_CLIENT_BASE && iface && nodeDB &&
        nodeDB->isFromOrToFavoritedNode(*p)) {
        clampQueued();
    }
}

bool FloodingRouter::favoriteMayHaveMissedBroadcast(const meshtastic_MeshPacket *p)
{
    if (config.device.role != meshtastic_Config_DeviceConfig_Role_CLIENT_BASE || !isBroadcast(p->to) || !nodeDB)
        return false;

    const NodeNum self = nodeDB->getNodeNum();
    const uint8_t ourRelayByte = nodeDB->getLastByteOfNodeNum(self);
    for (size_t i = 0; i < nodeDB->getNumMeshNodes(); i++) {
        const meshtastic_NodeInfoLite *node = nodeDB->getMeshNodeByIndex(i);
        // Skip infrastructure roles (favorited for Zero-Cost Hops) and MQTT-heard nodes.
        if (!node || node->num == self || !nodeInfoLiteIsFavorite(node) || nodeInfoLiteViaMqtt(node) || !node->has_hops_away ||
            node->hops_away != 0 ||
            IS_ONE_OF(node->role, meshtastic_Config_DeviceConfig_Role_ROUTER, meshtastic_Config_DeviceConfig_Role_ROUTER_LATE,
                      meshtastic_Config_DeviceConfig_Role_CLIENT_BASE))
            continue;

        const uint8_t relayer = nodeDB->getLastByteOfNodeNum(node->num);
        NodeNum resolved = 0;
        // Guard ourRelayByte: resolveLastByte skips self, while PacketHistory records our own queued relay byte.
        const bool heardRelay = p->relay_node == relayer || (relayer != ourRelayByte && wasRelayer(relayer, p->id, getFrom(p)));
        const bool favoriteRelayed =
            heardRelay && nodeDB->resolveUniqueLastByte(relayer, false, &resolved) && resolved == node->num;
        if (!favoriteRelayed)
            return true;
    }
    return false;
}

bool FloodingRouter::isRebroadcaster()
{
    return config.device.role != meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE &&
           config.device.rebroadcast_mode != meshtastic_Config_DeviceConfig_RebroadcastMode_NONE;
}

void FloodingRouter::sniffReceived(const meshtastic_MeshPacket *p, const meshtastic_Routing *c)
{
    perhapsRebroadcast(p);

    // handle the packet as normal
    Router::sniffReceived(p, c);
}
