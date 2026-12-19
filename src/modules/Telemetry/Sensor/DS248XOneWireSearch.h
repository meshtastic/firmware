#pragma once

#include <stdint.h>

// Adafruit_DS248x keeps one search state for the whole chip, so every new channel or retry must start it cleanly.
template <typename OneWireDriver> bool resetAndSearchOneWire(OneWireDriver &driver, uint8_t *rom)
{
    if (!driver.OneWireSearchReset()) {
        return false;
    }
    return driver.OneWireSearch(rom);
}
