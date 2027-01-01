#pragma once

#include <cstdint>

// The lowest power RadioLib accepts on the PA that will be used. It takes the 2.4 GHz PA above 1000 MHz whatever
// LR11X0_FORCE_HP_PA says, and below that the low-power PA unless the high-power one is forced.
constexpr int8_t lr11x0MinPower(float frequencyMHz, bool forceHighPowerPa)
{
    if (frequencyMHz > 1000.0f)
        return -18;
    return forceHighPowerPa ? -9 : -17;
}
