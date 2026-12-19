#pragma once

#include "mesh/generated/meshtastic/mesh.pb.h"
#include <stdint.h>

// Event mode is on when the build sets USERPREFS_EVENT_MODE or this image's factory profile has event_mode.
// It is decided once per boot from the image and nothing at runtime can change it, so a user can't turn it off.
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
