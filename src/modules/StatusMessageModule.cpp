#if !MESHTASTIC_EXCLUDE_STATUS

#include "StatusMessageModule.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "ProtobufModule.h"

StatusMessageModule *statusMessageModule;

int32_t StatusMessageModule::runOnce()
{
    const bool hasStatus = moduleConfig.has_statusmessage && moduleConfig.statusmessage.node_status[0] != '\0';
    if (hasStatus || broadcastPending) {
        // create and send message with the status message set (empty after a clear)
        meshtastic_StatusMessage ourStatus = meshtastic_StatusMessage_init_zero;
        if (hasStatus)
            strncpy(ourStatus.status, moduleConfig.statusmessage.node_status, sizeof(ourStatus.status));
        ourStatus.status[sizeof(ourStatus.status) - 1] = '\0'; // ensure null termination
        meshtastic_MeshPacket *p = allocDataPacket();
        if (!p)
            return broadcastPending ? MESHMODULE_MIN_BROADCAST_DELAY_MS : 1000 * 12 * 60 * 60;
        broadcastPending = false;
        p->decoded.payload.size = pb_encode_to_bytes(p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes),
                                                     meshtastic_StatusMessage_fields, &ourStatus);
        p->to = NODENUM_BROADCAST;
        p->decoded.want_response = false;
        p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
        p->channel = 0;
        // cc the phone: our own broadcast is the only way a connected client learns of a remote admin change
        service->sendToMesh(p, RX_SRC_LOCAL, true);
    }

    return 1000 * 12 * 60 * 60;
}

void StatusMessageModule::reschedule()
{
    // The delay coalesces quick successive edits into one broadcast
    broadcastPending = true;
    setIntervalFromNow(MESHMODULE_MIN_BROADCAST_DELAY_MS);
}

ProcessMessage StatusMessageModule::handleReceived(const meshtastic_MeshPacket &mp)
{
    if (mp.which_payload_variant == meshtastic_MeshPacket_decoded_tag) {
        meshtastic_StatusMessage incomingMessage = meshtastic_StatusMessage_init_zero;

        if (pb_decode_from_bytes(mp.decoded.payload.bytes, mp.decoded.payload.size, meshtastic_StatusMessage_fields,
                                 &incomingMessage)) {

            LOG_INFO("Received a NodeStatus message %s", incomingMessage.status);

            if (nodeDB)
                nodeDB->setNodeStatus(mp.from, incomingMessage);
        }
    }
    return ProcessMessage::CONTINUE;
}

#endif