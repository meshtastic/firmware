#if __has_include("sqlite3.h")

#include "MeshService.h"
#include "SfppInternal.h"
#include "StoreForwardPlusPlus.h"

ErrorCode StoreForwardPlusPlusModule::sendSfppPacket(meshtastic_MeshPacket *p, RxSource src, bool ccToPhone)
{
    if (portduino_config.sfpp_enum_listen_only) {
        if (p)
            packetPool.release(p);
        return ERRNO_DISABLED;
    }
    if (!txAllowed(false)) {
        if (p)
            packetPool.release(p);
        return ERRNO_DISABLED;
    }
    return service->sendToMesh(p, src, ccToPhone);
}

#endif // has include sqlite3
