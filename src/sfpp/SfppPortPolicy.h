#pragma once

#include "mesh/generated/meshtastic/mesh.pb.h"

#include <cstdint>

/**
 * The one SF++ port rule: the node uses its own port, steals the text-compressed port, or is aware
 * of both. The host builds this from its config; nothing here reads config.
 */
namespace sfppport
{

enum class SfppPortMode : uint8_t { Own, Steal, Aware };

struct SfppPortPolicy {
    SfppPortMode mode = SfppPortMode::Own;

    // Own and Aware send on SF++'s own port; Steal sends on the text-compressed port.
    meshtastic_PortNum sendPort() const
    {
        return mode == SfppPortMode::Steal ? meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP
                                           : meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
    }

    // Own accepts only its own port, Steal only the stolen one, Aware both.
    bool accepts(meshtastic_PortNum portnum) const
    {
        switch (mode) {
        case SfppPortMode::Steal:
            return portnum == meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP;
        case SfppPortMode::Aware:
            return portnum == meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP ||
                   portnum == meshtastic_PortNum_TEXT_MESSAGE_COMPRESSED_APP;
        case SfppPortMode::Own:
        default:
            return portnum == meshtastic_PortNum_STORE_FORWARD_PLUSPLUS_APP;
        }
    }

    // Text rides SF++ when its port is stolen or shared, so the PKC exclusion applies.
    bool stealsText() const { return mode == SfppPortMode::Steal || mode == SfppPortMode::Aware; }
};

} // namespace sfppport
