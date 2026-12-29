#pragma once

#include "mesh/generated/meshtastic/device_ui.pb.h"

namespace speakerVolume
{
using Level = meshtastic_DeviceUIConfig_SpeakerVolume;

constexpr Level effective(Level level)
{
    if (level < meshtastic_DeviceUIConfig_SpeakerVolume_VOLUME_MUTE || level > meshtastic_DeviceUIConfig_SpeakerVolume_VOLUME_MAX)
        return meshtastic_DeviceUIConfig_SpeakerVolume_VOLUME_MAX;
    return level;
}

// Keep the board's configured gain as the upper limit.
constexpr float scale(Level level)
{
    switch (level) {
    case meshtastic_DeviceUIConfig_SpeakerVolume_VOLUME_MUTE:
        return 0.0f;
    case meshtastic_DeviceUIConfig_SpeakerVolume_VOLUME_LOW:
        return 0.125f;
    case meshtastic_DeviceUIConfig_SpeakerVolume_VOLUME_MEDIUM:
        return 0.25f;
    case meshtastic_DeviceUIConfig_SpeakerVolume_VOLUME_HIGH:
        return 0.5f;
    default:
        return 1.0f;
    }
}
} // namespace speakerVolume
