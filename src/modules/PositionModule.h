#pragma once
#include <stdint.h>

#include "Default.h"
#include "ProtobufModule.h"
#include "concurrency/OSThread.h"

/**
 * Position module for sending/receiving positions into the mesh
 */
class PositionModule : public ProtobufModule<meshtastic_Position>, private concurrency::OSThread
{
    CallbackObserver<PositionModule, const meshtastic::Status *> nodeStatusObserver =
        CallbackObserver<PositionModule, const meshtastic::Status *>(this, &PositionModule::handleStatusUpdate);

    /// The id of the last packet we sent, to allow us to cancel it if we make something fresher
    PacketId prevPacketId = 0;

    /// We limit our GPS broadcasts to a max rate
    uint32_t lastGpsSend = 0;

    // Store the latest good lat / long
    int32_t lastGpsLatitude = 0;
    int32_t lastGpsLongitude = 0;

    /// We force a rebroadcast if the radio settings change
    uint32_t currentGeneration = 0;

    /// Monotonic counter for the position packets we send, so receivers can detect lost updates.
    /// This must not live in localPosition: every new GPS fix overwrites that struct wholesale and
    /// would reset the counter back to 1 on each fix.
    ///
    /// Starts at UINT32_MAX on purpose: the increment in allocPositionPacket() wraps to 0, and a
    /// zero-valued field is not serialized in proto3. So the first packet after a boot omits
    /// seq_number entirely, which tells a receiver "this device just restarted" and lets it tell a
    /// reboot apart from a lost packet. Every following packet counts up 1, 2, 3, ...
    uint32_t positionSequenceNumber = UINT32_MAX;

  public:
    /** Constructor
     * name is for debugging output
     */
    PositionModule();

    /**
     * Send our position into the mesh. True only when the router took the packet.
     */
    bool sendOurPosition(NodeNum dest, bool wantReplies = false, uint8_t channel = 0);
    /// The channel whose precision a directed send to `dest` takes; `fallback` unless PKC_ALWAYS. Exposed for tests.
    static uint8_t directedSendChannel(NodeNum dest, uint8_t fallback);
    bool sendOurPosition();

    /**
     * Answer a position request that arrived on a channel we never share position on (the event channel):
     * the reply goes out on the position channel at that channel's precision, tagged as a reply to req.
     * Subject to the same rules as allocReply(): the reply throttle, and no reply at all on a TAK tracker.
     * No-op when no channel carries positions.
     */
    void replyOnPositionChannel(const meshtastic_MeshPacket &req);

    void handleNewPosition();

    // Pure broadcast-policy helpers, split out so they're unit-testable without the module.
    // True when two coordinates truncate to the same precision cell (so a re-broadcast would be a
    // duplicate). precision 0 or >=32 returns false: no coarse cell to hold within, never suppress.
    static bool positionWithinPrecisionCell(int32_t aLat, int32_t aLon, int32_t bLat, int32_t bLon, uint32_t precision);
    // Effective min interval: stationary positions are held to stationaryFloorMs (when that is the
    // longer of the two); otherwise the normal configured interval.
    static uint32_t effectiveBroadcastIntervalMs(uint32_t configuredIntervalMs, bool stationary, uint32_t stationaryFloorMs);
    // Pure local-play policy: stream our own position to the phone/UI when we have a valid
    // position, the phone queue is idle, and the cadence has elapsed. everSentToPhone (rather
    // than a lastSentMs sentinel) marks the never-sent state, so a send stamped at millis()==0
    // still honors the cadence.
    static bool shouldSendPositionToPhone(bool hasValidPosition, bool phoneQueueEmpty, bool everSentToPhone, uint32_t nowMs,
                                          uint32_t lastSentMs, uint32_t intervalMs);
    // Copy the altitude fields position_flags selects, keeping the source's presence so an altitude
    // nobody supplied is not broadcast as 0 m.
    static void copyAltitudeFields(meshtastic_Position &to, const meshtastic_Position &from, uint32_t flags);
    // Position.ground_speed is km/h; TAKPacketV2.speed is cm/s. Rounds to nearest, saturates at UINT32_MAX.
    static uint32_t groundSpeedKmhToCmPerSec(uint32_t kmh);

  protected:
    /** Called to handle a particular incoming message

    @return true if you've guaranteed you've handled this message and no other handlers should be considered for it
    */
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Position *p) override;

    /** Messages can be received that have the want_response bit set.  If set, this callback will be invoked
     * so that subclasses can (optionally) send a response back to the original sender.  */
    virtual meshtastic_MeshPacket *allocReply() override;

    /** Does our periodic broadcast */
    virtual int32_t runOnce() override;

    meshtastic_MeshPacket *allocAtakPli();

  private:
    bool mayReplyTo(NodeNum from);
    meshtastic_MeshPacket *allocPositionPacket(uint32_t atPrecision);
    // Streams our own position to the connected phone/UI at full precision without touching the
    // mesh. Keeps the local view alive now that mesh position sharing is opt-in. Returns true
    // only when a packet was handed to the phone queue.
    bool sendOurPositionToPhone();
    // Tells the phone a tracker deep sleep follows in 5 s
    void announceSleep();
    bool sleepHeldOff = false; // a pending deep sleep waits on recent user input, not yet announced
    bool hasSentPositionToPhone = false;
    uint32_t lastPhoneSendMs = 0;
    static constexpr uint32_t sendToPhoneIntervalMs = 60 * 1000; // Matches telemetry's local cadence
    struct SmartPosition getDistanceTraveledSinceLastSend(meshtastic_PositionLite currentPosition);
    // Broadcast early when we have moved far enough since the last send, subject to the minimum
    // interval. Stamps the cadence and the last-sent coords only on a send that went out.
    void trySmartBroadcast(const meshtastic_PositionLite &selfPos, uint32_t nowMs);
    // True when some channel shares position. With announceOff, logs "off" once until sharing is seen on again.
    bool positionSharingEnabled(bool announceOff);
    bool sharingOffAnnounced = false;
    // True when our position is unchanged since the last broadcast: it truncates to the same
    // precision grid cell, so re-sending would be a duplicate that traffic management dedups
    // downstream anyway. Used to hold stationary broadcasts to a 12h floor. useConfiguredPrecision
    // gauges movement at our own configured (unclamped) precision rather than the on-wire
    // (public-clamped) precision - trackers report finer movement.
    bool positionUnchangedSinceLastSend(const meshtastic_PositionLite &selfPos, bool useConfiguredPrecision);
    void trySetRtc(meshtastic_Position p, bool isLocal, bool forceUpdate = false);
    uint32_t precision;
    void sendLostAndFoundText();
    bool hasQualityTimesource();
    bool hasGPS();
    uint32_t lastSentReply = 0; // Last time we sent a position reply (used for reply throttling only)

#if USERPREFS_EVENT_MODE
    // In event mode we want to prevent excessive position broadcasts
    // we set the minimum interval to 5m
    const uint32_t minimumTimeThreshold =
        max(uint32_t(300000), Default::getConfiguredOrDefaultMs(config.position.broadcast_smart_minimum_interval_secs,
                                                                default_broadcast_smart_minimum_interval_secs));
#else
    const uint32_t minimumTimeThreshold = Default::getConfiguredOrDefaultMs(config.position.broadcast_smart_minimum_interval_secs,
                                                                            default_broadcast_smart_minimum_interval_secs);
#endif
};

struct SmartPosition {
    float distanceTraveled;
    uint32_t distanceThreshold;
    bool hasTraveledOverThreshold;
};

extern PositionModule *positionModule;