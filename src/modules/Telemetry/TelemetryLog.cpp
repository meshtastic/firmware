#include "TelemetryLog.h"
#include "DebugConfiguration.h"
#include <pb.h>
#include <pb_common.h>
#include <stdio.h>
#include <string.h>

#if defined(DEBUG_PORT) && !defined(DEBUG_MUTE)
namespace
{
// Field names from telemetry.proto, each after a byte holding its tag, in one string per metrics type
static const char deviceNames[] = "\x01"
                                  "battery_level\0\x02"
                                  "voltage\0\x03"
                                  "channel_utilization\0\x04"
                                  "air_util_tx\0\x05"
                                  "uptime_seconds\0";
static const char environmentNames[] = "\x01"
                                       "temperature\0\x02"
                                       "relative_humidity\0\x03"
                                       "barometric_pressure\0\x04"
                                       "gas_resistance\0\x05"
                                       "voltage\0\x06"
                                       "current\0\x07"
                                       "iaq\0\x08"
                                       "distance\0\x09"
                                       "lux\0\x0a"
                                       "white_lux\0\x0b"
                                       "ir_lux\0\x0c"
                                       "uv_lux\0\x0d"
                                       "wind_direction\0\x0e"
                                       "wind_speed\0\x0f"
                                       "weight\0\x10"
                                       "wind_gust\0\x11"
                                       "wind_lull\0\x12"
                                       "radiation\0\x13"
                                       "rainfall_1h\0\x14"
                                       "rainfall_24h\0\x15"
                                       "soil_moisture\0\x16"
                                       "soil_temperature\0\x17"
                                       "one_wire_temperature\0\x18"
                                       "adc_voltage_ch0\0\x19"
                                       "adc_voltage_ch1\0\x1a"
                                       "adc_voltage_ch2\0\x1b"
                                       "adc_voltage_ch3\0\x1c"
                                       "adc_voltage_ch4\0\x1d"
                                       "adc_voltage_ch5\0\x1e"
                                       "adc_voltage_ch6\0\x1f"
                                       "adc_voltage_ch7\0\x20"
                                       "one_wire_temperature_ch0\0\x21"
                                       "one_wire_temperature_ch1\0\x22"
                                       "one_wire_temperature_ch2\0\x23"
                                       "one_wire_temperature_ch3\0\x24"
                                       "one_wire_temperature_ch4\0\x25"
                                       "one_wire_temperature_ch5\0\x26"
                                       "one_wire_temperature_ch6\0\x27"
                                       "one_wire_temperature_ch7\0\x28"
                                       "lightning_strike_count_1h\0\x29"
                                       "lightning_distance_km\0";
static const char powerNames[] = "\x01"
                                 "ch1_voltage\0\x02"
                                 "ch1_current\0\x03"
                                 "ch2_voltage\0\x04"
                                 "ch2_current\0\x05"
                                 "ch3_voltage\0\x06"
                                 "ch3_current\0\x07"
                                 "ch4_voltage\0\x08"
                                 "ch4_current\0\x09"
                                 "ch5_voltage\0\x0a"
                                 "ch5_current\0\x0b"
                                 "ch6_voltage\0\x0c"
                                 "ch6_current\0\x0d"
                                 "ch7_voltage\0\x0e"
                                 "ch7_current\0\x0f"
                                 "ch8_voltage\0\x10"
                                 "ch8_current\0";
static const char airQualityNames[] = "\x01"
                                      "pm10_standard\0\x02"
                                      "pm25_standard\0\x03"
                                      "pm100_standard\0\x04"
                                      "pm10_environmental\0\x05"
                                      "pm25_environmental\0\x06"
                                      "pm100_environmental\0\x07"
                                      "particles_03um\0\x08"
                                      "particles_05um\0\x09"
                                      "particles_10um\0\x0a"
                                      "particles_25um\0\x0b"
                                      "particles_50um\0\x0c"
                                      "particles_100um\0\x0d"
                                      "co2\0\x0e"
                                      "co2_temperature\0\x0f"
                                      "co2_humidity\0\x10"
                                      "form_formaldehyde\0\x11"
                                      "form_humidity\0\x12"
                                      "form_temperature\0\x13"
                                      "pm40_standard\0\x14"
                                      "particles_40um\0\x15"
                                      "pm_temperature\0\x16"
                                      "pm_humidity\0\x17"
                                      "pm_voc_idx\0\x18"
                                      "pm_nox_idx\0\x19"
                                      "particles_tps\0\x1a"
                                      "pm_status_flags\0";
static const char healthNames[] = "\x01"
                                  "heart_bpm\0\x02"
                                  "spO2\0\x03"
                                  "temperature\0";

const char *fieldName(const char *names, size_t size, uint32_t tag)
{
    for (const char *p = names; p < names + size - 1; p += strlen(p + 1) + 2)
        if ((uint8_t)*p == tag)
            return p + 1;
    return nullptr;
}
} // namespace
#endif

void logTelemetry(const char *what, const char *from, const meshtastic_Telemetry &t)
{
#if defined(DEBUG_PORT) && !defined(DEBUG_MUTE)
    const pb_msgdesc_t *fields;
    const char *names;
    size_t size;
    switch (t.which_variant) {
    case meshtastic_Telemetry_device_metrics_tag:
        fields = meshtastic_DeviceMetrics_fields, names = deviceNames, size = sizeof(deviceNames);
        break;
    case meshtastic_Telemetry_environment_metrics_tag:
        fields = meshtastic_EnvironmentMetrics_fields, names = environmentNames, size = sizeof(environmentNames);
        break;
    case meshtastic_Telemetry_power_metrics_tag:
        fields = meshtastic_PowerMetrics_fields, names = powerNames, size = sizeof(powerNames);
        break;
    case meshtastic_Telemetry_air_quality_metrics_tag:
        fields = meshtastic_AirQualityMetrics_fields, names = airQualityNames, size = sizeof(airQualityNames);
        break;
    case meshtastic_Telemetry_health_metrics_tag:
        fields = meshtastic_HealthMetrics_fields, names = healthNames, size = sizeof(healthNames);
        break;
    default:
        return;
    }
    pb_field_iter_t it;
    // All metric variants share the union's address
    if (!pb_field_iter_begin_const(&it, fields, &t.variant))
        return;
    char line[320];
    int len = snprintf(line, sizeof(line), from ? "%s from %s:" : "%s:", what, from);
    do {
        const char *name = fieldName(names, size, it.tag);
        char tagName[6];
        if (!name) {
            // A field newer than this table still shows, by its tag number
            snprintf(tagName, sizeof(tagName), "#%u", (unsigned)it.tag);
            name = tagName;
        }
        const bool repeated = PB_HTYPE(it.type) == PB_HTYPE_REPEATED;
        // Optional: its has_ flag; repeated: its count
        const pb_size_t count = repeated ? *(const pb_size_t *)it.pSize : (it.pSize && !*(const bool *)it.pSize) ? 0 : 1;
        for (pb_size_t i = 0; i < count && len < (int)sizeof(line); i++) {
            const void *v = (const uint8_t *)it.pData + i * it.data_size;
            const int room = sizeof(line) - len;
            if (PB_LTYPE(it.type) == PB_LTYPE_FIXED32)
                len += repeated ? snprintf(line + len, room, " %s[%u]=%.2f", name, (unsigned)i, (double)*(const float *)v)
                                : snprintf(line + len, room, " %s=%.2f", name, (double)*(const float *)v);
            else
                len += repeated
                           ? snprintf(line + len, room, " %s[%u]=%lu", name, (unsigned)i, (unsigned long)*(const uint32_t *)v)
                           : snprintf(line + len, room, " %s=%lu", name, (unsigned long)*(const uint32_t *)v);
        }
    } while (pb_field_iter_next(&it));
    LOG_INFO("%s", line);
#else
    (void)what;
    (void)from;
    (void)t;
#endif
}
