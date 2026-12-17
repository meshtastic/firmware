#pragma once

#include "MeshService.h"
#include "RadioInterface.h"
#include "TelemetryBatch.h"
#include "TelemetryScheduler.h"
#include "mesh/Channels.h"

/// Bytes a batch may take so the frame fits on air: header, Data fields, and the AEAD tag of its channel, or the
/// signature Router::perhapsEncode() adds to a broadcast when the policy signs (it skips one that won't fit)
inline size_t telemetryBatchBudget(uint8_t channel = 0, bool signatureRoom = true)
{
    constexpr size_t DATA_FIELDS_BYTES = 10; // portnum, payload tag and length, bitfield
    const bool aeadChannel = channels.isAEADEnabled(channel);
    size_t overhead = aeadChannel ? MESHTASTIC_AEAD_OVERHEAD : 0;
#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA)
    if (signatureRoom && !aeadChannel &&
        config.security.packet_signature_policy !=
            meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE)
        overhead = 2 + sizeof(meshtastic_Data_xeddsa_signature_t::bytes); // field tag and length, signature
#endif
    const size_t frame = MAX_LORA_PAYLOAD_LEN - MESHTASTIC_HEADER_LENGTH - DATA_FIELDS_BYTES - overhead;
    return frame < meshtastic_Constants_DATA_PAYLOAD_LEN ? frame : meshtastic_Constants_DATA_PAYLOAD_LEN;
}

/// Send the readings the mesh has not had as one TelemetryRecordHistory (owns p), marked once queued.
/// @return readings sent, 0 if none
template <typename T> uint16_t sendTelemetryBatch(TelemetryStore<T> &store, meshtastic_MeshPacket *p)
{
    if (!p)
        return 0;

    uint16_t indices[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    uint16_t taken = encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, TELEMETRY_MAX_READINGS_PER_MESH_PACKET,
                                          p->decoded.payload.bytes, telemetryBatchBudget(p->channel), size, indices);
    // A reading too big to fit next to a signature goes alone and unsigned, or it would hold back every later one
    if (taken == 0)
        taken = encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 1, p->decoded.payload.bytes,
                                     telemetryBatchBudget(p->channel, false), size, indices);
    if (taken == 0) {
        packetPool.release(p);
        return 0;
    }

    p->decoded.portnum = meshtastic_PortNum_TELEMETRY_HISTORY_APP;
    p->decoded.payload.size = size;
    p->decoded.want_response = false;
    p->to = NODENUM_BROADCAST;
    p->priority = meshtastic_MeshPacket_Priority_RELIABLE;

    const ErrorCode res = service->sendToMesh(p, RX_SRC_LOCAL, false);
    if (res != ERRNO_OK) {
        LOG_WARN("Telemetry: mesh refused %u buffered readings (%d), keep them for later", (unsigned)taken, res);
        return 0;
    }
    LOG_INFO("Telemetry: send %u buffered readings to mesh, %u bytes", (unsigned)taken, (unsigned)size);
    store.markPublished(indices, taken, TELEMETRY_PUBLISHED_MESH);
    return taken;
}

/// Read interval for a batching SENSOR, so one mesh interval's readings fit one packet (and the
/// store), judged on the largest of the newest readings; 0 = the configured cadence already fits or nothing to judge by
template <typename T> uint32_t autofitTelemetryReadMs(TelemetryStore<T> &store, const TelemetryCadence &configured)
{
    if (!configured.batchReadings)
        return 0;
    const size_t bytes = largestRecentTelemetryRecordBytes(store, TELEMETRY_MAX_READINGS_PER_MESH_PACKET);
    const uint16_t fit = telemetryReadingsThatFit(bytes, telemetryBatchBudget(), store.capacity());
    const uint32_t readMs = telemetryAutofitReadMs(configured.readMs, configured.meshMs, fit);
    return readMs > configured.readMs ? readMs : 0;
}
