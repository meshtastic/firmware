#pragma once

#include <cstdint>

namespace GpsProfile
{
struct Profile {
    uint8_t ubx;
    uint8_t casic;
    const char *pcas11;
    const char *pmtk886;
    const char *pair080;
};

// Select with -DGPS_PROFILE=BALLOON, for example. Omitting the flag preserves the existing per-receiver setup.
inline constexpr Profile receiverDefaults{0, 3, "$PCAS11,3*1E\r\n", "$PMTK886,1*29\r\n", nullptr};
// The shared L76B path includes L80-R (PMTK886 modes 0-3 only). Keep its existing fitness mode.
inline constexpr Profile STATIONARY{2, 1, "$PCAS11,1*1C\r\n", receiverDefaults.pmtk886, "$PAIR080,4*2A\r\n"};
inline constexpr Profile PEDESTRIAN{3, 2, "$PCAS11,2*1F\r\n", "$PMTK886,1*29\r\n", "$PAIR080,1*2F\r\n"};
inline constexpr Profile VEHICLE{4, 3, "$PCAS11,3*1E\r\n", "$PMTK886,0*28\r\n", "$PAIR080,0*2E\r\n"};
// Use airborne <1g for balloons and <2g for airplanes on u-blox and CASIC. SIM65M reserves PAIR080 modes 2 and 3.
inline constexpr Profile BALLOON{6, 5, "$PCAS11,5*18\r\n", "$PMTK886,3*2B\r\n", nullptr};
inline constexpr Profile AIRPLANE{7, 6, "$PCAS11,6*1B\r\n", "$PMTK886,2*2A\r\n", nullptr};

#ifdef GPS_PROFILE
inline constexpr Profile selected = GpsProfile::GPS_PROFILE;
#else
inline constexpr Profile selected = receiverDefaults;
#endif

// CFG-NAV5 mask bit 0 changes only dynModel. CFG-VALSET writes CFG-NAVSPG-DYNMODEL to RAM and BBR.
inline constexpr uint8_t nav5[36] = {0x01, 0x00, selected.ubx};
inline constexpr uint8_t valset[] = {0x00, 0x03, 0x00, 0x00, 0x21, 0x00, 0x11, 0x20, selected.ubx};
} // namespace GpsProfile
