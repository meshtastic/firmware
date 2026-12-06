#pragma once

#include <stdint.h>

// Band tables for the air-quality indices the firmware displays. Pure lookups, no Arduino
// dependency, so they are unit-testable on the native host (test_air_quality_bands).
namespace airquality
{

// BME680-style IAQ: 0 is clean, 0-500. Wording and cuts match Meshtastic-Apple's Iaq enum so a
// node and the phone beside it never print different words for the same number.
enum class IaqBand : uint8_t {
    Excellent,
    Good,
    LightlyPolluted,
    ModeratelyPolluted,
    HeavilyPolluted,
    SeverelyPolluted,
    ExtremelyPolluted
};

IaqBand iaqBand(uint32_t iaq);
const char *iaqBandLabel(IaqBand b);      // "Lightly Polluted"
const char *iaqBandLabelShort(IaqBand b); // "Light", for 128px panels

// Sensirion VOC Index: 1-500, where 100 is this device's own 24h moving average. Relative, not a
// health scale, so there is no absolute "good". Sensirion names no bands and publishes one number,
// an example automation threshold at 150; 300 is ours, to give a single escalation step.
enum class VocBand : uint8_t { Normal, Elevated, High };

VocBand vocBand(uint16_t vocIdx);
const char *vocBandLabel(VocBand b); // nullptr for Normal: the baseline is not annotated

} // namespace airquality
