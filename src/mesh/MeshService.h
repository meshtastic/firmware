#pragma once

#include <Arduino.h>
#include <assert.h>
#include <atomic>
#include <string>

#include "GPSStatus.h"
#include "MemoryPool.h"
#include "MeshRadio.h"
#include "MeshTypes.h"
#include "Observer.h"
#include "UptimeClock.h"
#ifdef ARCH_PORTDUINO
#include "PointerQueue.h"
#else
#include "StaticPointerQueue.h"
#endif
#include "mesh-pb-constants.h"
#if defined(ARCH_PORTDUINO)
#include "../platform/portduino/SimRadio.h"
#endif
#if defined(ARCH_ESP32) || defined(ARCH_PORTDUINO)
#if !MESHTASTIC_EXCLUDE_STOREFORWARD
#include "modules/StoreForwardModule.h"
#endif
#endif

extern Allocator<meshtastic_QueueStatus> &queueStatusPool;
extern Allocator<meshtastic_MqttClientProxyMessage> &mqttClientProxyMessagePool;
extern Allocator<meshtastic_ClientNotification> &clientNotificationPool;

/**
 * Top level app for this service.  keeps the mesh, the radio config and the queue of received packets.
 *
 */
class MeshService
{
#if HAS_GPS
    CallbackObserver<MeshService, const meshtastic::GPSStatus *> gpsObserver =
        CallbackObserver<MeshService, const meshtastic::GPSStatus *>(this, &MeshService::onGPSChanged);
#endif
    /// received packets waiting for the phone to process them
    /// FIXME, change to a DropOldestQueue and keep a count of the number of dropped packets to ensure
    /// we never hang because android hasn't been there in a while
    /// FIXME - save this to flash on deep sleep
#ifdef ARCH_PORTDUINO
    PointerQueue<meshtastic_MeshPacket> toPhoneQueue;
#else
    StaticPointerQueue<meshtastic_MeshPacket, MAX_RX_TOPHONE> toPhoneQueue;
#endif

    // keep list of QueueStatus packets to be send to the phone
#ifdef ARCH_PORTDUINO
    PointerQueue<meshtastic_QueueStatus> toPhoneQueueStatusQueue;
#else
    StaticPointerQueue<meshtastic_QueueStatus, MAX_RX_QUEUESTATUS_TOPHONE> toPhoneQueueStatusQueue;
#endif

    // keep list of MqttClientProxyMessages to be send to the client for delivery
#ifdef ARCH_PORTDUINO
    PointerQueue<meshtastic_MqttClientProxyMessage> toPhoneMqttProxyQueue;
#else
    StaticPointerQueue<meshtastic_MqttClientProxyMessage, MAX_RX_MQTTPROXY_TOPHONE> toPhoneMqttProxyQueue;
#endif

    // keep list of ClientNotifications to be send to the client (phone)
#ifdef ARCH_PORTDUINO
    PointerQueue<meshtastic_ClientNotification> toPhoneClientNotificationQueue;
#else
    StaticPointerQueue<meshtastic_ClientNotification, MAX_RX_NOTIFICATION_TOPHONE> toPhoneClientNotificationQueue;
#endif

    // This holds the last QueueStatus send
    meshtastic_QueueStatus lastQueueStatus;

    /// The current nonce for the newest packet which has been queued for the phone. Bumped from
    /// whichever task queued it, read by loop(), hence atomic.
    std::atomic<uint32_t> fromNum{0};

    /// Updated in loop() to detect when fromNum changes
    uint32_t oldFromNum = 0;

    // An admin save's reply is queued after the save, so a retune at save time sends it on the new settings,
    // where the requester isn't listening.
    bool radioConfigDeferred = false;
    uint32_t radioConfigDeferredAtMs = 0;
    PacketId radioConfigAwaitsAckOf = 0;      // our reply that must be acked (or given up) before the retune; 0 = none
    bool radioConfigAwaitedReplySeen = false; // that reply has been in the router's pending-retransmission table
    uint32_t radioConfigAwaitedRetryMsec = 0; // its retransmission interval: how long its first retry's ack may take
    uint32_t radioConfigRetrySentAtMs = 0;    // when its first retry was seen sent; 0 = not yet
    bool radioConfigReplyLeftQueue = false;   // its original send has been seen out of the TX queue
    bool radioConfigRetryQueuedSeen = false;  // a retry of it has been seen in the TX queue after that

    /// Retune the radio to the current config and record the slot it is now committed to.
    void applyRadioConfig();

  public:
    enum APIState {
        STATE_DISCONNECTED, // Initial state, no API is connected
        STATE_BLE,
        STATE_WIFI,
        STATE_SERIAL,
        STATE_PACKET,
        STATE_HTTP,
        STATE_ETH
    };

    APIState api_state = STATE_DISCONNECTED;

    static bool isTextPayload(const meshtastic_MeshPacket *p)
    {
        if (moduleConfig.range_test.enabled && p->decoded.portnum == meshtastic_PortNum_RANGE_TEST_APP) {
            return true;
        }
        return p->decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP ||
               p->decoded.portnum == meshtastic_PortNum_DETECTION_SENSOR_APP ||
               p->decoded.portnum == meshtastic_PortNum_ALERT_APP;
    }

    /// True if the sender flagged this text as an alert: an ASCII BEL in the payload while at least
    /// one alert_bell_* output is enabled. Alerts deliberately break through a mute.
    static bool isAlertPayload(const meshtastic_MeshPacket &p);

    /// Returns false when a decoded NodeInfo/Waypoint payload fails nested protobuf decode (invalid
    /// UTF-8 under PB_VALIDATE_UTF8, etc.); other portnums pass through. Callers gate on the variant.
    static bool phonePayloadIsDecodable(const meshtastic_Data &decoded);

    /// Called when some new packets have arrived from one of the radios
    Observable<uint32_t> fromNumChanged;

    /// Called when radio config has changed (radios should observe this and set their hardware as required)
    Observable<void *> configChanged;

    MeshService();

    void init();

    /// Do idle processing (mostly processing messages which have been queued from the radio)
    void loop();

    /// Return the next packet destined to the phone.  FIXME, somehow use fromNum to allow the phone to retry the
    /// last few packets if needs to.
    meshtastic_MeshPacket *getForPhone() { return toPhoneQueue.dequeuePtr(0); }

    /// Allows the bluetooth handler to free packets after they have been sent
    void releaseToPool(meshtastic_MeshPacket *p) { packetPool.release(p); }

    /// Return the next QueueStatus packet destined to the phone.
    meshtastic_QueueStatus *getQueueStatusForPhone() { return toPhoneQueueStatusQueue.dequeuePtr(0); }

    /// Return the next MqttClientProxyMessage packet destined to the phone.
    meshtastic_MqttClientProxyMessage *getMqttClientProxyMessageForPhone() { return toPhoneMqttProxyQueue.dequeuePtr(0); }

    /// Return the next ClientNotification packet destined to the phone.
    meshtastic_ClientNotification *getClientNotificationForPhone() { return toPhoneClientNotificationQueue.dequeuePtr(0); }

    // search the queue for a request id and return the matching nodenum
    NodeNum getNodenumFromRequestId(uint32_t request_id);

    // Rewrite any queued-for-phone packet still carrying an uptime-seconds rx_time placeholder
    // into a real epoch, now that the wall clock is trustworthy.
    void reconcilePendingRxTimes();

    // Release QueueStatus packet to pool
    void releaseQueueStatusToPool(meshtastic_QueueStatus *p) { queueStatusPool.release(p); }

    // Release MqttClientProxyMessage packet to pool
    void releaseMqttClientProxyMessageToPool(meshtastic_MqttClientProxyMessage *p) { mqttClientProxyMessagePool.release(p); }

    /// Release the next ClientNotification packet to pool.
    void releaseClientNotificationToPool(meshtastic_ClientNotification *p) { clientNotificationPool.release(p); }

    /// Bump fromNum to signal connected clients to poll for new FromRadio data.
    /// Used by code paths (e.g. lockdown status queueing) that surface a new
    /// FromRadio variant without going through one of the existing pool-backed
    /// senders.
    void nudgeFromNum() { fromNum++; }

    /// Bumped with a nudgeFromNum() when our node num changes; the seen counter only advances once a
    /// notify pass has reached every client, so a move landing during a pass stays pending after it.
    std::atomic<uint32_t> identityGeneration{0};
    std::atomic<uint32_t> identityGenerationSeen{0};

    /// True while a node num change still owes connected clients a fresh MyInfo.
    bool identityMovePending() const { return identityGeneration != identityGenerationSeen; }

    /**
     *  Given a ToRadio buffer parse it and properly handle it (setup radio, owner or send packet into the mesh)
     * Called by PhoneAPI.handleToRadio.  Note: p is a scratch buffer, this function is allowed to write to it but it can not keep
     * a reference
     */
    void handleToRadio(meshtastic_MeshPacket &p);

    /// Transparent mode: hand a raw LoRa frame to the client without decrypting it. Takes ownership of p.
    void handleTransparentFromRadio(meshtastic_MeshPacket *p);

#if MESHTASTIC_ENABLE_FRAME_INJECTION
    /// Test/debug seam (build-flag gated, off by default): deliver a client-supplied frame into the
    /// receive pipeline as if it had arrived off the LoRa chip. See the definition for the wire format.
    void injectAsReceived(meshtastic_MeshPacket &p);
#endif

    /** The radioConfig object just changed, call this to force the hw to change to the new settings.
     * deferRadio saves now and leaves channel re-hash and retune to applyDeferredRadioConfig().
     */
    void reloadConfig(int saveWhat = SEGMENT_CONFIG | SEGMENT_MODULECONFIG | SEGMENT_DEVICESTATE | SEGMENT_CHANNELS,
                      bool deferRadio = false);

    /// A radio change saved with deferRadio that the radio hasn't been retuned to yet. Holds a pending reboot.
    bool isRadioConfigDeferred() const { return radioConfigDeferred; }

    /// Also hold the deferred retune until our packet `id` (the admin reply) is acked or its retransmissions give up,
    /// so a lost first transmission is retried where the requester is still listening. retryMsec is the reply's
    /// RadioInterface::getRetransmissionMsec(): past the cap, the retune still waits for the first retry to go out
    /// and then this long for its ack.
    void awaitAckBeforeRadioConfig(PacketId id, uint32_t retryMsec);

    /// Cap on a deferred radio change, so a saturated channel can't hold it forever. Covers one reply at
    /// LONG_SLOW (~3.3 s on air, a 64-slot contention window ~10 s); a pending awaited reply extends it to its retry.
    static constexpr uint32_t RADIO_CONFIG_DEFER_MAX_MS = 20 * 1000;

    /// Apply a deferred radio change once the awaited reply is acked (with none, once nothing is queued or on air),
    /// or once the cap has passed and a pending awaited reply's first retry has had its retransmission interval.
    void applyDeferredRadioConfig();
#ifdef PIO_UNIT_TESTING
    /// Make the pending deferral look ms older, so a test reaches the cap without moving the shared clock.
    void ageRadioConfigDeferralForTest(uint32_t ms) { radioConfigDeferredAtMs -= ms; }
    /// Same for the awaited reply's first retry, once one has been seen sent (no-op before).
    void ageAwaitedRetryForTest(uint32_t ms)
    {
        if (radioConfigRetrySentAtMs)
            radioConfigRetrySentAtMs -= ms;
    }
    /// Hold a radio change without saving one, for suites that must not write config.proto.
    void deferRadioConfigForTest()
    {
        radioConfigDeferred = true;
        radioConfigDeferredAtMs = Time::getMillis();
    }
    PacketId awaitedReplyForTest() const { return radioConfigAwaitsAckOf; }
#endif

    /// The owner User record just got updated, update our node DB and broadcast the info into the mesh
    void reloadOwner(bool shouldSave = true);

    /// What a user-initiated ping put on the air.
    enum class PingResult { Position, NodeInfo, NotSent };

    /// Two-line banner text reporting a PingResult.
    static const char *pingResultBanner(PingResult r)
    {
        switch (r) {
        case PingResult::Position:
            return "Position\nSent";
        case PingResult::NodeInfo:
            return "Node Info\nSent";
        default:
            return "Node Info\nNot Sent";
        }
    }

    /// User-initiated ping: sends our latest location to the mesh (if we have it), otherwise our nodeinfo.
    /// NodeInfo is held off only by the 60s interactive floor, not the 30 min periodic one.
    PingResult trySendPosition(NodeNum dest, bool wantReplies = false);

    /// Send a packet into the mesh - note p must have been allocated from packetPool.  We will return it to that pool after
    /// sending. This is the ONLY function you should use for sending messages into the mesh, because it also updates the nodedb
    /// cache
    /// Returns the router's verdict: ERRNO_OK / ERRNO_SHOULD_RELEASE accepted, anything else released unsent.
    ErrorCode sendToMesh(meshtastic_MeshPacket *p, RxSource src = RX_SRC_LOCAL, bool ccToPhone = false);

    /** Attempt to cancel a previously sent packet from this _local_ node.  Returns true if a packet was found we could cancel */
    bool cancelSending(PacketId id);

    /// Pull the latest power and time info into my nodeinfo
    meshtastic_NodeInfoLite *refreshLocalMeshNode();

    /// Send a packet to the phone
    void sendToPhone(meshtastic_MeshPacket *p);

    /// Send an MQTT message to the phone for client proxying
    virtual void sendMqttMessageToClientProxy(meshtastic_MqttClientProxyMessage *m);

    /// Send a ClientNotification to the phone
    virtual void sendClientNotification(meshtastic_ClientNotification *cn);

    /// Send an error response to the phone
    void sendRoutingErrorResponse(meshtastic_Routing_Error error, const meshtastic_MeshPacket *mp);

    bool isToPhoneQueueEmpty();

    /// Most packets waiting for the phone that still let a client-only telemetry reading in
    static constexpr int TOPHONE_TELEMETRY_MAX_QUEUED = 3;

    /// Room for a client-only telemetry reading: modules whose timers line up still get through, and a node with no
    /// client keeps no more than a few of its own readings queued, leaving the rest for received mesh traffic
    bool hasToPhoneRoomForTelemetry();

    ErrorCode sendQueueStatusToPhone(const meshtastic_QueueStatus &qs, ErrorCode res, uint32_t mesh_packet_id);

    /// Seconds since the packet arrived, or SINCE_UNKNOWN if it carries no trustworthy rx_time.
    uint32_t GetTimeSinceMeshPacket(const meshtastic_MeshPacket *mp);

  private:
#if HAS_GPS
    /// Called when our gps position has changed - updates nodedb and sends Location message out into the mesh
    /// returns 0 to allow further processing
    int onGPSChanged(const meshtastic::GPSStatus *arg);
#endif
    /// Handle a packet that just arrived from the radio.  This method does _not_ free the provided packet.  If it
    /// needs to keep the packet around it makes a copy
    int handleFromRadio(const meshtastic_MeshPacket *p);

    /// Transparent mode: queue a client frame on the radio verbatim and report the result to the client.
    void handleTransparentToRadio(const meshtastic_MeshPacket &p);
    friend class RoutingModule;
    friend class AdminModule; // delivers remote admin to the client in RoutingModule's place
#ifdef PIO_UNIT_TESTING
    friend class MeshServicePhoneDeliveryTest;
#endif
};

extern MeshService *service;
