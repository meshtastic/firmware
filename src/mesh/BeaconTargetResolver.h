#pragma once

#include "mesh/generated/meshtastic/config.pb.h"
#include "mesh/generated/meshtastic/module_config.pb.h"
#include <cstdint>

class Channels;

// Why a beacon target cannot be used. Every non-None reason is distinct so send-time can log its own WARN.
enum class BeaconTargetSkip : uint8_t {
    None = 0,
    ChannelIndexOutOfRange,
    ChannelUnusable,
    PresetInvalidForRegion,
    FrequencySlotOutOfRegion,
};

// One resolved beacon target: the target preset/region/slot and the channel its packet is addressed to.
struct BeaconTarget {
    meshtastic_Config_LoRaConfig_ModemPreset preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    bool usePreset = false;
    meshtastic_Config_LoRaConfig_RegionCode region = meshtastic_Config_LoRaConfig_RegionCode_UNSET;
    uint16_t slot = 0;        // resolved 1-based frequency slot
    uint32_t channelNum = 0;  // channel_num probe input (pin, home slot or derived)
    uint8_t channelIndex = 0; // channel-table slot to encrypt on
    char channelName[sizeof(meshtastic_ChannelSettings::name)] = {};
    bool homeRadio = false; // same preset/region/usePreset as the running radio
};

struct BeaconTargetResolution {
    BeaconTargetSkip skip = BeaconTargetSkip::None;
    BeaconTarget target;
};

// Pure target resolver shared by MeshBeaconBroadcastModule::sendBeacon() and
// RadioPathService::rebuildFromSettings(): channel usability, preset override, sibling region,
// frequency-slot pin validation and derived slot. No globals, logs or writes.
// `target` is null for the implicit primary-channel target when the broadcast list is empty.
// `homeSlot` is the running radio's resolved slot, used for an unpinned target on the home radio.
BeaconTargetResolution resolveBeaconTarget(const meshtastic_Config_LoRaConfig &homeLora, Channels &channels, uint32_t homeSlot,
                                           const meshtastic_ModuleConfig_MeshBeaconConfig_BroadcastTarget *target);
