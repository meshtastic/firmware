#if !MESHTASTIC_EXCLUDE_STATUS

#include "StatusMessageModule.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "ProtobufModule.h"
#include "airtime.h"

StatusMessageModule *statusMessageModule;

int32_t StatusMessageModule::runOnce()
{
    // Taken in one step and before reading the config, so a save from the nRF52 BLE callback mid-run stays pending
    const bool pending = broadcastPending.exchange(false);
    const bool hasStatus = moduleConfig.has_statusmessage && moduleConfig.statusmessage.node_status[0] != '\0';
    if ((hasStatus || pending) && !sendStatus(hasStatus) && pending) {
        // A change (and a clear, which is sent only once) must not wait for the next 12 h broadcast.
        // Already set again: a save made during the send, which keeps its own shorter delay.
        return broadcastPending.exchange(true) ? MESHMODULE_MIN_BROADCAST_DELAY_MS : kSendRetryMs;
    }

    // run() applies our return value, which would undo a mid-run reschedule()'s setIntervalFromNow()
    return broadcastPending ? MESHMODULE_MIN_BROADCAST_DELAY_MS : kBroadcastIntervalMs;
}

bool StatusMessageModule::sendStatus(bool hasStatus)
{
    if (!airTime->isTxAllowedAirUtil())
        return false;
    meshtastic_StatusMessage ourStatus = meshtastic_StatusMessage_init_zero; // empty after a clear
    if (hasStatus)
        strncpy(ourStatus.status, moduleConfig.statusmessage.node_status, sizeof(ourStatus.status));
    ourStatus.status[sizeof(ourStatus.status) - 1] = '\0'; // ensure null termination
    meshtastic_MeshPacket *p = allocDataPacket();
    if (!p)
        return false;
    p->decoded.payload.size = pb_encode_to_bytes(p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes),
                                                 meshtastic_StatusMessage_fields, &ourStatus);
    p->to = NODENUM_BROADCAST;
    p->decoded.want_response = false;
    p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
    p->channel = 0;
    // cc the phone: our own broadcast is the only way a connected client learns of a remote admin change.
    // A refused send (duty cycle, no interface) gives the phone no copy either.
    return service->sendToMesh(p, RX_SRC_LOCAL, true) == ERRNO_OK;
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