#pragma once

#include <cstdint>

// The least power in dBm that RadioLib sets correctly on the output the board uses: RFO, or PA_BOOST.
constexpr int8_t rf95MinPower(bool rfo)
{
    return rfo ? -3 : 2; // RadioLib also takes -4 on RFO, but encodes it as +15 dBm
}
