#include "TelemetryHistoryModule.h"

#if HAS_TELEMETRY

#include "BaseTelemetryModule.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "Router.h"
#include "TelemetryBatch.h"

bool TelemetryHistoryModule::handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_TelemetryRecordHistory *h)
{
    meshtastic_Telemetry t;
    if (!h || isFromUs(&mp) || !telemetryFromNewestRecord(*h, mp.rx_time, t))
        return false;

    nodeDB->updateTelemetry(getFrom(&mp), t, RX_SRC_RADIO);

    // The batch still goes to the phone too; this copy is for clients that ignore it
    meshtastic_MeshPacket *p = packetPool.allocCopy(mp);
    if (!p)
        return false;
    p->id = generatePacketId();
    p->decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
    p->decoded.payload.size =
        pb_encode_to_bytes(p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes), &meshtastic_Telemetry_msg, &t);
    // The sender signed the batch, not this payload
    p->decoded.xeddsa_signature.size = 0;
    p->xeddsa_signed = false;
    if (p->decoded.payload.size == 0) {
        packetPool.release(p);
        return false;
    }
    LOG_DEBUG("Telemetry history from 0x%08x: newest of %u readings to the screens and the phone", getFrom(&mp),
              (unsigned)h->readings_count);
    BaseTelemetryModule::deliverBatchedReading(*p, t);
    service->sendToPhone(p);
    return false;
}

#endif
