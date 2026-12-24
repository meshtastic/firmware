#include "WiFiEnterpriseEsp32.h"

#if HAS_WIFI && defined(ARCH_ESP32) && defined(CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT) && CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT
#include "DebugConfiguration.h"
#include <esp_eap_client.h>
#include <esp_wifi.h>
#include <limits.h>
#include <string.h>

namespace wifiEnterprise
{

bool stop()
{
    const esp_err_t err = esp_wifi_sta_enterprise_disable();
    if (err != ESP_OK)
        LOG_WARN("Unable to clear enterprise WiFi state: %d", static_cast<int>(err));
    return err == ESP_OK;
}

#if defined(CONFIG_ESP_WIFI_MBEDTLS_TLS_CLIENT) && CONFIG_ESP_WIFI_MBEDTLS_TLS_CLIENT &&                                         \
    defined(CONFIG_MBEDTLS_HAVE_TIME_DATE) && CONFIG_MBEDTLS_HAVE_TIME_DATE
#define WIFI_ENTERPRISE_TLS_READY
static bool validString(const char *value, size_t capacity)
{
    return value && value[0] && strnlen(value, capacity) < capacity;
}

static bool selectMethod(meshtastic_Config_WifiEnterpriseConfig_Method method, esp_eap_method_t &outer,
                         esp_eap_ttls_phase2_types &phase)
{
    outer = ESP_EAP_TYPE_TTLS;
    switch (method) {
    case meshtastic_Config_WifiEnterpriseConfig_Method_PEAP_MSCHAPV2:
        outer = ESP_EAP_TYPE_PEAP;
        return true;
    case meshtastic_Config_WifiEnterpriseConfig_Method_TTLS_MSCHAPV2:
        phase = ESP_EAP_TTLS_PHASE2_MSCHAPV2;
        return true;
    case meshtastic_Config_WifiEnterpriseConfig_Method_TTLS_PAP:
        phase = ESP_EAP_TTLS_PHASE2_PAP;
        return true;
    case meshtastic_Config_WifiEnterpriseConfig_Method_TTLS_CHAP:
        phase = ESP_EAP_TTLS_PHASE2_CHAP;
        return true;
    case meshtastic_Config_WifiEnterpriseConfig_Method_TTLS_MSCHAP:
        phase = ESP_EAP_TTLS_PHASE2_MSCHAP;
        return true;
    default:
        return false;
    }
}

static bool checked(esp_err_t err)
{
    if (err != ESP_OK)
        LOG_WARN("Enterprise WiFi setup failed: %d", static_cast<int>(err));
    return err == ESP_OK;
}
#endif

bool connect(const char *ssid, const meshtastic_Config_WifiEnterpriseConfig &profile, const char *caPem)
{
    if (!stop())
        return false;

#if !defined(WIFI_ENTERPRISE_TLS_READY)
    (void)ssid;
    (void)profile;
    (void)caPem;
    return false;
#else
    wifi_config_t station{};
    esp_eap_method_t outer;
    esp_eap_ttls_phase2_types phase = ESP_EAP_TTLS_PHASE2_MSCHAPV2;
    if (!validString(ssid, sizeof(station.sta.ssid) + 1) || !validString(profile.username, sizeof(profile.username)) ||
        !validString(profile.password, sizeof(profile.password)) || !validString(profile.domain, sizeof(profile.domain)) ||
        strnlen(profile.identity, sizeof(profile.identity)) == sizeof(profile.identity) ||
        profile.use_custom_ca != (caPem != nullptr) || (caPem && (!caPem[0] || strlen(caPem) >= INT_MAX)) ||
        !selectMethod(profile.method, outer, phase))
        return false;

    memcpy(station.sta.ssid, ssid, strlen(ssid));
    station.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    station.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    station.sta.threshold.rssi = -127;
    station.sta.threshold.authmode = WIFI_AUTH_WPA2_ENTERPRISE;
    station.sta.pmf_cfg.capable = true;

    const char *identity = profile.identity[0] ? profile.identity : profile.username;
    const bool configured =
        checked(esp_wifi_set_config(WIFI_IF_STA, &station)) &&
        checked(esp_eap_client_set_identity(reinterpret_cast<const unsigned char *>(identity), strlen(identity))) &&
        checked(
            esp_eap_client_set_username(reinterpret_cast<const unsigned char *>(profile.username), strlen(profile.username))) &&
        checked(
            esp_eap_client_set_password(reinterpret_cast<const unsigned char *>(profile.password), strlen(profile.password))) &&
        checked(esp_eap_client_set_domain_name(profile.domain)) &&
        checked(profile.use_custom_ca
                    ? esp_eap_client_set_ca_cert(reinterpret_cast<const unsigned char *>(caPem), strlen(caPem) + 1)
                    : esp_eap_client_use_default_cert_bundle(true)) &&
        checked(esp_eap_client_set_disable_time_check(false)) && checked(esp_eap_client_set_eap_methods(outer)) &&
        (outer != ESP_EAP_TYPE_TTLS || checked(esp_eap_client_set_ttls_phase2_method(phase))) &&
        checked(esp_wifi_sta_enterprise_enable()) && checked(esp_wifi_connect());
    if (!configured) {
        stop();
        return false;
    }
    return true;
#endif
}
} // namespace wifiEnterprise
#endif
