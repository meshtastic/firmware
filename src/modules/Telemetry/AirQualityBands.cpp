#include "AirQualityBands.h"

#include <cmath>
#include <cstddef>

namespace airquality
{

IaqBand iaqBand(uint32_t iaq)
{
    if (iaq <= 50)
        return IaqBand::Excellent;
    if (iaq <= 100)
        return IaqBand::Good;
    if (iaq <= 150)
        return IaqBand::LightlyPolluted;
    if (iaq <= 200)
        return IaqBand::ModeratelyPolluted;
    if (iaq <= 250)
        return IaqBand::HeavilyPolluted;
    if (iaq <= 350)
        return IaqBand::SeverelyPolluted;
    return IaqBand::ExtremelyPolluted;
}

const char *iaqBandLabel(IaqBand b)
{
    switch (b) {
    case IaqBand::Excellent:
        return "Excellent";
    case IaqBand::Good:
        return "Good";
    case IaqBand::LightlyPolluted:
        return "Lightly Polluted";
    case IaqBand::ModeratelyPolluted:
        return "Moderately Polluted";
    case IaqBand::HeavilyPolluted:
        return "Heavily Polluted";
    case IaqBand::SeverelyPolluted:
        return "Severely Polluted";
    default:
        return "Extremely Polluted";
    }
}

const char *iaqBandLabelShort(IaqBand b)
{
    switch (b) {
    case IaqBand::Excellent:
        return "Excellent";
    case IaqBand::Good:
        return "Good";
    case IaqBand::LightlyPolluted:
        return "Light";
    case IaqBand::ModeratelyPolluted:
        return "Moderate";
    case IaqBand::HeavilyPolluted:
        return "Heavy";
    case IaqBand::SeverelyPolluted:
        return "Severe";
    default:
        return "Extreme";
    }
}

VocBand vocBand(uint16_t vocIdx)
{
    if (vocIdx <= 150)
        return VocBand::Normal;
    if (vocIdx <= 300)
        return VocBand::Elevated;
    return VocBand::High;
}

const char *vocBandLabel(VocBand b)
{
    switch (b) {
    case VocBand::Elevated:
        return "Elevated";
    case VocBand::High:
        return "High";
    default:
        return nullptr;
    }
}

uint16_t indexFromFloat(float idx)
{
    if (!(idx > 0.0f)) // also catches NaN
        return 0;
    if (idx >= 65535.0f)
        return 65535;
    return static_cast<uint16_t>(idx);
}

namespace
{

struct AqiBreakpoint {
    float cLo, cHi;
    int16_t iLo, iHi;
};

// EPA March 2024 revision. Keep these in step with Meshtastic-Apple's EPAAirQuality.swift.
const AqiBreakpoint kPm25[] = {
    {0.0f, 9.0f, 0, 50},       {9.1f, 35.4f, 51, 100},     {35.5f, 55.4f, 101, 150},
    {55.5f, 125.4f, 151, 200}, {125.5f, 225.4f, 201, 300}, {225.5f, 325.4f, 301, 500},
};

const AqiBreakpoint kPm100[] = {
    {0.0f, 54.0f, 0, 50},       {55.0f, 154.0f, 51, 100},   {155.0f, 254.0f, 101, 150},
    {255.0f, 354.0f, 151, 200}, {355.0f, 424.0f, 201, 300}, {425.0f, 604.0f, 301, 500},
};

int16_t interpolate(float c, const AqiBreakpoint *table, size_t n)
{
    if (c > table[n - 1].cHi)
        return 500; // off the top of the published table
    for (size_t i = 0; i < n; i++) {
        const AqiBreakpoint &b = table[i];
        if (c <= b.cHi) {
            const float span = b.cHi - b.cLo;
            if (span <= 0.0f)
                return b.iLo;
            const float frac = (c - b.cLo) / span;
            return static_cast<int16_t>(lroundf(b.iLo + frac * (b.iHi - b.iLo)));
        }
    }
    return 500;
}

} // namespace

int16_t aqiFromPm25(float ugm3)
{
    if (std::isnan(ugm3) || ugm3 < 0.0f)
        return kAqiUnavailable;
    // EPA truncates PM2.5 to one decimal before the lookup, which also closes the gap the
    // table leaves between one band's top (9.0) and the next band's bottom (9.1).
    const float c = std::floor(ugm3 * 10.0f) / 10.0f;
    return interpolate(c, kPm25, sizeof(kPm25) / sizeof(kPm25[0]));
}

int16_t aqiFromPm100(float ugm3)
{
    if (std::isnan(ugm3) || ugm3 < 0.0f)
        return kAqiUnavailable;
    const float c = std::floor(ugm3); // PM10 truncates to a whole number
    return interpolate(c, kPm100, sizeof(kPm100) / sizeof(kPm100[0]));
}

int16_t aqiWorst(int16_t a, int16_t b)
{
    if (a == kAqiUnavailable)
        return b;
    if (b == kAqiUnavailable)
        return a;
    return a > b ? a : b;
}

AqiBand aqiBand(int16_t aqi)
{
    if (aqi <= 50)
        return AqiBand::Good;
    if (aqi <= 100)
        return AqiBand::Moderate;
    if (aqi <= 150)
        return AqiBand::UnhealthySensitive;
    if (aqi <= 200)
        return AqiBand::Unhealthy;
    if (aqi <= 300)
        return AqiBand::VeryUnhealthy;
    return AqiBand::Hazardous;
}

const char *aqiBandLabel(AqiBand b)
{
    switch (b) {
    case AqiBand::Good:
        return "Good";
    case AqiBand::Moderate:
        return "Moderate";
    case AqiBand::UnhealthySensitive:
        return "Unhealthy for Sensitive Groups";
    case AqiBand::Unhealthy:
        return "Unhealthy";
    case AqiBand::VeryUnhealthy:
        return "Very Unhealthy";
    default:
        return "Hazardous";
    }
}

const char *aqiBandLabelShort(AqiBand b)
{
    switch (b) {
    case AqiBand::Good:
        return "Good";
    case AqiBand::Moderate:
        return "Moderate";
    case AqiBand::UnhealthySensitive:
        return "Sensitive";
    case AqiBand::Unhealthy:
        return "Unhealthy";
    case AqiBand::VeryUnhealthy:
        return "Very Bad";
    default:
        return "Hazardous";
    }
}

} // namespace airquality
