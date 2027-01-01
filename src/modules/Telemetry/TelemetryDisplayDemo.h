#pragma once

#if defined(ENVIRONMENT_DISPLAY_DEMO) && ENVIRONMENT_DISPLAY_DEMO && HAS_SCREEN
#include "mesh/generated/meshtastic/telemetry.pb.h"

namespace telemetryscreen
{
// Only display-local copies are filled; samples never reach packet storage or sensor alerts.
template <typename T, typename V> static void fillMissing(bool &present, T &value, V sample)
{
    if (!present) {
        present = true;
        value = sample;
    }
}

static void fillDemo(meshtastic_EnvironmentMetrics &m)
{
    fillMissing(m.has_temperature, m.temperature, 21.4f);
    fillMissing(m.has_relative_humidity, m.relative_humidity, 48.0f);
    fillMissing(m.has_barometric_pressure, m.barometric_pressure, 1013.0f);
    fillMissing(m.has_iaq, m.iaq, 175u);
    fillMissing(m.has_voltage, m.voltage, 3.7f);
    fillMissing(m.has_current, m.current, 120.0f);
    fillMissing(m.has_lux, m.lux, 420.0f);
    fillMissing(m.has_white_lux, m.white_lux, 150.0f);
    fillMissing(m.has_weight, m.weight, 12.0f);
    fillMissing(m.has_distance, m.distance, 1234.0f);
    fillMissing(m.has_radiation, m.radiation, 0.15f);
}

static void fillDemo(meshtastic_AirQualityMetrics &m)
{
    fillMissing(m.has_pm10_standard, m.pm10_standard, 8u);
    fillMissing(m.has_pm25_standard, m.pm25_standard, 18u);
    fillMissing(m.has_pm100_standard, m.pm100_standard, 27u);
    fillMissing(m.has_co2, m.co2, 650u);
    fillMissing(m.has_form_formaldehyde, m.form_formaldehyde, 12.0f);
    fillMissing(m.has_pm_voc_idx, m.pm_voc_idx, 175.0f);
    fillMissing(m.has_pm_nox_idx, m.pm_nox_idx, 20.0f);
    if (!m.has_pm_temperature && !m.has_co2_temperature && !m.has_form_temperature)
        fillMissing(m.has_pm_temperature, m.pm_temperature, 19.8f);
    if (!m.has_pm_humidity && !m.has_co2_humidity && !m.has_form_humidity)
        fillMissing(m.has_pm_humidity, m.pm_humidity, 57.0f);
}
} // namespace telemetryscreen
#endif
