#pragma once
#include "MeshRadio.h"
#include "Observer.h"
#include "ProtobufModule.h"
#include "RadioInterface.h"
#include "RadioTxHook.h"
#include "concurrency/OSThread.h"
#include "mesh/generated/meshtastic/mesh_beacon.pb.h"
#include "mesh/generated/meshtastic/module_config.pb.h"
#include <atomic>

// Short aliases for the MeshBeaconConfig.flags bitfield (see module_config.proto MeshBeaconConfig.Flags).
#define MESH_BEACON_FLAG_LISTEN_ENABLED meshtastic_ModuleConfig_MeshBeaconConfig_Flags_FLAG_LISTEN_ENABLED
#define MESH_BEACON_FLAG_BROADCAST_ENABLED meshtastic_ModuleConfig_MeshBeaconConfig_Flags_FLAG_BROADCAST_ENABLED
#define MESH_BEACON_FLAG_LEGACY_SPLIT meshtastic_ModuleConfig_MeshBeaconConfig_Flags_FLAG_LEGACY_SPLIT
#define MESH_BEACON_FLAG_OFFER_OWN_SETTINGS meshtastic_ModuleConfig_MeshBeaconConfig_Flags_FLAG_OFFER_OWN_SETTINGS

// Sidecar entry pairing a packet ID with target radio settings for beacon TX. The channel is not here:
// the packet is addressed at its channel-table index, so perhapsEncode() keys it like any other packet.
typedef struct {
    bool inUse;
    PacketId id;
    meshtastic_Config_LoRaConfig_ModemPreset preset;
    // 1-based frequency slot, resolved by sendBeacon(): a pin, or derived for the target's region, preset and
    // channel name. 0 leaves the derivation to applyModemConfig() on the primary channel's name.
    uint16_t slot;
    // When true, reconfigureForBeaconTX sets hop_start=1 so pre-2.7.20 firmware
    // (which drops hop_start==0 packets) accepts the zero-hop beacon.
    bool legacyHopOverride;
    // Per-target radio settings. UNSET region means use current lora.region.
    meshtastic_Config_LoRaConfig_RegionCode region;
    // Wire hash for the packet header, or -1 to keep what perhapsEncode() stamped. Needed when a blank-named
    // channel goes out on another preset: its name, and so its hash, is that preset's, not the running one's.
    int16_t channelHash;
    // When the entry was armed. A beacon still queued a broadcast interval later is dropped, not sent.
    uint32_t armedAtMs;
    // False keeps the node's custom modem params, for a target that names no preset on a node not using one.
    bool usePreset;
} MeshBeaconModule_TargetRadioSettings;

/**
 * Base class: holds the radio-switching sidecar table and static helpers.
 * The sidecar avoids touching MeshPacket proto fields for per-packet radio state.
 */
class MeshBeaconModule
{
  public:
    MeshBeaconModule();

    /**
     * Reconfigure the radio for beacon TX, or restore to original config if p is NULL.
     * Returns true if the radio was reconfigured (caller must re-run transmit delay for CCA).
     * Driven by the broadcast_targets entry associated with the packet.
     */
    static bool reconfigureForBeaconTX(RadioInterface *iface, meshtastic_MeshPacket *p);

    /**
     * Associate target radio settings with an outgoing packet by its ID.
     * Sidecar holds 8 entries; on overflow a stale entry goes first, and an evicted packet is dropped at TX.
     * Returns false if no entry could be claimed, in which case the packet must not be sent.
     */
    static bool
    setTargetRadioSettings(const meshtastic_MeshPacket *p, meshtastic_Config_LoRaConfig_ModemPreset preset, uint16_t slot,
                           bool legacyHopOverride = false,
                           meshtastic_Config_LoRaConfig_RegionCode region = meshtastic_Config_LoRaConfig_RegionCode_UNSET,
                           int16_t channelHash = -1, bool usePreset = true);

    /** The sidecar entry for this packet, or nullptr. */
    static const MeshBeaconModule_TargetRadioSettings *getTargetRadioSettings(const meshtastic_MeshPacket *p);

    /**
     * Returns true if the sidecar table contains an entry for this packet's ID.
     * Used via MeshBeaconTxHook to keep the driver from listening while a beacon is queued.
     */
    static bool hasTargetRadioSettings(const meshtastic_MeshPacket *p);

    /**
     * Remove the sidecar entry for this packet after it has been sent.
     * Called via MeshBeaconTxHook once the driver is done with the packet.
     */
    static void clearTargetRadioSettings(const meshtastic_MeshPacket *p);

    /**
     * True if p must NOT be transmitted: it is tagged for a beacon radio switch whose preset is invalid for
     * the target region, or would key an unlicensed node up on a ham-only (licensed-only) region, or it
     * has sat queued past a broadcast interval, or it lost its sidecar entry to eviction. The radio
     * driver drops such packets rather than sending them on the current config. False for any other
     * packet (normal traffic is never affected).
     */
    static bool beaconTxConfigInvalid(const meshtastic_MeshPacket *p);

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

    /**
     * False if the offer names a frequency the offered region does not hold - a pinned slot past its slot count, or
     * this radio's override frequency outside its band - which withholds the whole offer.
     */
    static bool offerSlotUsable(const meshtastic_ModuleConfig_MeshBeaconConfig &bcfg);
    /** The radio's own LoRa config, with any field a beacon switch has borrowed put back. */
    static meshtastic_Config_LoRaConfig homeLoraConfig();

    /** Copy the offer into an outgoing beacon, with offer_frequency_slot only where a receiver could not derive it. */
    static void fillOffer(meshtastic_MeshBeacon &beacon, const meshtastic_ModuleConfig_MeshBeaconConfig &bcfg);
    /** Fill the offer's region, modulation and frequency from this radio's own LoRa config (FLAG_OFFER_OWN_SETTINGS). */
    static void fillOwnSettingsOffer(meshtastic_MeshBeacon &beacon);

  protected:
    // The name a beacon channel transmits under: its own, or for a blank-named channel the target preset's.
    static void beaconChannelName(const meshtastic_ChannelSettings &ch, meshtastic_Config_LoRaConfig_ModemPreset preset,
                                  char (&out)[sizeof(meshtastic_ChannelSettings::name)], bool usePreset = true);

    static meshtastic_Config_LoRaConfig_ModemPreset originalModemPreset;
    static uint16_t originalLoraChannel;
    static meshtastic_Config_LoRaConfig_RegionCode originalRegion;
    static float originalOverrideFrequency;
    static int8_t originalTxPower;
    static uint32_t originalBandwidth;
    static bool originalUsePreset;
};

/**
 * Carries the beacon's radio switching into the radio driver's TX lifecycle, so the driver holds no
 * beacon-specific code. One instance is created with the beacon modules and registers itself.
 */
class MeshBeaconTxHook : public RadioTxHook
{
  public:
    PreTxAction beforeTransmit(RadioInterface *iface, meshtastic_MeshPacket *p) override;
    bool holdsRadio(const meshtastic_MeshPacket *p) override;
    void packetReleased(RadioInterface *iface, const meshtastic_MeshPacket *p) override;
};

extern MeshBeaconTxHook *meshBeaconTxHook;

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
        bool has_preset;
        meshtastic_Config_LoRaConfig_ModemPreset preset;
        // Custom settings, for a mesh that runs no preset. A sender never sets both this and has_preset.
        bool has_custom_modem;
        meshtastic_CustomModem custom_modem;
        // Only set when the sender's slot is not derivable from region, preset and channel name.
        bool has_frequency_slot;
        uint32_t frequency_slot;
        // A frequency in MHz off the slot grid. A sender never sets both this and has_frequency_slot.
        bool has_override_frequency;
        float override_frequency;
        uint32_t received_at;
    };

    // Last received offer - accessible to admin/API for client app retrieval.
    static BeaconOffer lastReceivedOffer;

  protected:
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_MeshBeacon *b) override;
    virtual bool wantPacket(const meshtastic_MeshPacket *p) override;
};
extern MeshBeaconListenerModule *meshBeaconListenerModule;
