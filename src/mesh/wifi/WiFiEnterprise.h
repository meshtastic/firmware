#pragma once

#include "meshtastic/localonly.pb.h"
#include "security/SecureZero.h"
#include <cstring>
#include <string_view>

namespace wifiEnterprise
{
using Profile = meshtastic_Config_WifiEnterpriseConfig;

inline bool validDomain(std::string_view name)
{
    char previous = '.';
    for (char c : name) {
        const bool alphanumeric = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alphanumeric && !(c == '-' && previous != '.') && !(c == '.' && previous != '-' && previous != '.'))
            return false;
        previous = c;
    }
    return previous != '.' && previous != '-';
}

inline bool valid(const Profile &p)
{
    return p.method >= meshtastic_Config_WifiEnterpriseConfig_Method_PEAP_MSCHAPV2 &&
           p.method <= meshtastic_Config_WifiEnterpriseConfig_Method_TTLS_MSCHAP && p.username[0] && p.password[0] &&
           validDomain(p.domain);
}

inline bool canUpdateNetwork(const meshtastic_LocalConfig &cfg, const char *ssid, const char *psk)
{
    return !cfg.has_wifi_enterprise || (!strcmp(cfg.network.wifi_ssid, ssid) && !*psk);
}

inline Profile publicProfile(const meshtastic_LocalConfig &cfg)
{
    Profile p = cfg.has_wifi_enterprise ? cfg.wifi_enterprise : Profile{};
    meshtastic_security::secure_zero(p.password, sizeof(p.password));
    return p;
}

inline bool prepare(const meshtastic_LocalConfig &cfg, Profile &p)
{
    if (p.method == meshtastic_Config_WifiEnterpriseConfig_Method_DISABLED) {
        meshtastic_security::secure_zero(&p, sizeof(p));
        return true;
    }
    if (!cfg.network.wifi_ssid[0])
        return false;
    if (!p.password[0]) {
        const auto &old = cfg.wifi_enterprise;
        if (!cfg.has_wifi_enterprise || old.method != p.method || strcmp(old.username, p.username) ||
            strcmp(old.identity, p.identity) || strcmp(old.domain, p.domain) || old.use_custom_ca != p.use_custom_ca)
            return false;
        memcpy(p.password, old.password, sizeof(p.password));
    }
    return valid(p);
}

inline void apply(meshtastic_LocalConfig &cfg, const Profile &p)
{
    if (p.method == meshtastic_Config_WifiEnterpriseConfig_Method_DISABLED) {
        // Removing 802.1X must never turn an enabled station into an open network.
        if (cfg.has_wifi_enterprise)
            cfg.network.wifi_enabled = false;
        cfg.has_wifi_enterprise = false;
        meshtastic_security::secure_zero(&cfg.wifi_enterprise, sizeof(cfg.wifi_enterprise));
    } else {
        meshtastic_security::secure_zero(cfg.network.wifi_psk, sizeof(cfg.network.wifi_psk));
        cfg.has_wifi_enterprise = true;
        cfg.wifi_enterprise = p;
    }
}
} // namespace wifiEnterprise
