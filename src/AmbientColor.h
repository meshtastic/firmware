#pragma once

#include <cstdint>

/// One RGB colour for the ambient LEDs, published by whoever decides what they
/// should show.
struct AmbientColor {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
};
