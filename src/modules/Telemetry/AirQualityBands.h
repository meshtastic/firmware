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

// A received index as a whole number. The value is an unvalidated float off the wire, and
// converting one outside uint16_t's range is undefined, so NaN and negatives give 0 and large
// values stop at 65535.
uint16_t indexFromFloat(float idx);
const char *vocBandLabel(VocBand b); // nullptr for Normal: the baseline is not annotated

// WHO 2021 air quality guideline (AQG) and its interim targets IT4-IT1, 24-hour means in ug/m3. WHO names no bands, so
// the words are the European AQI's. A single reading is compared as is: how the air is now, not a 24-hour exposure.
enum class PmBand : uint8_t { Good, Fair, Moderate, Poor, VeryPoor, Extreme };

PmBand pm25Band(uint32_t ugm3);  // AQG 15, IT4 25, IT3 37.5, IT2 50, IT1 75
PmBand pm100Band(uint32_t ugm3); // AQG 45, IT4 50, IT3 75, IT2 100, IT1 150
const char *pmBandLabel(PmBand b);

} // namespace airquality
