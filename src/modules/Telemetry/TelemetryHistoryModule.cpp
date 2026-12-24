#include "TelemetryHistoryModule.h"

#if HAS_TELEMETRY

#include "BaseTelemetryModule.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "Router.h"
#include "TelemetryBatch.h"
#include "meshUtils.h"
#include <memory>
#include <new>

// Infrastructure roles relay batches as received; a SENSOR shows others' readings only on its telemetry screens
bool TelemetryHistoryModule::unpacksBatches()
{
    if (IS_ONE_OF(config.device.role, meshtastic_Config_DeviceConfig_Role_ROUTER, meshtastic_Config_DeviceConfig_Role_ROUTER_LATE,
                  meshtastic_Config_DeviceConfig_Role_REPEATER))
        return false;
    if (config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR) {
        const auto &tc = moduleConfig.telemetry;
        return tc.environment_screen_enabled || tc.air_quality_screen_enabled || tc.power_screen_enabled ||
               tc.health_screen_enabled;
    }
    return true;
}

ProcessMessage TelemetryHistoryModule::handleReceived(const meshtastic_MeshPacket &mp)
{
    if (mp.which_payload_variant != meshtastic_MeshPacket_decoded_tag || mp.decoded.portnum != ourPortNum)
        return handleReceivedProtobuf(mp, nullptr) ? ProcessMessage::STOP : ProcessMessage::CONTINUE;
    if (!unpacksBatches())
        return ProcessMessage::CONTINUE;

    // A decoded batch is over 5 KB: on the stack it overflows the ESP32 loop task, so it lives on the heap while handled
    std::unique_ptr<meshtastic_TelemetryRecordHistory> h(new (std::nothrow) meshtastic_TelemetryRecordHistory());
    if (!h) {
        LOG_WARN("Telemetry history: no memory to decode a batch");
        return ProcessMessage::CONTINUE;
    }
    if (!pb_decode_from_bytes(mp.decoded.payload.bytes, mp.decoded.payload.size, &meshtastic_TelemetryRecordHistory_msg,
                              h.get())) {
        LOG_ERROR("Error decoding proto module");
        return ProcessMessage::STOP;
    }
    LOG_INFO("Received %s from=0x%08x, id=0x%08x, payloadlen=%d", name, mp.from, mp.id, mp.decoded.payload.size);
    return handleReceivedProtobuf(mp, h.get()) ? ProcessMessage::STOP : ProcessMessage::CONTINUE;
}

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
