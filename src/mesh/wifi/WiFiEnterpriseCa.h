#pragma once

#include "configuration.h"
#if HAS_WIFI && defined(ARCH_ESP32) && defined(CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT) && CONFIG_ESP_WIFI_ENTERPRISE_SUPPORT
#include <FS.h>
#include <memory>

namespace wifiEnterprise
{
std::unique_ptr<char[]> loadCa();
} // namespace wifiEnterprise
#endif
