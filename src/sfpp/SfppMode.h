#pragma once
#include <cstdint>

/**
 * The SF++ mode carried on the released store_forward fields, with no new protobuf field.
 *
 * Off: enabled false. Listen: enabled, not a server. Collect: a server without heartbeat, so it
 * stores and answers manual pulls but does not advertise or serve other nodes. Archive: a server
 * with heartbeat, the full peer. A node without a store clamps Collect and Archive to Listen.
 *
 * The fields have no way to say "server but do not advertise": heartbeat off is read as Collect,
 * the conservative side. Step 6.1 must set heartbeat when is_server is set so an existing server
 * does not read as Collect. The alternative for Tom is to read any is_server as Archive and drop
 * the Collect encoding from these fields.
 */
namespace sfppmode
{

enum class Mode : uint8_t { Off = 0, Listen, Collect, Archive };

inline bool receives(Mode mode)
{
    return mode != Mode::Off;
}
inline bool stores(Mode mode)
{
    return mode == Mode::Collect || mode == Mode::Archive;
}
inline bool transmits(Mode mode)
{
    return mode == Mode::Archive;
}

inline Mode fromConfig(bool enabled, bool isServer, bool heartbeat, bool hasStore)
{
    if (!enabled)
        return Mode::Off;
    if (!isServer || !hasStore)
        return Mode::Listen;
    return heartbeat ? Mode::Archive : Mode::Collect;
}

inline const char *name(Mode mode)
{
    switch (mode) {
    case Mode::Off:
        return "off";
    case Mode::Listen:
        return "listen";
    case Mode::Collect:
        return "collect";
    case Mode::Archive:
        return "archive";
    }
    return "off";
}

} // namespace sfppmode
