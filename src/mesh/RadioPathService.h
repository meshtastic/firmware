#pragma once

#include "RadioPath.h"
#include "RadioPathHook.h"
#include "RadioPlacement.h"
#include "concurrency/Lock.h"
#include <atomic>
#include <memory>
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
#include "Channels.h"
#endif

constexpr uint8_t RADIO_PATH_CHANNEL_INVALID = 0xff;

enum class RadioPathRebuildMode : uint8_t { Full = 0, LeadOnly = 1 };

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
/// Whole feature off: single-path stub; calls fold away so no sidecar/hook/listen-set code is emitted.
class RadioPathService
{
  public:
    void reset() {}
    bool publish(const RadioPath *, uint8_t) { return true; }
    bool rebuildFromSettings(RadioPathRebuildMode = RadioPathRebuildMode::Full) { return true; }
    PathRef beaconPathForTarget(uint8_t) const { return PathRef{}; }
    uint8_t publishedPathCount() const { return 1; }
    PathRef refFor(uint8_t id) const { return id == 0 ? PathRef{1, 0} : PathRef{}; }
    bool pathSidebandOffDefaultSlot(PathRef) const { return false; }
    uint8_t automaticSidebandPresets(AutoSidebandPreset *, uint8_t) const { return 0; }
    bool resolve(PathRef, RadioPath &) const { return false; }
    bool isLive(PathRef ref) const { return ref.valid(); }
    bool singlePath() const { return true; }
    void noteReceivePlacedPaths(const PathRef *, uint8_t, uint8_t = 0) {}
    uint8_t ownChannelForPath(PathRef) const { return channels.getPrimaryIndex(); }
    uint8_t leadPathChannel() const { return channels.getPrimaryIndex(); }
    PathRef leadPath() const { return PathRef{1, 0}; }
    float activeDutyCycleLimit() const { return 100.0f; }
    RadioPathRole pathRole(PathRef) const { return RadioPathRole::Lead; }
    bool pathReceives(PathRef) const { return true; }
    uint32_t txPacketTimeMsec(RadioInterface &, const meshtastic_MeshPacket &) const { return 0; }
    uint8_t copyPublishedPaths(RadioPath *, PathRef *, uint8_t) const { return 0; }
    uint8_t channelForPath(PathRef, uint8_t requested) { return requested; }
    uint8_t replyChannelFor(PathRef, uint8_t channel) { return channel; }
    uint8_t ackChannelFor(PathRef, uint8_t channel, NodeNum) { return channel; }
    bool prepareTx(RadioInterface &, meshtastic_MeshPacket &) { return true; }
    void finishTx(RadioInterface &, meshtastic_MeshPacket &, TxOutcome) {}
    bool txAttemptActive(const RadioInterface &) const { return false; }
    bool txAttemptSwitched(const RadioInterface &) const { return false; }
    void restoreListen(RadioInterface &) {}
    void noteTxListenSetLost(const RadioInterface &) {}
    float txDutyCycleLimit(const RadioInterface &, const meshtastic_MeshPacket &) const { return 100.0f; }
    bool usesTargetPathDutyLimit(const meshtastic_MeshPacket &) const { return false; }
    uint8_t packetPathRank(const meshtastic_MeshPacket &) const { return 0; }
    bool selectTx(meshtastic_MeshPacket &, const TxIntent &) { return false; }
    uint8_t channelForPacket(const meshtastic_MeshPacket &p) const { return p.channel; }
    PathRef pathOfPacket(const meshtastic_MeshPacket &) const { return PathRef{}; }
    bool retainPath(PathRef) { return false; }
    void releasePath(PathRef) {}
    RxContext captureRx(const RadioInterface &, const RxStatus &) const { return RxContext{}; }
    uint32_t rxAirtimeMs(const RxContext &, uint32_t, uint8_t, bool, bool) const { return 0; }
    bool retain(PathRef) { return false; }
    bool release(PathRef) { return false; }
    bool isPinned() const { return false; }
    uint32_t generation() const { return 0; }
    uint32_t channelRevision() const { return 0; }
    bool beaconPathsChanged() const { return false; }
    bool settingsMatchTable() const { return true; }
    bool refreshChannels() { return false; }
    bool bindPacket(meshtastic_MeshPacket *, PathRef, uint8_t = RADIO_PATH_CHANNEL_INVALID, int16_t = -1, uint8_t = 0xff,
                    uint32_t = 0, PathRef = PathRef{})
    {
        return true;
    }
    bool validatePacketContext(const meshtastic_MeshPacket *) const { return false; }
    bool validatePacketContext(const PacketContext &) const { return false; }
    void releasePacket(meshtastic_MeshPacket *) {}
    bool bindRxContext(meshtastic_MeshPacket *, const RxContext &) { return false; }
    bool bindUnknownRxCapture(meshtastic_MeshPacket *, const RxContext &) { return false; }
    bool hasUnknownRxCapture(const meshtastic_MeshPacket *) const { return false; }
    RxContext rxContextFor(const meshtastic_MeshPacket *) const { return RxContext{}; }
    bool validateRxContext(const RxContext &) const { return false; }
    bool markRxAuthenticated(meshtastic_MeshPacket *) { return false; }
    void setCommitSerialForTest(uint32_t) {}
};
inline RadioPathService radioPathService;
#else
// Fixed RF generation table with one commit serial: stale references fail lookup by serial.
class RadioPathService : public RadioPathHook
{
  public:
    void reset();

    // Publish a new table; rejects overflow or replacement while any generation reference is pinned.
    bool publish(const RadioPath *paths, uint8_t count);

    // Rebuild the local table from committed LoRa/channel/beacon settings (path 0 mesh, targets 1..4).
    bool rebuildFromSettings(RadioPathRebuildMode mode = RadioPathRebuildMode::Full);
    PathRef beaconPathForTarget(uint8_t targetIndex) const;
    uint8_t publishedPathCount() const;

    /// Transparent mode: use a client's paths from the next rebuild on. The first is path 0, and they apply only while
    /// the LoRa config still says the same of it. Bits in transmitOnly keep a path off the detectors. Count 0 clears.
    void setClientPaths(const RadioPath *paths, uint8_t count, uint8_t transmitOnly);
    /// True while the published table is the client's.
    bool clientPathsApply() const;
    bool pathTransmitOnly(PathRef ref) const;
    /// Copy the client's side paths behind the lead path. False if there are none for it.
    bool appendClientPaths(const RadioPath &lead, RadioPath *paths, uint8_t &count) const;

    /// True if this radio, or the transparent device used as one, listens on several SFs at once.
    bool hearsSeveralSfs() const;
    void noteRemoteDetectors(uint8_t count) { remoteDetectors = count; }

    PathRef refFor(uint8_t id) const;
    bool resolve(PathRef ref, RadioPath &out) const;
    bool isLive(PathRef ref) const;
    /// Single-path fast path: hooks are inert with zero or one published path.
    bool singlePath() const;
    /// Report which paths this radio placed as receive detectors (affects effective single-path mode).
    void noteReceivePlacedPaths(const PathRef *refs, uint8_t count, uint8_t radio = 0);
    /// Record which radio serves each published path. Until the next rebuild; without one, radio 0 serves them all.
    void setPlacement(const RadioPlacement &placement);
    /// The radio that sends and receives on this path; radio 0 for an unknown or stale one.
    uint8_t radioForPath(PathRef ref) const;
    /// Where a radio listens between transmissions, or an invalid reference if it has no path.
    PathRef homePath(uint8_t radio) const;
    /// False for a path that must never have a detector.
    bool pathMayListen(PathRef ref) const;
    /// True when this path was joined by a sideband channel on a non-default frequency slot.
    bool pathSidebandOffDefaultSlot(PathRef ref) const;
    /// Automatic sideband presets with names, nearest to the lead SF first.
    uint8_t automaticSidebandPresets(AutoSidebandPreset *out, uint8_t maxCount) const;
    /// The channel a path sends on when nothing asks for another: the primary on the lead path.
    uint8_t ownChannelForPath(PathRef ref) const;
    uint8_t leadPathChannel() const;
    /// Path 0, the settings the user configured.
    PathRef leadPath() const;
    /// Strictest duty-cycle limit across the paths routine traffic can use: all but the beacon-only ones.
    float activeDutyCycleLimit() const;
    RadioPathRole pathRole(PathRef ref) const;
    /// True when the path is receive-placed (lead path always receives; side paths need a detector on some radio).
    bool pathReceives(PathRef ref) const;
    /// Snapshot published path entries and refs in id order; returns count copied.
    uint8_t copyPublishedPaths(RadioPath *paths, PathRef *refs, uint8_t maxCount) const;
    uint8_t channelForPath(PathRef ref, uint8_t requested);
    /// Channel for an answer to what came in on this channel and path. An answer always goes back on the arrival path, as a
    /// node on one SF hears nothing else, so a private channel that otherwise only receives there may send it.
    uint8_t replyChannelFor(PathRef arrival, uint8_t channel);
    /// The same for an ACK or NAK, which may answer a PKI DM and so not know its channel.
    uint8_t ackChannelFor(PathRef arrival, uint8_t channel, NodeNum to);

    bool prepareTx(RadioInterface &iface, meshtastic_MeshPacket &p) override;
    void finishTx(RadioInterface &iface, meshtastic_MeshPacket &p, TxOutcome outcome) override;
    /// True between a successful prepareTx() and its finishTx() for this interface.
    bool txAttemptActive(const RadioInterface &iface) const;
    /// The same for whichever radio serves this path, for callers that don't know the radios apart.
    bool txAttemptActiveOn(PathRef path) const;
    /// True when that attempt moved the radio off its listen paths.
    bool txAttemptSwitched(const RadioInterface &iface) const;
    /// End the attempt: put the listen paths back if it moved the radio. A failure disables the radio.
    void restoreListen(RadioInterface &iface);
    /// Record that recovery during the active attempt lost the multi-detector listen set.
    void noteTxListenSetLost(const RadioInterface &iface);
    float txDutyCycleLimit(const RadioInterface &iface, const meshtastic_MeshPacket &p) const override;
    /// True when target-aware duty gating applies: multi-path, or a bound beacon target on one receive path.
    bool usesTargetPathDutyLimit(const meshtastic_MeshPacket &p) const;
    /// Queue rank: lead path 0, every other path 1; no/unknown/stale path uses 1.
    uint8_t packetPathRank(const meshtastic_MeshPacket &p) const;
    bool selectTx(meshtastic_MeshPacket &p, const TxIntent &intent) override;
    uint8_t channelForPacket(const meshtastic_MeshPacket &p) const override;
    PathRef pathOfPacket(const meshtastic_MeshPacket &p) const override;
    bool retainPath(PathRef ref) override;
    void releasePath(PathRef ref) override;
    RxContext captureRx(const RadioInterface &iface, const RxStatus &status) const override;
    uint32_t rxAirtimeMs(const RxContext &rx, uint32_t totalPacketLen, uint8_t rxCR, bool hasCRC,
                         bool headerInfoValid) const override;
    /// Airtime of p on its selected path (fallback to the interface estimate when unbound or single-path).
    uint32_t txPacketTimeMsec(RadioInterface &iface, const meshtastic_MeshPacket &p) const;

    bool retain(PathRef ref);
    bool release(PathRef ref);
    bool isPinned() const;

    uint32_t generation() const;
    uint32_t channelRevision() const;
    /// True when beacon target settings differ from the last successful path rebuild.
    bool beaconPathsChanged() const;
    /// True when the current settings would build the table already published, so applying them disturbs no traffic.
    bool settingsMatchTable() const;
    /// Recompute the channels' names and hashes on the published table, after a channel edit that leaves it as it is.
    /// Returns true if a channel is no longer what peers were heard on under its number.
    bool refreshChannels();

    bool bindPacket(meshtastic_MeshPacket *p, PathRef path, uint8_t channelIndex = RADIO_PATH_CHANNEL_INVALID,
                    int16_t wireHashOverride = -1, uint8_t hopOverride = 0xff, uint32_t expiryMs = 0,
                    PathRef fallbackPath = PathRef{});
    bool validatePacketContext(const meshtastic_MeshPacket *p) const;
    bool validatePacketContext(const PacketContext &ctx) const;
    void releasePacket(meshtastic_MeshPacket *p);

    bool bindRxContext(meshtastic_MeshPacket *p, const RxContext &rx);
    bool bindUnknownRxCapture(meshtastic_MeshPacket *p, const RxContext &rx);
    bool hasUnknownRxCapture(const meshtastic_MeshPacket *p) const;
    RxContext rxContextFor(const meshtastic_MeshPacket *p) const;
    bool validateRxContext(const RxContext &rx) const;
    bool markRxAuthenticated(meshtastic_MeshPacket *p);

    void setCommitSerialForTest(uint32_t serial);

  private:
    struct Entry {
        RadioPath path;
        uint32_t generation = 0;
        uint16_t refs = 0;
        bool valid = false;
        bool sidebandOffDefaultSlot = false;
        RadioPathRole role = RadioPathRole::Lead;
        uint8_t radio = 0;
    };

    mutable concurrency::Lock lock;
    Entry entries[MAX_RADIO_PATHS];
    uint32_t commitSerial = 0;
    uint8_t receivePlacedMasks[MESHTASTIC_MAX_RADIOS] = {}; // each radio reports its own
    uint8_t homePaths[MESHTASTIC_MAX_RADIOS] = {};
    std::atomic<bool> singlePathCache{true};
    uint8_t pathCount = 0;
    PathRef beaconTargets[4];
    uint8_t pathChannels[MAX_RADIO_PATHS] = {};
    struct BeaconTargetSnapshot {
        bool has_preset = false;
        meshtastic_Config_LoRaConfig_ModemPreset preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
        meshtastic_Config_LoRaConfig_RegionCode region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
        bool has_channel_index = false;
        uint32_t channel_index = 0;
        bool has_frequency_slot = false;
        uint32_t frequency_slot = 0;
    };
    struct BeaconSnapshot {
        bool enabled = false;
        uint8_t count = 0;
        BeaconTargetSnapshot targets[4];
    };
    BeaconSnapshot appliedBeacon;
    bool appliedBeaconValid = false;
    struct TxAttempt {
        const RadioInterface *iface = nullptr;
        bool switched = false;
        bool listenSetLost = false;
    };
    TxAttempt txAttempts[MESHTASTIC_MAX_RADIOS]; // one each, as radios on different bands send at the same time

    struct ClientPaths {
        RadioPath paths[MAX_RADIO_PATHS];
        uint8_t count = 0;
        uint8_t transmitOnly = 0;
    };
    std::unique_ptr<ClientPaths> clientPaths; // only while a client uses this radio on several paths
    bool clientPathsPublished = false;
    uint8_t appliedTransmitOnly = 0;
    uint8_t remoteDetectors = 0;

    Entry *findLocked(PathRef ref);
    const Entry *findLocked(PathRef ref) const;
    bool retainLocked(PathRef ref);
    bool releaseLocked(PathRef ref);
    bool isPinnedLocked() const;
    bool publishLocked(const RadioPath *paths, uint8_t count);
    void resetPlacementLocked();
    uint8_t receivePlacedLocked() const;
    TxAttempt *attemptOf(const RadioInterface &iface);
    const TxAttempt *attemptOf(const RadioInterface &iface) const;
    void updateSinglePathCacheLocked();
    void captureBeaconSnapshot();
};

#endif

extern RadioPathService radioPathService;
