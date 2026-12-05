#include "FloodingRouter.h"
#include "MeshTypes.h"
#include "NodeDB.h"
#include "configuration.h"
#include "mesh-pb-constants.h"
#include "meshUtils.h"
#include "modules/RepeatScalingModule.h"
#include "modules/TextMessageModule.h"
#if !MESHTASTIC_EXCLUDE_TRACEROUTE
#include "modules/TraceRouteModule.h"
#endif
#include <algorithm>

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

bool FloodingRouter::shouldFilterReceived(const meshtastic_MeshPacket *p)
{
    bool wasUpgraded = false;
    bool seenRecently =
        wasSeenRecently(p, true, nullptr, nullptr, &wasUpgraded); // Updates history; returns false when an upgrade is detected

    // Handle hop_limit upgrade scenario for rebroadcasters
    if (wasUpgraded && perhapsHandleUpgradedPacket(p)) {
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
            // Check if it's still in the Tx queue, if not, we have to relay it again
            if (!findInTxQueue(p->from, p->id)) {
                ReceivedFrameScope frame(*this, p, true); // reprocessPacket() decodes p in place
                if (reprocessPacket(p))
                    perhapsRebroadcast(p);
            }
        } else {
            perhapsCancelDupe(p);
        }

        return true;
    }

    return Router::shouldFilterReceived(p);
}

bool FloodingRouter::perhapsHandleUpgradedPacket(const meshtastic_MeshPacket *p)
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
        if (passesRoutingAuthGate(const_cast<meshtastic_MeshPacket *>(p)) != RoutingAuthVerdict::ACCEPT)
            return true;

        if (config.device.role == meshtastic_Config_DeviceConfig_Role_CLIENT_BASE && !wasHeardFromSender(p->id, getFrom(p))) {
            const uint8_t candidateHopStart =
                (p->hop_start > 0 && p->hop_start >= p->hop_limit)
                    ? std::clamp<uint8_t>(static_cast<uint8_t>((p->hop_start - p->hop_limit) + 1), 1, HOP_MAX)
                    : 0;
            if (iface->updatePendingFillInHopStart(getFrom(p), p->id, candidateHopStart)) {
                rxDupe++;
                return true;
            }
            if (p->transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA &&
                iface->findInTxQueue(getFrom(p), p->id)) {
                // First indirect copy may still be queued at full power; convert it before replacement runs
                iface->clampToFillInWindow(getFrom(p), p->id, /*reducedPower=*/true);
                iface->updatePendingFillInHopStart(getFrom(p), p->id, candidateHopStart);
                rxDupe++;
                return true;
            }
        }

        // If we overhear a duplicate copy of the packet with more hops left than the one we are waiting to
        // rebroadcast, then remove the packet currently sitting in the TX queue and use this one instead.
        uint8_t dropThreshold = p->hop_limit; // remove queued packets that have fewer hops remaining
        if (iface->removePendingTXPacket(getFrom(p), p->id, dropThreshold)) {
            LOG_DEBUG("Processing upgraded packet 0x%08x for rebroadcast with hop limit %d (dropping queued < %d)", p->id,
                      p->hop_limit, dropThreshold);

            ReceivedFrameScope frame(*this, p, true); // reprocessPacket() decodes p in place
            if (!reprocessPacket(p))
                return true;
            perhapsRebroadcast(p);

            rxDupe++;
            // We already enqueued the improved copy, so make sure the incoming packet stops here.
            return true;
        }
    }

    return false;
}

bool FloodingRouter::reprocessPacket(const meshtastic_MeshPacket *p)
{
    // Reprocessing a dupe is for relaying it; our own packets are never relayed, and their implicit ACK
    // is generated in ReliableRouter::shouldFilterReceived before any dupe handling.
    if (isFromUs(p))
        return false;

    if (p->which_payload_variant != meshtastic_MeshPacket_decoded_tag) {
        auto decodedState = perhapsDecode(const_cast<meshtastic_MeshPacket *>(p));
        if (decodedState != DecodeState::DECODE_SUCCESS && decodedState != DecodeState::DECODE_OPAQUE)
            return false;
    }

    if (nodeDB)
        nodeDB->updateFrom(*p);

#if !MESHTASTIC_EXCLUDE_TRACEROUTE
    if (traceRouteModule)
        traceRouteModule->updateRoute(*const_cast<meshtastic_MeshPacket *>(p));
#endif
    return true;
}

bool FloodingRouter::roleAllowsCancelingDupe(const meshtastic_MeshPacket *p)
{
    (void)p;
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER ||
        config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE ||
        config.device.role == meshtastic_Config_DeviceConfig_Role_CLIENT_BASE) {
        // ROUTER, ROUTER_LATE, and CLIENT_BASE never cancel a queued relay on a duplicate over RF.
        return false;
    }

    // All other roles (such as CLIENT) should cancel a rebroadcast if they hear another station's rebroadcast.
    return true;
}

void FloodingRouter::perhapsCancelDupe(const meshtastic_MeshPacket *p)
{
    // Only LoRa duplicates mean another node has already rebroadcast this packet over RF.
    if (p->transport_mechanism != meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA)
        return;

    // Only a duplicate of a packet we still have queued can cancel anything, or take a tracker slot
    if (roleAllowsCancelingDupe(p) && findInTxQueue(p->from, p->id)) {
        if (!repeatScalingModule || repeatScalingModule->shouldCancelDupe(p)) {
            // Without the module, cancel on the first duplicate
            // cancel rebroadcast of this message *if* there was already one, unless we're a router!
            if (Router::cancelSending(p->from, p->id))
                txRelayCanceled++;
        }
    }
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE && iface) {
        iface->clampToLateRebroadcastWindow(getFrom(p), p->id);
    }
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_CLIENT_BASE && iface) {
        if (wasHeardFromSender(p->id, getFrom(p)))
            iface->clampToLateRebroadcastWindow(getFrom(p), p->id);
        else
            iface->clampToFillInWindow(getFrom(p), p->id, /*reducedPower=*/true);
    }
}

bool FloodingRouter::isRebroadcaster()
{
    return config.device.role != meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE &&
           config.device.rebroadcast_mode != meshtastic_Config_DeviceConfig_RebroadcastMode_NONE;
}

void FloodingRouter::sniffReceived(const meshtastic_MeshPacket *p, const meshtastic_Routing *c)
{
    bool isAckorReply = (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag) &&
                        (p->decoded.request_id != 0 || p->decoded.reply_id != 0);
    if (isAckorReply && !isToUs(p) && !isBroadcast(p->to)) {
        // do not flood direct message that is ACKed or replied to
        LOG_DEBUG("Rxd an ACK/reply not for me, cancel rebroadcast");
        Router::cancelSending(p->to, p->decoded.request_id); // cancel rebroadcast for this DM
    }

    perhapsRebroadcast(p);

    // handle the packet as normal
    Router::sniffReceived(p, c);
}
