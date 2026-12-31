#pragma once

#include "configuration.h"

#if HAS_WIFI && defined(ARCH_ESP32) && defined(CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT) && CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT
#include "meshtastic/config.pb.h"

namespace wifiEnterprise
{
bool connect(const char *ssid, const meshtastic_Config_WifiEnterpriseConfig &profile, const char *caPem);
bool stop();
} // namespace wifiEnterprise
#endif
