#include "BeaconTargetResolver.h"
#include "Channels.h"
#include "DisplayFormatters.h"
#include "RadioPath.h"
#include <cstring>

BeaconTargetResolution resolveBeaconTarget(const meshtastic_Config_LoRaConfig &homeLora, Channels &channels, uint32_t homeSlot,
                                           const meshtastic_ModuleConfig_MeshBeaconConfig_BroadcastTarget *target)
{
    BeaconTargetResolution result;
    BeaconTarget &out = result.target;

    // Channel-table slot: an unusable explicit index skips the target rather than falling back to
    // the primary, which would encrypt under another name and key.
    ChannelIndex channelIndex = channels.getPrimaryIndex();
    if (target && target->has_channel_index) {
        if (target->channel_index >= channels.getNumChannels()) {
            result.skip = BeaconTargetSkip::ChannelIndexOutOfRange;
            return result;
        }
        const meshtastic_Channel &ch = channels.getByIndex((ChannelIndex)target->channel_index);
        if (!ch.has_settings || ch.role == meshtastic_Channel_Role_DISABLED ||
            (ch.settings.name[0] == '\0' && ch.settings.psk.size == 0)) {
            result.skip = BeaconTargetSkip::ChannelUnusable;
            return result;
        }
        channelIndex = (ChannelIndex)target->channel_index;
    }
    out.channelIndex = channelIndex;

    // Preset: a named target preset is always run; otherwise the running config's preset/custom params.
    out.preset = homeLora.modem_preset;
    out.usePreset = homeLora.use_preset;
    if (target && target->has_preset) {
        out.preset = target->preset;
        out.usePreset = true;
    }

    // Region: explicit target region else running region; an EU sibling that owns the preset runs it there.
    const meshtastic_Config_LoRaConfig_RegionCode rawRegion =
        (target && target->region != meshtastic_Config_LoRaConfig_RegionCode_UNSET) ? target->region : homeLora.region;
    const RegionInfo *region = getRegion(rawRegion);
    const RegionInfo *runs =
        (!out.usePreset || region->supportsPreset(out.preset)) ? region : radioPathRegionSwapForPreset(rawRegion, out.preset);
    if (!runs) {
        out.region = rawRegion;
        // The implicit no-target-list entry keeps the running radio; an explicit invalid target skips.
        if (target) {
            result.skip = BeaconTargetSkip::PresetInvalidForRegion;
            return result;
        }
        runs = region;
    }
    out.region = runs->code;

    // A blank channel name is the target preset's default channel name; an explicit name is kept.
    const meshtastic_ChannelSettings &settings = channels.getByIndex(channelIndex).settings;
    const char *name =
        settings.name[0] ? settings.name : DisplayFormatters::getModemPresetDisplayName(out.preset, false, out.usePreset);
    strncpy(out.channelName, name, sizeof(out.channelName) - 1);
    out.channelName[sizeof(out.channelName) - 1] = '\0';

    // Probe for slot rules: target settings with the home override frequency cleared (targets use the
    // region's slot frequency, not the running radio's override).
    meshtastic_Config_LoRaConfig probe = homeLora;
    probe.use_preset = out.usePreset;
    probe.modem_preset = out.preset;
    probe.region = runs->code;
    probe.override_frequency = 0;

    out.homeRadio = out.region == homeLora.region && out.preset == homeLora.modem_preset && out.usePreset == homeLora.use_preset;
    const bool pinned = target && target->has_frequency_slot && target->frequency_slot > 0;
    if (pinned && target->frequency_slot > radioPathFrequencySlotCount(probe, runs)) {
        result.skip = BeaconTargetSkip::FrequencySlotOutOfRegion;
        return result;
    }
    probe.channel_num = pinned ? target->frequency_slot : out.homeRadio ? homeSlot : 0;
    out.channelNum = probe.channel_num;
    out.slot = (uint16_t)radioPathResolveFrequencySlot(probe, out.channelName, runs);
    result.skip = BeaconTargetSkip::None;
    return result;
}
