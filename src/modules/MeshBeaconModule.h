#pragma once
#include "MeshRadio.h"
#include "Observer.h"
#include "ProtobufModule.h"
#include "RadioInterface.h"
#include "concurrency/OSThread.h"
#include "mesh/generated/meshtastic/mesh_beacon.pb.h"
#include "mesh/generated/meshtastic/module_config.pb.h"
#include <atomic>

// Short aliases for the MeshBeaconConfig.flags bitfield (see module_config.proto MeshBeaconConfig.Flags).
#define MESH_BEACON_FLAG_LISTEN_ENABLED meshtastic_ModuleConfig_MeshBeaconConfig_Flags_FLAG_LISTEN_ENABLED
#define MESH_BEACON_FLAG_BROADCAST_ENABLED meshtastic_ModuleConfig_MeshBeaconConfig_Flags_FLAG_BROADCAST_ENABLED
#define MESH_BEACON_FLAG_LEGACY_SPLIT meshtastic_ModuleConfig_MeshBeaconConfig_Flags_FLAG_LEGACY_SPLIT

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
// Whole feature off: beacon target radio sidecar and retune/restore hook.
typedef struct {
    bool inUse;
    PacketId id;
    meshtastic_Config_LoRaConfig_ModemPreset preset;
    uint16_t slot;
    bool legacyHopOverride;
    meshtastic_Config_LoRaConfig_RegionCode region;
    int16_t channelHash;
    uint32_t armedAtMs;
    bool usePreset;
} MeshBeaconModule_TargetRadioSettings;
#endif

/** Beacon configuration helpers shared by target path setup and offer validation. */
class MeshBeaconModule
{
  public:
    MeshBeaconModule();

#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    static bool reconfigureForBeaconTX(RadioInterface *iface, meshtastic_MeshPacket *p);
    static bool
    setTargetRadioSettings(const meshtastic_MeshPacket *p, meshtastic_Config_LoRaConfig_ModemPreset preset, uint16_t slot,
                           bool legacyHopOverride = false,
                           meshtastic_Config_LoRaConfig_RegionCode region = meshtastic_Config_LoRaConfig_RegionCode_UNSET,
                           int16_t channelHash = -1, bool usePreset = true);
    static const MeshBeaconModule_TargetRadioSettings *getTargetRadioSettings(const meshtastic_MeshPacket *p);
    static bool hasTargetRadioSettings(const meshtastic_MeshPacket *p);
    static void clearTargetRadioSettings(const meshtastic_MeshPacket *p);
    static bool beaconTxConfigInvalid(const meshtastic_MeshPacket *p);
#endif

    /**
     * The region that runs preset from region: region itself, its EU sibling, or nullptr. Without usePreset the preset
     * is not run, so it is region itself. No side effects.
     */
    static const RegionInfo *beaconRegionFor(meshtastic_Config_LoRaConfig_RegionCode region,
                                             meshtastic_Config_LoRaConfig_ModemPreset preset, bool usePreset = true);

    /** Clear what can never be valid in a beacon config. Run on admin writes and on the config loaded at boot. */
    static void sanitizeConfig(meshtastic_ModuleConfig_MeshBeaconConfig &bcfg);

    /**
     * The 1-based slot the offer advertises: its pin, else what a receiver derives from the offered region,
     * preset and channel name. derivedOut, if given, receives the derived slot alone.
     */
    static uint32_t offerFrequencySlot(const meshtastic_ModuleConfig_MeshBeaconConfig &bcfg, uint32_t *derivedOut = nullptr);

    /** False if the offer pins a slot the offered region does not hold, which withholds the whole offer. */
    static bool offerSlotUsable(const meshtastic_ModuleConfig_MeshBeaconConfig &bcfg);

    /** Copy the offer into an outgoing beacon, with offer_frequency_slot only where a receiver could not derive it. */
    static void fillOffer(meshtastic_MeshBeacon &beacon, const meshtastic_ModuleConfig_MeshBeaconConfig &bcfg);

  protected:
    // The name a beacon channel transmits under: its own, or for a blank-named channel the target preset's.
    static void beaconChannelName(const meshtastic_ChannelSettings &ch, meshtastic_Config_LoRaConfig_ModemPreset preset,
                                  char (&out)[sizeof(meshtastic_ChannelSettings::name)], bool usePreset = true);
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    static meshtastic_Config_LoRaConfig_ModemPreset originalModemPreset;
    static uint16_t originalLoraChannel;
    static meshtastic_Config_LoRaConfig_RegionCode originalRegion;
    static float originalOverrideFrequency;
    static int8_t originalTxPower;
    static uint32_t originalBandwidth;
    static bool originalUsePreset;
#endif
};

/**
 * Broadcaster: periodically sends MeshBeacon packets on the configured preset/channel.
 * Active only when the FLAG_BROADCAST_ENABLED bit is set in moduleConfig.mesh_beacon.flags.
 * Inherits ProtobufModule to access allocDataProtobuf + setStartDelay.
 *
 * Packet flow:
 *  Normal (combined):  one MESH_BEACON_APP carrying offer + message on the beacon radio config.
 *  Legacy split:       two packets when both text and offer are present and FLAG_LEGACY_SPLIT is set,
 *                      both sent on the same beacon radio settings:
 *                        A) MESH_BEACON_APP with offer only (no text).
 *                        B) TEXT_MESSAGE_APP with the text (for clients that only decode TEXT_MESSAGE_APP).
 */
class MeshBeaconBroadcastModule : private MeshBeaconModule,
                                  public ProtobufModule<meshtastic_MeshBeacon>,
                                  private concurrency::OSThread
{
    friend class MeshBeaconBroadcastModuleTestShim; // test/test_mesh_beacon reads the thread interval

  public:
    MeshBeaconBroadcastModule();

    // Mark the cached payload dirty (call after config change).
    void invalidateCache() { payloadCacheDirty = true; }

    // Re-evaluate the schedule shortly, so a saved enable or interval change does not wait out the old period.
    void reschedule();

  protected:
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &, meshtastic_MeshBeacon *) override { return false; }
    virtual int32_t runOnce() override;

  protected:
    void sendBeacon();
    void rebuildCache();

    // Send one beacon packet. p->channel already names the target's channel-table slot, so
    // perhapsEncode() encrypts with that channel's key.
    void sendBeaconPacket(meshtastic_MeshPacket *p);

    bool payloadCacheDirty = true;
    uint8_t payloadCache[meshtastic_MeshBeacon_size] = {};
    pb_size_t payloadCacheSize = 0;

    // Backoff while a due beacon is held by the air-util limit; 0 when not held.
    static constexpr uint32_t kAirtimeRetryMinMs = 5 * 60 * 1000;
    static constexpr uint32_t kAirtimeRetryMaxMs = 60 * 60 * 1000;
    uint32_t airtimeRetryMs = 0;

    // Set by reschedule(), which may run on another task; runOnce() honors one that lands while it runs.
    std::atomic<bool> rescheduleRequested{false};
};
extern MeshBeaconBroadcastModule *meshBeaconBroadcastModule;

/**
 * Listener: receives MESH_BEACON_APP packets and caches any offered channel/preset for the client
 * app to retrieve. It does NOT unwrap the text into a separate message - the original beacon packet
 * already reaches the client (handler returns CONTINUE), which reads `message` from it directly.
 * Does NOT auto-apply offered settings - client app must do so explicitly.
 * Active only when the FLAG_LISTEN_ENABLED bit is set in moduleConfig.mesh_beacon.flags.
 */
class MeshBeaconListenerModule : public ProtobufModule<meshtastic_MeshBeacon>, public Observable<const meshtastic_MeshPacket *>
{
  public:
    MeshBeaconListenerModule();

    struct BeaconOffer {
        bool valid;
        NodeNum sender;
        bool has_channel;
        meshtastic_ChannelSettings channel;
        meshtastic_Config_LoRaConfig_RegionCode region;
        meshtastic_Config_LoRaConfig_ModemPreset preset;
        // Only set when the sender's slot is not derivable from region, preset and channel name.
        bool has_frequency_slot;
        uint32_t frequency_slot;
        uint32_t received_at;
    };

    // Last received offer - accessible to admin/API for client app retrieval.
    static BeaconOffer lastReceivedOffer;

  protected:
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_MeshBeacon *b) override;
    virtual bool wantPacket(const meshtastic_MeshPacket *p) override;
};
extern MeshBeaconListenerModule *meshBeaconListenerModule;
