#if !MESHTASTIC_EXCLUDE_STATUS

#include "StatusMessageModule.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "ProtobufModule.h"
#include "airtime.h"

StatusMessageModule *statusMessageModule;

long StatusMessageModule::tillRun(unsigned long time)
{
    // The delay coalesces quick successive edits into one broadcast
    if (statusChanged.exchange(false)) {
        broadcastPending = true;
        setIntervalFromNow(MESHMODULE_MIN_BROADCAST_DELAY_MS);
    }
    return OSThread::tillRun(time);
}

int32_t StatusMessageModule::runOnce()
{
    meshtastic_StatusMessage ourStatus = meshtastic_StatusMessage_init_zero; // stays empty when unset or cleared
    if (moduleConfig.has_statusmessage)
        strncpy(ourStatus.status, moduleConfig.statusmessage.node_status, sizeof(ourStatus.status));
    ourStatus.status[sizeof(ourStatus.status) - 1] = '\0'; // ensure null termination

    // A save may have landed mid-copy and left a mix of both texts; tillRun() schedules the new one
    if (statusChanged)
        return kBroadcastIntervalMs;

    if (ourStatus.status[0] != '\0' || broadcastPending) {
        if (!airTime->isTxAllowedAirUtil())
            return kSendRetryMs;
        const ErrorCode res = sendStatus(ourStatus);
        if (res == ERRNO_OK)
            broadcastPending = false;
        // TX is off. MQTT and UDP got their copy before the radio refused, so a retry would send them another:
        // onConfigChanged() sends it once TX may be on
        else if (res == ERRNO_DISABLED)
            broadcastPending = true;
        // A change (and a clear, which is sent only once) must not wait 12 h
        else if (broadcastPending)
            return kSendRetryMs;
    }
    return kBroadcastIntervalMs;
}

ErrorCode StatusMessageModule::sendStatus(const meshtastic_StatusMessage &ourStatus)
{
    meshtastic_MeshPacket *p = allocDataPacket();
    if (!p)
        return ERRNO_UNKNOWN;
    p->decoded.payload.size = pb_encode_to_bytes(p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes),
                                                 meshtastic_StatusMessage_fields, &ourStatus);
    p->to = NODENUM_BROADCAST;
    p->decoded.want_response = false;
    p->priority = meshtastic_MeshPacket_Priority_BACKGROUND;
    p->channel = 0;
    // cc the phone: our own broadcast is the only way a connected client learns of a remote admin change.
    // A refused send (duty cycle, no interface) gives the phone no copy either.
    return service->sendToMesh(p, RX_SRC_LOCAL, true);
}

void StatusMessageModule::reschedule()
{
    statusChanged = true;
    concurrency::mainDelay.interrupt(); // start the delay now, not when the main loop next wakes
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