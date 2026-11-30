#pragma once

#include <cstdint>

/**
 * The age model shared by the store and its callers. A row carries its stamp, its basis and (for a
 * boot stamp) the boot that wrote it; everything that ages a row goes through rowAge() so the bases
 * are never compared raw. The helpers here are pure; the store supplies the clock references.
 */
namespace sfpptime
{

struct RowTime {
    uint32_t stamp = 0;
    uint8_t basis = 0;
    uint32_t boot_id = 0;
    uint32_t margin = 0;
};

struct RowAge {
    uint32_t age = 0;
    uint32_t margin = 0;
    bool has_epoch = false;
    bool has_reference = true; // false when no clock can date the row at all
    uint32_t epoch = 0;
    uint32_t estimate_epoch = 0;
};

// True when the row's age interval sits inside [marginS, windowS]; age is a lower bound.
bool withinWindow(const RowAge &age, uint32_t windowS, uint32_t marginS);

// The configured retention, clamped to the supported 1-72 h range.
uint32_t configuredRetentionS();

} // namespace sfpptime
