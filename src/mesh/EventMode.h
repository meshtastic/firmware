#pragma once

#include "mesh/generated/meshtastic/mesh.pb.h"
#include <stdint.h>

// Event mode is on when the build sets USERPREFS_EVENT_MODE or this image's factory profile has event_mode.
// It is decided once per boot from the image and nothing at runtime can change it, so a user can't turn it off.
#if MESHTASTIC_EXCLUDE_FACTORY_PROFILE
// Without a factory profile only the build can turn event mode on, so everything folds to constants.
#include "MeshTypes.h"

namespace eventMode
{
#if USERPREFS_EVENT_MODE && defined(USERPREFS_EVENT_MODE_HOP_LIMIT)
constexpr uint8_t kBuildHopLimit = USERPREFS_EVENT_MODE_HOP_LIMIT;
#else
constexpr uint8_t kBuildHopLimit = HOP_RELIABLE;
#endif

constexpr bool active()
{
#if USERPREFS_EVENT_MODE
    return true;
#else
    return false;
#endif
}

constexpr uint8_t hopLimit()
{
    return kBuildHopLimit;
}

constexpr uint8_t relayHopLimit()
{
    return kBuildHopLimit > 0 ? kBuildHopLimit - 1 : 0;
}

constexpr meshtastic_FirmwareEdition firmwareEdition()
{
#ifdef USERPREFS_FIRMWARE_EDITION
    return USERPREFS_FIRMWARE_EDITION;
#else
    return meshtastic_FirmwareEdition_VANILLA;
#endif
}

#ifdef PIO_UNIT_TESTING
inline void resetForTest() {}
#endif
} // namespace eventMode
#else
namespace eventMode
{
bool active();

// Hop limit for packets this node originates, and the cap applied to packets it relays.
uint8_t hopLimit();
uint8_t relayHopLimit();

// USERPREFS_FIRMWARE_EDITION if the build sets one, else the event profile's edition, else VANILLA.
meshtastic_FirmwareEdition firmwareEdition();

#ifdef PIO_UNIT_TESTING
// Forget the boot decision so the next call reads the build and the factory profile again.
void resetForTest();
#endif
} // namespace eventMode
#endif
