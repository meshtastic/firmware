#pragma once
#include "mesh/generated/meshtastic/mesh.pb.h"

#if !MESHTASTIC_EXCLUDE_WEBSERVER
// Store a received TEXT_MESSAGE packet into the embedded-web ring buffer.
// Called from MeshService::sendToPhone(); safe to call from any context.
void webMsgStore(const meshtastic_MeshPacket *p);
#else
inline void webMsgStore(const meshtastic_MeshPacket *) {}
#endif
