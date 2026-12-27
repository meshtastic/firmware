#pragma once

#include "configuration.h"
#include "mesh/generated/meshtastic/config.pb.h"

/** The list in config.transport.enabled, which says which transports this node runs. */
namespace TransportConfig
{
/** Whether `t` is in `cfg.enabled`. */
inline bool enables(const meshtastic_Config_TransportConfig &cfg, meshtastic_Config_TransportConfig_Transport t)
{
    for (pb_size_t i = 0; i < cfg.enabled_count; i++) {
        if (cfg.enabled[i] == t)
            return true;
    }
    return false;
}

/**
 * Rewrite the list with only what this build can run, so a client's duplicates or unsupported entries never fill it.
 * LoRa is always in it: nothing switches the radio off here yet.
 */
inline void rebuild(meshtastic_Config_TransportConfig &cfg, bool udp)
{
    cfg.enabled[0] = meshtastic_Config_TransportConfig_Transport_TRANSPORT_LORA;
    cfg.enabled_count = 1;
#if HAS_UDP_MULTICAST
    if (udp)
        cfg.enabled[cfg.enabled_count++] = meshtastic_Config_TransportConfig_Transport_TRANSPORT_MULTICAST_UDP;
#endif
}
} // namespace TransportConfig
