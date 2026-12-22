#include "AirQualityBands.h"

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

namespace
{
// Limits in tenths of ug/m3, since IT3 for PM2.5 is 37.5
PmBand pmBand(uint32_t ugm3, const uint16_t (&limitsTenths)[5])
{
    for (uint8_t i = 0; i < 5; i++)
        if ((uint64_t)ugm3 * 10 <= limitsTenths[i])
            return (PmBand)i;
    return PmBand::Extreme;
}
} // namespace

PmBand pm25Band(uint32_t ugm3)
{
    static const uint16_t limits[5] = {150, 250, 375, 500, 750};
    return pmBand(ugm3, limits);
}

PmBand pm100Band(uint32_t ugm3)
{
    static const uint16_t limits[5] = {450, 500, 750, 1000, 1500};
    return pmBand(ugm3, limits);
}

const char *pmBandLabel(PmBand b)
{
    static const char *const labels[] = {"Good", "Fair", "Moderate", "Poor", "Very poor", "Extreme"};
    return labels[(uint8_t)b];
}

uint16_t indexFromFloat(float idx)
{
    if (!(idx > 0.0f)) // also catches NaN
        return 0;
    if (idx >= 65535.0f)
        return 65535;
    return static_cast<uint16_t>(idx);
}

} // namespace airquality
