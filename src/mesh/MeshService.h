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

/** Flags for MeshService::applyConfigChange().
 *
 * A flags enum rather than a pair of bools on purpose: `reboot` and `radioAffected` are both
 * bools, sit in different positions in the helpers this replaced, and transposing them compiles
 * silently while doing the opposite of what was meant.
 */
enum ConfigApplyFlags : uint8_t {
    CONFIG_APPLY_NONE = 0,        // persist only
    CONFIG_APPLY_RADIO = 1 << 0,  // region/preset/freq/channel/PSK - re-init the LoRa chip
    CONFIG_APPLY_REBOOT = 1 << 1, // field only takes effect after a restart
};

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

    /** The radioConfig object just changed, call this to force the hw to change to the new settings
     * @param radioAffected when false, suppresses the live LoRa reconfigure even if saveWhat
     *        includes SEGMENT_CONFIG/SEGMENT_CHANNELS; the save-to-disk always happens. Defaults
     *        to true so callers that only pass saveWhat keep the historical bitmask behavior.
     */
    virtual void reloadConfig(int saveWhat = SEGMENT_CONFIG | SEGMENT_MODULECONFIG | SEGMENT_DEVICESTATE | SEGMENT_CHANNELS,
                              bool radioAffected = true);

    /** Persist `saveWhat`, then optionally reconfigure the radio and/or schedule a reboot.
     *
     * The single entry point for applying a config change. `flags` is mandatory so every call
     * site states whether the LoRa chip needs re-initialising and whether the field only takes
     * effect after a restart - neither is inferable from the segment mask, because SEGMENT_CONFIG
     * is one monolithic file covering all eight sub-messages.
     *
     * `rebootSeconds` is ignored unless CONFIG_APPLY_REBOOT is set. It exists because one caller
     * (InkHUD's wifi-recovery path) deliberately uses a shorter delay than the default.
     *
     * AdminModule must not call this directly - it goes through saveChanges(), which additionally
     * defers the write while a remote-admin edit transaction is open.
     */
    void applyConfigChange(int saveWhat, uint8_t flags, int32_t rebootSeconds = DEFAULT_REBOOT_SECONDS);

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
#ifdef PIO_UNIT_TESTING
    friend class MeshServicePhoneDeliveryTest;
#endif
};

extern MeshService *service;
