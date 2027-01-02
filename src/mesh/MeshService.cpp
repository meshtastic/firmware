#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_GPS
#include "GPS.h"
#endif

#include "../concurrency/Periodic.h"
#include "BluetoothCommon.h" // needed for updateBatteryLevel, FIXME, eventually when we pull mesh out into a lib we shouldn't be whacking bluetooth from here
#include "MeshService.h"
#include "MessageStore.h"
#include "NodeDB.h"
#include "Power.h"
#include "PowerFSM.h"
#include "RadioPathService.h"
#include "Throttle.h"
#include "TransparentPaths.h"
#include "TypeConversions.h"
#include "UptimeClock.h"
#include "gps/GPSLog.h"
#include "gps/RTC.h"
#include "graphics/draw/MessageRenderer.h"
#include "main.h"
#include "mesh-pb-constants.h"
#include "meshUtils.h"
#include "modules/AdminModule.h"
#include "modules/NodeInfoModule.h"
#include "modules/PositionModule.h"
#include "modules/RoutingModule.h"
#include <assert.h>
#include <string>

#if ARCH_PORTDUINO
#include "PortduinoGlue.h"
#endif

/*
receivedPacketQueue - this is a queue of messages we've received from the mesh, which we are keeping to deliver to the phone.
It is implemented with a FreeRTos queue (wrapped with a little RTQueue class) of pointers to MeshPacket protobufs (which were
alloced with new). After a packet ptr is removed from the queue and processed it should be deleted.  (eventually we should move
sent packets into a 'sentToPhone' queue of packets we can delete just as soon as we are sure the phone has acked those packets -
when the phone writes to FromNum)

mesh - an instance of Mesh class.  Which manages the interface to the mesh radio library, reception of packets from other nodes,
arbitrating to select a node number and keeping the current nodedb.

*/

/* Broadcast when a newly powered mesh node wants to find a node num it can use

The algorithm is as follows:
* when a node starts up, it broadcasts their user and the normal flow is for all other nodes to reply with their User as well (so
the new node can build its node db)
*/

MeshService *service;

#define MAX_MQTT_PROXY_MESSAGES 16
static MemoryPool<meshtastic_MqttClientProxyMessage, MAX_MQTT_PROXY_MESSAGES> staticMqttClientProxyMessagePool;

#define MAX_QUEUE_STATUS 4
static MemoryPool<meshtastic_QueueStatus, MAX_QUEUE_STATUS> staticQueueStatusPool;

#define MAX_CLIENT_NOTIFICATIONS 4
static MemoryPool<meshtastic_ClientNotification, MAX_CLIENT_NOTIFICATIONS> staticClientNotificationPool;

Allocator<meshtastic_MqttClientProxyMessage> &mqttClientProxyMessagePool = staticMqttClientProxyMessagePool;

Allocator<meshtastic_ClientNotification> &clientNotificationPool = staticClientNotificationPool;

Allocator<meshtastic_QueueStatus> &queueStatusPool = staticQueueStatusPool;

#include "PositionPrecision.h"
#include "Router.h"

MeshService::MeshService()
#ifdef ARCH_PORTDUINO
    : toPhoneQueue(MAX_RX_TOPHONE), toPhoneQueueStatusQueue(MAX_RX_QUEUESTATUS_TOPHONE),
      toPhoneMqttProxyQueue(MAX_RX_MQTTPROXY_TOPHONE), toPhoneClientNotificationQueue(MAX_RX_NOTIFICATION_TOPHONE)
#endif
{
    lastQueueStatus = {0, 0, 16, 0};
}

void MeshService::init()
{
#if HAS_GPS
    if (gps)
        gpsObserver.observe(&gps->newStatus);
#endif
}

int MeshService::handleFromRadio(const meshtastic_MeshPacket *mp, const RxContext *rx)
{
    powerFSM.trigger(EVENT_PACKET_FOR_PHONE); // Possibly keep the node from sleeping

    nodeDB->updateFrom(*mp, rx); // update our DB state based off sniffing every RX packet from the radio
    bool isPreferredRebroadcaster =
        IS_ONE_OF(config.device.role, meshtastic_Config_DeviceConfig_Role_ROUTER, meshtastic_Config_DeviceConfig_Role_ROUTER_LATE,
                  meshtastic_Config_DeviceConfig_Role_CLIENT_BASE);
    if (mp->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
        mp->decoded.portnum == meshtastic_PortNum_TELEMETRY_APP && mp->decoded.request_id > 0) {
        LOG_DEBUG("Got telemetry response. Skip our NodeInfo");
        //  ignore our request for its NodeInfo
    } else if (mp->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
               !nodeInfoLiteHasUser(nodeDB->getMeshNode(mp->from)) && nodeInfoModule && !isPreferredRebroadcaster &&
               nodeDB->isHalfEmpty()) {
        if (airTime->isTxAllowedChannelUtil(true)) {
            const int8_t hopsUsed = getHopsAway(*mp, config.lora.hop_limit);
            if (hopsUsed > (int32_t)(config.lora.hop_limit + 2)) {
                LOG_DEBUG("Skip send NodeInfo: %d hops too far", hopsUsed);
            } else {
                LOG_INFO("Heard new node on ch. %d, send NodeInfo, ask response", mp->channel);
                const RxContext *arrival = (rx && rxContextIsValid(*rx)) ? rx : nullptr;
                nodeInfoModule->sendOurNodeInfo(mp->from, true, mp->channel, false, arrival);
            }
        } else {
            LOG_DEBUG("Skip NodeInfo > 25%% ch. util");
        }
    }

    // Our own packet heard back off the mesh, which the duplicate cache only suppresses best-effort.
    // Clients can't tell an echo from genuine ingress, so it surfaces as an incoming message. Packets
    // addressed to us are locally-generated feedback (implicit ACK, NAK, routing error), not an echo.
    if (isFromUs(mp) && !isToUs(mp)) {
        LOG_DEBUG("Skip phone echo of our own packet 0x%08x", mp->id);
        return 0;
    }

    printPacket("Forwarding to phone", mp);
    if (auto *toPhone = packetPool.allocCopy(*mp)) {
        // Also overwrites whatever value arrived with the packet.
        toPhone->ack_proof_status =
            router ? router->ackProofStatusFor(*mp) : meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_ABSENT;
        sendToPhone(toPhone);
    }

    return 0;
}

/// Do idle processing (mostly processing messages which have been queued from the radio)
void MeshService::loop()
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    flushDeferredConfigCommit();
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    transparentPaths.loop();
#endif
#endif
    if (lastQueueStatus.free == 0) { // check if there is now free space in TX queue
        meshtastic_QueueStatus qs = router->getQueueStatus();
        if (qs.free != lastQueueStatus.free)
            (void)sendQueueStatusToPhone(qs, 0, 0);
    }
    if (oldFromNum != fromNum) { // We don't want to generate extra notifies for multiple new packets
        // Snapshot both first: the identity move can run on another task, and anything it bumps during
        // the pass must still be pending afterwards rather than being marked delivered.
        const uint32_t num = fromNum;
        const uint32_t generation = identityGeneration;
        int result = fromNumChanged.notifyObservers(num);
        if (result == 0) { // If any observer returns non-zero, we will try again
            oldFromNum = num;
            identityGenerationSeen = generation;
        }
    }
}

/// The radioConfig object just changed, call this to force the hw to change to the new settings
void MeshService::reloadConfig(int saveWhat)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    // A remote Admin save runs inside Router dispatch: the original packet and its encrypted clone still
    // pin the old path generation, so publishing a rebuilt table would fail and disable the radio. Queue
    // the commit and run it once the dispatch and its packets have released (never wait on their pins).
    if (router && router->isDispatching()) {
        if (!deferredConfigSegments)
            deferredConfigSinceMs = Time::getMillis();
        deferredConfigSegments |= saveWhat;
        LOG_INFO("Deferring settings commit until dispatch ends");
        return;
    }
#endif
    commitConfig(saveWhat);
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
// Must stay well under DEFAULT_REBOOT_SECONDS: an admin change that reboots is saved by this commit.
static constexpr uint32_t CONFIG_COMMIT_TX_WAIT_MS = 3000;

void MeshService::flushDeferredConfigCommit()
{
    if (!deferredConfigSegments || (router && router->isDispatching()))
        return;
    // New radio paths empty the TX queue, so let what is in it out first: the reply to the admin who sent the change
    RadioInterface *rIf = router ? router->getRadioIface() : nullptr;
    if (rIf && Throttle::isWithinTimespanMs(deferredConfigSinceMs, CONFIG_COMMIT_TX_WAIT_MS) && !rIf->canSleep(true) &&
        !radioPathService.settingsMatchTable())
        return; // loop() asks again
    const int segments = deferredConfigSegments;
    deferredConfigSegments = 0;
    commitConfig(segments);
}
#endif

// Added to CONFIG_COMMIT_TX_WAIT_MS, still under DEFAULT_REBOOT_SECONDS
static constexpr uint32_t PATHS_BUSY_RETRY_MS = 2000;

void MeshService::retryCommit(int saveWhat)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    if (!pathsBusySinceMs)
        pathsBusySinceMs = Time::stampMillis();
    if (!deferredConfigSegments)
        deferredConfigSinceMs = Time::getMillis();
    deferredConfigSegments |= saveWhat; // loop() tries again
#else
    (void)saveWhat;
#endif
}

void MeshService::commitConfig(int saveWhat)
{
    // Only LoRa config and channels (freq/PSK/slot) affect the radio. Saves that only touch
    // module config, device state, or the node database (e.g. favoriting a node) have no reason
    // to re-init the LoRa chip - skip it there to avoid an unnecessary and risky SPI reconfigure.
    bool commitOk = true;
    bool sidebandChannelsChanged = false;
    bool busy = false;
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    bool *const retry = nullptr; // one path, so nothing to wait for
#else
    // Another task can hold a packet on the old paths for a moment. Give up, and take the radio offline, only if it stays.
    bool *retry = !pathsBusySinceMs || Throttle::isWithinTimespanMs(pathsBusySinceMs, PATHS_BUSY_RETRY_MS) ? &busy : nullptr;
#endif
    if (saveWhat & (SEGMENT_CONFIG | SEGMENT_CHANNELS)) {
        // The owner transaction canonicalises settings, publishes channels/region and reprograms the radio.
        commitOk = nodeDB->applyCommittedRadioConfig(&sidebandChannelsChanged, retry);
        if (busy)
            return retryCommit(saveWhat);
        configChanged.notifyObservers(NULL);
    }
    if (commitOk && (saveWhat & SEGMENT_MODULECONFIG) && nodeDB) {
        commitOk = nodeDB->applyCommittedBeaconConfig(retry);
        if (busy)
            return retryCommit(saveWhat);
    }
    pathsBusySinceMs = 0;
    if (commitOk) {
        if (sidebandChannelsChanged)
            saveWhat |= SEGMENT_CHANNELS | SEGMENT_NODEDATABASE;
        if (nodeDB)
            nodeDB->saveToDisk(saveWhat);
    } else
        LOG_ERROR("Radio config commit failed; unsaved");
}

/// The owner User record just got updated, update our node DB and broadcast the info into the mesh
void MeshService::reloadOwner(bool shouldSave)
{
    // LOG_DEBUG("reloadOwner()");
    // update our local data directly
    nodeDB->updateUser(nodeDB->getNodeNum(), owner);
    assert(nodeInfoModule);
    // update everyone else and save to disk
    if (nodeInfoModule && shouldSave) {
        nodeInfoModule->sendOurNodeInfo();
    }
}

// search the queue for a request id and return the matching nodenum
NodeNum MeshService::getNodenumFromRequestId(uint32_t request_id)
{
    NodeNum nodenum = 0;
    for (int i = 0; i < toPhoneQueue.numUsed(); i++) {
        meshtastic_MeshPacket *p = toPhoneQueue.dequeuePtr(0);
        if (p->id == request_id) {
            nodenum = p->to;
            // make sure to continue this to make one full loop
        }
        // put it right back on the queue
        toPhoneQueue.enqueue(p, 0);
    }
    return nodenum;
}

// Back-calculate the real epoch for any queued packet still carrying an uptime-seconds rx_time
// placeholder, now that the clock is trustworthy.
void MeshService::reconcilePendingRxTimes()
{
    const uint32_t nowEpoch = getValidTime(RTCQualityFromNet);
    if (nowEpoch == 0) // called before the clock was actually valid - nothing to reconcile against
        return;
    const uint32_t nowUptimeSecs = Time::getUptimeSecs();

    // Rotate the queue once. TypedQueue is strictly FIFO on both backends, so dequeueing and
    // re-enqueueing every element in turn leaves the delivery order unchanged.
    for (int remaining = toPhoneQueue.numUsed(); remaining > 0; remaining--) {
        meshtastic_MeshPacket *p = toPhoneQueue.dequeuePtr(0);
        if (!p) // drained from under us - nothing left to rotate
            break;
        if (!p->has_rx_time) {
            // Both stamps are monotonic uptime seconds, so the elapsed term is exact at any age.
            // If it somehow exceeds the epoch, leave the packet un-dated rather than pre-1970.
            const uint32_t elapsedSecs = nowUptimeSecs - p->rx_time;
            if (elapsedSecs < nowEpoch) {
                p->rx_time = nowEpoch - elapsedSecs;
                p->has_rx_time = true;
            }
        }
        if (!toPhoneQueue.enqueue(p, 0)) { // mirrors sendToPhone()'s degrade-on-failure path
            LOG_CRIT("Requeue to toPhoneQueue failed");
            releaseToPool(p);
            fromNum++; // notify observers so the phone can resync
        }
    }
}

#if MESHTASTIC_ENABLE_FRAME_INJECTION
// Deliver a client-supplied frame into the receive pipeline as if it arrived off the LoRa chip. Mirrors
// the portduino SimRadio SIMULATOR_APP unwrap so the same host wire format works on real hardware: the
// frame rides inside a Compressed envelope wrapped in a MeshPacket that carries from/to/id/channel.
//   Compressed.portnum == UNKNOWN_APP -> Compressed.data is verbatim ciphertext, decrypted as if off-air
//   otherwise                         -> Compressed.data is the plaintext payload for Compressed.portnum
void MeshService::injectAsReceived(meshtastic_MeshPacket &p)
{
    meshtastic_Compressed scratch;
    if (p.which_payload_variant == meshtastic_MeshPacket_decoded_tag) {
        memset(&scratch, 0, sizeof(scratch));
        if (pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_Compressed_msg, &scratch)) {
            if (scratch.portnum == meshtastic_PortNum_UNKNOWN_APP) {
                p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
                memcpy(p.encrypted.bytes, scratch.data.bytes, scratch.data.size);
                p.encrypted.size = scratch.data.size;
            } else {
                memcpy(&p.decoded.payload, &scratch.data, sizeof(scratch.data));
                p.decoded.portnum = scratch.portnum;
            }
        } else {
            LOG_ERROR("inject: can't decode Compressed envelope, drop");
            return;
        }
    }
    // The real RX path (RadioLibInterface::handleReceiveInterrupt) drops sender==0; mirror it so injection
    // behaves identically to an over-the-air frame.
    if (p.from == 0) {
        LOG_WARN("inject: drop frame with from==0 (matches real LoRa RX)");
        return;
    }
    meshtastic_MeshPacket *mp = packetPool.allocCopy(p);
    if (!mp)
        return;
    if (mp->rx_snr == 0) // plausible synthetic link metadata unless the caller set it
        mp->rx_snr = 8;
    if (!mp->has_rx_rssi) { // rx_rssi has explicit presence; only fabricate if the caller didn't supply a real one
        mp->rx_rssi = -40;
        mp->has_rx_rssi = true;
    }
    // dispatchReceived() restamps this when the packet re-enters the pipeline below; stamp it
    // here anyway so the packet is never observable with an unset arrival time.
    stampRxTime(mp);
    LOG_INFO("inject: RX from=0x%08x to=0x%08x id=0x%08x ch=%d %s", mp->from, mp->to, mp->id, mp->channel,
             mp->which_payload_variant == meshtastic_MeshPacket_encrypted_tag ? "encrypted" : "decoded");
    router->enqueueReceivedMessage(mp);
}
#endif

/**
 *  Given a ToRadio buffer parse it and properly handle it (setup radio, owner or send packet into the mesh)
 * Called by PhoneAPI.handleToRadio.  Note: p is a scratch buffer, this function is allowed to write to it but it can not keep a
 * reference
 */
void MeshService::handleToRadio(meshtastic_MeshPacket &p)
{
    // Transparent mode: encrypted frames go to the radio as built. Decoded packets are only for this node (admin).
    if (config.lora.transparent_mode) {
        if (p.which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
            handleTransparentToRadio(p);
            return;
        }
        // A local-only waypoint is for this node whatever it is addressed to, and sendLocal() redirects it here, so it
        // belongs with the admin case rather than with the frames transparent mode refuses.
        if (!isToUs(&p) && !isLocalOnlyWaypoint(&p)) {
            (void)sendQueueStatusToPhone(router->getQueueStatus(), ERRNO_DISABLED, p.id);
            return;
        }
    }
#if defined(ARCH_PORTDUINO)
    if (SimRadio::instance && p.decoded.portnum == meshtastic_PortNum_SIMULATOR_APP) {
        // Simulates device received a packet via the LoRa chip
        SimRadio::instance->unpackAndReceive(p);
        return;
    }
#endif
#if MESHTASTIC_ENABLE_FRAME_INJECTION
    // Real-hardware analog of the SimRadio path above: deliver a client-supplied frame into the RX
    // pipeline exactly as if it had arrived off the LoRa chip. Reached before the p.from=0 line below,
    // so an injected sender is preserved. Build-flag gated (off by default) - it lets anything with a
    // wired connection forge over-the-air traffic, so it must never ship enabled.
    if (p.which_payload_variant == meshtastic_MeshPacket_decoded_tag && p.decoded.portnum == meshtastic_PortNum_SIMULATOR_APP) {
        injectAsReceived(p);
        return;
    }
#endif
    p.from = 0;                          // We don't let clients assign nodenums to their sent messages
    p.next_hop = NO_NEXT_HOP_PREFERENCE; // We don't let clients assign next_hop to their sent messages
    p.relay_node = NO_RELAY_NODE;        // We don't let clients assign relay_node to their sent messages
    p.ack_proof_status = meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_ABSENT; // Only our own ack verification sets it

    if (p.id == 0)
        p.id = generatePacketId(); // If the phone didn't supply one, then pick one

    // Record the time the packet arrived from the phone.
    stampRxTime(&p);

    IF_SCREEN(if (p.decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP && p.decoded.payload.size > 0 &&
                  p.to != NODENUM_BROADCAST && p.to != 0) // DM only
              {
                  PacketContext unboundCtx;
                  perhapsDecode(&p, nullptr, true, &unboundCtx);
                  if (const StoredMessage *sm = messageStore.tryAddFromPacket(p))
                      graphics::MessageRenderer::handleNewMessage(nullptr, *sm, p); // notify UI
              })
#if !MESHTASTIC_EXCLUDE_ADMIN
    // Note admin requests on their way out: AdminModule only accepts a response from a remote we
    // actually asked. Runs before encryption, while the payload is still readable.
    if (adminModule && p.which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
        p.decoded.portnum == meshtastic_PortNum_ADMIN_APP)
        adminModule->noteOutgoingAdminRequest(p);
#endif

    // Send the packet into the mesh
    DEBUG_HEAP_BEFORE;
    auto a = packetPool.allocCopy(p);
    DEBUG_HEAP_AFTER("MeshService::handleToRadio", a);
    if (a)
        sendToMesh(a, RX_SRC_USER);

    bool loopback = false; // if true send any packet the phone sends back itself (for testing)
    if (loopback) {
        // no need to copy anymore because handle from radio assumes it should _not_ delete
        // packetPool.allocCopy(r.variant.packet);
        handleFromRadio(&p);
        // handleFromRadio will tell the phone a new packet arrived
    }
}

void MeshService::handleTransparentToRadio(const meshtastic_MeshPacket &p)
{
    ErrorCode res;
    // Refusals are reported only in the QueueStatus below. No sender: receivers drop it and the radio buffer
    // encoder asserts on it. Hop fields have 3 header bits each; refuse rather than let the encoder rewrite them.
    if (p.from == 0 || p.hop_limit > HOP_MAX || p.hop_start > HOP_MAX) {
        res = meshtastic_Routing_Error_BAD_REQUEST;
    } else if (meshtastic_MeshPacket *a = packetPool.allocCopy(p)) {
        // Header and payload stay as given; clear the local scheduling hints a client could use to stall the TX queue.
        a->tx_after = 0;
        a->rx_snr = 0;
        a->rx_rssi = 0;
        a->has_rx_rssi = false;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
        // Unbound, it would go out on whichever SF the main detector is on
        if (!radioPathService.singlePath())
            radioPathService.bindPacket(a, radioPathService.leadPath());
#endif
        res = router->sendTransparent(a);
    } else {
        res = ERRNO_UNKNOWN;
    }
    (void)sendQueueStatusToPhone(router->getQueueStatus(), res, p.id);
}

void MeshService::handleTransparentFromRadio(meshtastic_MeshPacket *p)
{
    powerFSM.trigger(EVENT_PACKET_FOR_PHONE); // wake the client link, as handleFromRadio() does
    stampRxTime(p);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (transparentPaths.deliver(p))
        return;
#endif
    sendToPhone(p);
}

/** Attempt to cancel a previously sent packet from this _local_ node.  Returns true if a packet was found we could cancel */
bool MeshService::cancelSending(PacketId id)
{
    return router->cancelSending(nodeDB->getNodeNum(), id);
}

ErrorCode MeshService::sendQueueStatusToPhone(const meshtastic_QueueStatus &qs, ErrorCode res, uint32_t mesh_packet_id)
{
    meshtastic_QueueStatus *copied = queueStatusPool.allocCopy(qs);
    if (!copied)
        return ERRNO_UNKNOWN;

    copied->res = res;
    copied->mesh_packet_id = mesh_packet_id;

    if (toPhoneQueueStatusQueue.numFree() == 0) {
        LOG_INFO("tophone queue status queue full, discard oldest");
        meshtastic_QueueStatus *d = toPhoneQueueStatusQueue.dequeuePtr(0);
        if (d)
            releaseQueueStatusToPool(d);
    }

    lastQueueStatus = *copied;

    res = toPhoneQueueStatusQueue.enqueue(copied, 0);
    if (!res)
        releaseQueueStatusToPool(copied);
    fromNum++;

    return res ? ERRNO_OK : ERRNO_UNKNOWN;
}

ErrorCode MeshService::sendToMesh(meshtastic_MeshPacket *p, RxSource src, bool ccToPhone)
{
    uint32_t mesh_packet_id = p->id;
    nodeDB->updateFrom(*p); // update our local DB for this packet (because phone might have sent position packets etc...)

    // callModules' loopback gate keeps RX_SRC_LOCAL packets from RoutingModule, the only module
    // that forwards to the phone, so deliver our own reply's copy here or the client never sees it.
    const bool localDelivery = isToUs(p);
    if (src == RX_SRC_LOCAL && localDelivery)
        ccToPhone = true;
    // sendLocal() redirects a local-only waypoint from us to ourselves, so SHOULD_RELEASE below means it was stored,
    // not refused. Decided here rather than from p->to afterwards: the router may have freed the packet by then.
    const bool deliveredLocally = localDelivery || (isFromUs(p) && isLocalOnlyWaypoint(p));

    // Note: We might return !OK if our fifo was full, at that point the only option we have is to drop it
    ErrorCode res = router->sendLocal(p, src);

    /* NOTE(pboldin): Prepare and send QueueStatus message to the phone as a
     * high-priority message. */
    // In transparent mode the client only tracks its own sends; on-device ones never go out.
    if (!config.lora.transparent_mode || src == RX_SRC_USER) {
        meshtastic_QueueStatus qs = router->getQueueStatus();
        // SHOULD_RELEASE means "caller frees", not a send failure, so don't report it as one.
        ErrorCode r =
            sendQueueStatusToPhone(qs, (res == ERRNO_SHOULD_RELEASE && deliveredLocally) ? ERRNO_OK : res, mesh_packet_id);
        if (r != ERRNO_OK) {
            LOG_DEBUG("Can't send status to phone");
        }
    }

    if ((res == ERRNO_OK || res == ERRNO_SHOULD_RELEASE) && ccToPhone) { // Check if p is not released in case it couldn't be sent
        DEBUG_HEAP_BEFORE;
        auto a = packetPool.allocCopy(*p);
        DEBUG_HEAP_AFTER("MeshService::sendToMesh", a);

        if (a)
            sendToPhone(a);
    }

    // Router may ask us to release the packet if it wasn't sent
    if (res == ERRNO_SHOULD_RELEASE) {
        releaseToPool(p);
    }
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    // A top-level local packet has now been released; a nested send still sees dispatch active above.
    flushDeferredConfigCommit();
#endif

    return res;
}

MeshService::PingResult MeshService::trySendPosition(NodeNum dest, bool wantReplies)
{
    meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(nodeDB->getNodeNum());

    assert(node);

#if HAS_GPS && !MESHTASTIC_EXCLUDE_GPS
    // Prefer the node's current channel, but fall back to the position channel
    // (matching PositionModule::sendOurPosition() behavior).
    uint8_t sendChan = node->channel;
    if (nodeDB->hasValidPosition(node) && positionModule &&
        (config.position.fixed_position || nodeDB->hasLocalPositionSinceBoot()) &&
        (getPositionPrecisionForChannel(sendChan) != 0 || findPositionChannel(sendChan))) {
        LOG_INFO("Send position ping to 0x%08x, wantReplies=%d, channel=%d", dest, wantReplies, sendChan);
        if (positionModule->sendOurPosition(dest, wantReplies, sendChan))
            return PingResult::Position;
    }
#endif
    if (nodeInfoModule) {
        LOG_INFO("Send nodeinfo ping to 0x%08x, wantReplies=%d, channel=%d", dest, wantReplies, node->channel);
        if (nodeInfoModule->sendOurNodeInfo(dest, wantReplies, node->channel, true))
            return PingResult::NodeInfo;
    }
    return PingResult::NotSent;
}

// ASCII BEL, the in-band alert marker. Numeric so no control byte sits in the source, and
// file-local because ASCII_BELL is already a macro in Screen.cpp and ExternalNotificationModule.cpp.
static const uint8_t kAsciiBell = 7;

bool MeshService::isAlertPayload(const meshtastic_MeshPacket &p)
{
    if (!moduleConfig.external_notification.alert_bell && !moduleConfig.external_notification.alert_bell_vibra &&
        !moduleConfig.external_notification.alert_bell_buzzer)
        return false;
    for (pb_size_t i = 0; i < p.decoded.payload.size; i++)
        if (p.decoded.payload.bytes[i] == kAsciiBell)
            return true;
    return false;
}

// Re-decode nested string-bearing payloads before local phone delivery so PB_VALIDATE_UTF8 rejects
// malformed NodeInfo/Waypoint data a strict phone decoder could crash on. Mesh relay is unaffected.
bool MeshService::phonePayloadIsDecodable(const meshtastic_Data &d)
{
    // User/Waypoint are all-static nanopb messages (no PB_ENABLE_MALLOC/callback fields), so the
    // decoded scratch owns no heap and needs no pb_release.
    switch (d.portnum) {
    case meshtastic_PortNum_NODEINFO_APP: {
        meshtastic_User u = meshtastic_User_init_zero;
        return pb_decode_from_bytes(d.payload.bytes, d.payload.size, &meshtastic_User_msg, &u);
    }
    case meshtastic_PortNum_WAYPOINT_APP: {
        meshtastic_Waypoint w = meshtastic_Waypoint_init_zero;
        return pb_decode_from_bytes(d.payload.bytes, d.payload.size, &meshtastic_Waypoint_msg, &w);
    }
    default:
        return true;
    }
}

void MeshService::sendToPhone(meshtastic_MeshPacket *p)
{
    if (!config.lora.transparent_mode)
        perhapsDecode(p);
    coerceNodeInfoUserId(*p);

    // Withhold decoded nested payloads a strict phone decoder would reject; still-encrypted packets
    // pass through (the phone may hold the key).
    if (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag && !phonePayloadIsDecodable(p->decoded)) {
        LOG_WARN("Drop undecodable portnum=%d payload from phone delivery (from=0x%08x)", p->decoded.portnum, p->from);
        releaseToPool(p);
        fromNum++; // notify observers so the phone can resync
        return;
    }

#ifdef ARCH_ESP32
#if !MESHTASTIC_EXCLUDE_STOREFORWARD
    if (moduleConfig.store_forward.enabled && storeForwardModule && storeForwardModule->isServer() &&
        p->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
        p->decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP) {
        releaseToPool(p); // Copy is already stored in StoreForward history
        fromNum++;        // Notify observers for packet from radio
        return;
    }
#endif
#endif

    if (toPhoneQueue.numFree() == 0) {
        // ROUTING_APP is the phone's only delivery confirmation, so it displaces the oldest like
        // text does. Gate the variant: decoded.portnum aliases encrypted.size in the union.
        if (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
            (p->decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP ||
             p->decoded.portnum == meshtastic_PortNum_RANGE_TEST_APP || p->decoded.portnum == meshtastic_PortNum_ROUTING_APP)) {
            LOG_WARN("ToPhone queue full, discard oldest");
            meshtastic_MeshPacket *d = toPhoneQueue.dequeuePtr(0);
            if (d)
                releaseToPool(d);
        } else {
            LOG_WARN("ToPhone queue full, drop packet");
            releaseToPool(p);
            fromNum++; // Make sure to notify observers in case they are reconnected so they can get the packets
            return;
        }
    }

    if (toPhoneQueue.enqueue(p, 0) == false) {
        LOG_CRIT("Queue to toPhoneQueue failed");
        releaseToPool(p);
        fromNum++; // notify observers so phone can resync
        return;
    }
    fromNum++;
}

void MeshService::sendMqttMessageToClientProxy(meshtastic_MqttClientProxyMessage *m)
{
    LOG_DEBUG("Send mqtt msg on topic '%s' to proxy client", m->topic);
    if (toPhoneMqttProxyQueue.numFree() == 0) {
        LOG_WARN("MqttClientProxyMessagePool queue full, discard oldest");
        meshtastic_MqttClientProxyMessage *d = toPhoneMqttProxyQueue.dequeuePtr(0);
        if (d)
            releaseMqttClientProxyMessageToPool(d);
    }

    if (toPhoneMqttProxyQueue.enqueue(m, 0) == false) {
        LOG_CRIT("Queue to toPhoneMqttProxyQueue failed");
        releaseMqttClientProxyMessageToPool(m);
        return;
    }
    fromNum++;
}

void MeshService::sendRoutingErrorResponse(meshtastic_Routing_Error error, const meshtastic_MeshPacket *mp)
{
    if (!mp) {
        LOG_WARN("Can't send routing error response: null packet");
        return;
    }

    // Use the routing module to send the error response
    if (routingModule) {
        // The phone's from is unvalidated here, so address our own node rather than whatever it claims
        routingModule->sendAckNak(error, nodeDB->getNodeNum(), mp->id, mp->channel);
    } else {
        LOG_ERROR("Can't send routing error response: no routing module");
    }
}

void MeshService::sendClientNotification(meshtastic_ClientNotification *n)
{
    LOG_DEBUG("Send client notification to phone");
    if (toPhoneClientNotificationQueue.numFree() == 0) {
        LOG_WARN("ClientNotification queue full, discard oldest");
        meshtastic_ClientNotification *d = toPhoneClientNotificationQueue.dequeuePtr(0);
        if (d)
            releaseClientNotificationToPool(d);
    }

    if (toPhoneClientNotificationQueue.enqueue(n, 0) == false) {
        LOG_CRIT("Queue to toPhoneClientNotificationQueue failed");
        releaseClientNotificationToPool(n);
        return;
    }
    fromNum++;
}

meshtastic_NodeInfoLite *MeshService::refreshLocalMeshNode()
{
    meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(nodeDB->getNodeNum());
    assert(node);

    // Update our local node info with our time (even if we don't decide to update anyone else)
    node->last_heard =
        getValidTime(RTCQualityFromNet); // This nodedb timestamp might be stale, so update it if our clock is kinda valid

#if !MESHTASTIC_EXCLUDE_POSITIONDB
    // Make sure our own NodeNum has a slot in the position map so subsequent
    // updates (and the bundled NodeInfo emission to the phone) have somewhere
    // to read from. Insert a default-zero entry on first call.
    nodeDB->touchNodePositionTime(node->num, getValidTime(RTCQualityFromNet));
#endif

    if (powerStatus->getHasBattery() == 1) {
        updateBatteryLevel(powerStatus->getBatteryChargePercent());
    }

    return node;
}

#if HAS_GPS
int MeshService::onGPSChanged(const meshtastic::GPSStatus *newStatus)
{
    // Update our local node info with our position (even if we don't decide to update anyone else)
    const meshtastic_NodeInfoLite *node = refreshLocalMeshNode();
    meshtastic_Position pos = meshtastic_Position_init_default;

    if (newStatus->getHasLock()) {
        // load data from GPS object, will add timestamp + battery further down
        pos = gps->p;
    } else {
        // The GPS has lost lock
        LOG_DEBUG_GPS("onGPSchanged() - lost validLocation");
    }
    // Used fixed position if configured regardless of GPS lock
    if (config.position.fixed_position) {
        LOG_WARN("Use fixed position");
        meshtastic_PositionLite fixedSlot;
        if (nodeDB->copyNodePosition(node->num, fixedSlot))
            pos = TypeConversions::ConvertToPosition(fixedSlot);
    }

    // Add a fresh timestamp
    pos.time = getValidTime(RTCQualityFromNet);

    // In debug logs, identify position by @timestamp:stage (stage 4 = nodeDB)
    LOG_DEBUG("onGPSChanged() pos@%x time=%u lat=%d lon=%d alt=%d", pos.timestamp, pos.time, pos.latitude_i, pos.longitude_i,
              pos.altitude);

    // Update our current position in the local DB
    nodeDB->updatePosition(nodeDB->getNodeNum(), pos, RX_SRC_LOCAL);

    return 0;
}
#endif
bool MeshService::isToPhoneQueueEmpty()
{
    return toPhoneQueue.isEmpty();
}

bool MeshService::hasToPhoneRoomForTelemetry()
{
    // The last free slot stays for mesh traffic, for queues no larger than the cap (Portduino's MaxMessageQueue)
    return toPhoneQueue.numUsed() < TOPHONE_TELEMETRY_MAX_QUEUED && toPhoneQueue.numFree() > 1;
}

uint32_t MeshService::GetTimeSinceMeshPacket(const meshtastic_MeshPacket *mp)
{
    // rx_time may be an uptime-seconds placeholder while has_rx_time is false - don't age it as
    // wall-clock, and don't pass it off as "just now" either.
    if (!mp->has_rx_time)
        return SINCE_UNKNOWN;

    uint32_t now = getTime();

    uint32_t last_seen = mp->rx_time;
    int delta = (int)(now - last_seen);
    if (delta < 0) // our clock must be slightly off still - not set from GPS yet
        delta = 0;

    return delta;
}
