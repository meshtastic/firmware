#if __has_include("sqlite3.h")

#include "MeshService.h"
#include "SfppInternal.h"
#include "StoreForwardPlusPlus.h"

ErrorCode StoreForwardPlusPlusModule::sendSfppPacket(meshtastic_MeshPacket *p, RxSource src, bool ccToPhone, const char *type)
{
    if ((!sfppmode::transmits(portduino_config.sfpp_mode))) {
        if (p)
            packetPool.release(p);
        return ERRNO_DISABLED;
    }
    if (!txAllowed(false)) {
        LOG_DEBUG("SFPP-GATE refused %s ch=%.1f%% tx=%.1f%%", type, airTime->channelUtilizationPercent(),
                  airTime->utilizationTXPercent());
        if (p)
            packetPool.release(p);
        return ERRNO_DISABLED;
    }
    return service->sendToMesh(p, src, ccToPhone);
}

#endif // has include sqlite3
