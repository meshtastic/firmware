#include "EventMode.h"
#include "FactoryProfile.h"
#include "MeshTypes.h"
#include "configuration.h"
#include <type_traits>

namespace
{
#if USERPREFS_EVENT_MODE && defined(USERPREFS_EVENT_MODE_HOP_LIMIT)
constexpr auto kBuildHopLimitSetting = USERPREFS_EVENT_MODE_HOP_LIMIT;
#else
constexpr auto kBuildHopLimitSetting = HOP_RELIABLE;
#endif
using BuildHopLimitType = typename std::remove_cv<decltype(kBuildHopLimitSetting)>::type;
static_assert(std::is_integral<BuildHopLimitType>::value && !std::is_same<BuildHopLimitType, bool>::value &&
                  kBuildHopLimitSetting >= 0 && kBuildHopLimitSetting <= HOP_MAX,
              "USERPREFS_EVENT_MODE_HOP_LIMIT must be an integer between 0 and 7");

// Without a factory profile EventMode.h folds everything to constants; only the check above stays.
#if !MESHTASTIC_EXCLUDE_FACTORY_PROFILE
struct State {
    bool decided;
    bool active;
    uint8_t hopLimit;
    meshtastic_FirmwareEdition edition;
};
State state = {};

const State &decide()
{
    if (state.decided)
        return state;
    state.decided = true;
    state.hopLimit = static_cast<uint8_t>(kBuildHopLimitSetting);
#if USERPREFS_EVENT_MODE
    state.active = true;
#endif
#ifdef USERPREFS_FIRMWARE_EDITION
    state.edition = USERPREFS_FIRMWARE_EDITION;
#else
    state.edition = meshtastic_FirmwareEdition_VANILLA;
#endif
    meshtastic_FactoryProfile_EventMode profileEvent = meshtastic_FactoryProfile_EventMode_init_zero;
    if (factoryProfileEventMode(profileEvent)) {
        // An event build's own settings win over a profile written into it
        if (!state.active && profileEvent.has_hop_limit)
            state.hopLimit = profileEvent.hop_limit;
        state.active = true;
#ifndef USERPREFS_FIRMWARE_EDITION
        state.edition = profileEvent.edition;
#endif
    }
    return state;
}
#endif
} // namespace

#if !MESHTASTIC_EXCLUDE_FACTORY_PROFILE
namespace eventMode
{
bool active()
{
    return decide().active;
}

uint8_t hopLimit()
{
    return decide().hopLimit;
}

uint8_t relayHopLimit()
{
    const uint8_t limit = hopLimit();
    return limit > 0 ? limit - 1 : 0;
}

meshtastic_FirmwareEdition firmwareEdition()
{
    return decide().edition;
}

#ifdef PIO_UNIT_TESTING
void resetForTest()
{
    state = {};
}
#endif
} // namespace eventMode
#endif
