#pragma once

#include "MeshService.h"
#include "RadioInterface.h"
#include "TelemetryBatch.h"
#include "TelemetryScheduler.h"
#include "mesh/Channels.h"
#if !MESHTASTIC_EXCLUDE_MQTT && HAS_NETWORKING
#include "mqtt/MQTT.h"
#endif

/// The direct uplink is configured and the broker is reachable
inline bool telemetryMqttUplinkAvailable()
{
#if !MESHTASTIC_EXCLUDE_MQTT && HAS_NETWORKING
    return moduleConfig.mqtt.enabled && moduleConfig.mqtt.telemetry_uplink_enabled && mqtt &&
           mqtt->uplinksOwnPacketsOn(channels.getPrimaryIndex());
#else
    return false;
#endif
}

/// The readings also leave by the node's own MQTT uplink, whether or not the broker is reachable right now.
/// The direct uplink publishes only with uplink on the primary channel and not by proxy (MQTT::publishOwnPacket).
inline bool telemetryMqttUplinkConfigured()
{
#if !MESHTASTIC_EXCLUDE_MQTT && HAS_NETWORKING
    return moduleConfig.mqtt.enabled && moduleConfig.mqtt.telemetry_uplink_enabled &&
           !moduleConfig.mqtt.proxy_to_client_enabled && channels.getByIndex(channels.getPrimaryIndex()).settings.uplink_enabled;
#else
    return false;
#endif
}

/// Batches one direct publish may send: a full store, one reading per batch at worst
#define TELEMETRY_MAX_MQTT_BATCHES_PER_PUBLISH 64

/// Bytes a batch may take so the frame fits on air: header, Data fields, and the AEAD tag of its channel, or the
/// signature Router::perhapsEncode() adds to a broadcast when the policy signs (it skips one that won't fit). The
/// direct MQTT uplink keeps the same limit, so its batches could also go over the mesh.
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

/// Send the readings target has not had as one TelemetryRecordHistory (owns p), marked once taken.
/// @return readings sent, 0 if none
template <typename T>
uint16_t sendTelemetryBatch(TelemetryStore<T> &store, meshtastic_MeshPacket *p, TelemetryPublishChannel target, bool overMesh,
                            uint32_t newestTime)
{
    if (!p)
        return 0;

    const uint16_t maxReadings = overMesh ? TELEMETRY_MAX_READINGS_PER_MESH_PACKET : TELEMETRY_MAX_READINGS_PER_BATCH;
    uint16_t indices[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    uint16_t taken = encodeTelemetryBatch(store, target, maxReadings, p->decoded.payload.bytes, telemetryBatchBudget(p->channel),
                                          size, indices, newestTime);
    // A reading too big to fit next to a signature goes alone and unsigned, or it would hold back every later one
    if (taken == 0)
        taken = encodeTelemetryBatch(store, target, 1, p->decoded.payload.bytes, telemetryBatchBudget(p->channel, false), size,
                                     indices, newestTime);
    if (taken == 0) {
        packetPool.release(p);
        return 0;
    }

    p->decoded.portnum = meshtastic_PortNum_TELEMETRY_HISTORY_APP;
    p->decoded.payload.size = size;
    p->decoded.want_response = false;
    p->to = NODENUM_BROADCAST;
    p->priority = meshtastic_MeshPacket_Priority_RELIABLE;

    if (overMesh) {
        const ErrorCode res = service->sendToMesh(p, RX_SRC_LOCAL, false);
        if (res != ERRNO_OK) {
            LOG_WARN("Telemetry: mesh refused %u buffered readings (%d), keep them for later", (unsigned)taken, res);
            return 0;
        }
        LOG_INFO("Telemetry: send %u buffered readings to mesh, %u bytes", (unsigned)taken, (unsigned)size);
    } else {
#if !MESHTASTIC_EXCLUDE_MQTT && HAS_NETWORKING
        const bool sent = mqtt && mqtt->publishOwnPacket(*p);
#else
        const bool sent = false;
#endif
        packetPool.release(p);
        if (!sent)
            return 0;
        LOG_INFO("Telemetry: publish %u buffered readings to MQTT, %u bytes", (unsigned)taken, (unsigned)size);
    }

    // Over the mesh only the mesh has them: the broker still takes them once it is reachable again
    store.markPublished(indices, taken, overMesh ? TELEMETRY_PUBLISHED_MESH : target);
    return taken;
}

/// Read interval for a batching SENSOR, so one mesh interval's readings fit one packet (and the store; only the store
/// with the direct uplink), judged on the largest of the newest readings; 0 = the configured cadence already fits
template <typename T> uint32_t autofitTelemetryReadMs(TelemetryStore<T> &store, const TelemetryCadence &configured)
{
    if (!configured.batchReadings)
        return 0;
    // With the direct uplink the broker takes any batch, but the store still has to hold the readings in between
    const uint16_t slots = store.capacity();
    const size_t bytes = largestRecentTelemetryRecordBytes(store, TELEMETRY_MAX_READINGS_PER_MESH_PACKET);
    const uint16_t fit = telemetryMqttUplinkConfigured() ? (slots > 1 ? slots - 1 : 0)
                                                         : telemetryReadingsThatFit(bytes, telemetryBatchBudget(), slots);
    const uint32_t readMs = telemetryAutofitReadMs(configured.readMs, configured.meshMs, fit);
    return readMs > configured.readMs ? readMs : 0;
}

/// Send the oldest reading ch has not taken to the mesh alone, as Telemetry, and mark it for the mesh only.
/// @return true if sent
template <typename T, typename Alloc>
bool sendOldestTelemetryToMesh(TelemetryStore<T> &store, TelemetryPublishChannel ch, uint32_t newestTime, Alloc alloc)
{
    TelemetryDating<T> dating(store, newestTime);
    TelemetryReading<T> reading;
    for (uint16_t i = 0; i < store.size(); i++) {
        if (!store.at(i, reading) || (reading.publishedMask & ch))
            continue;
        reading.time = dating.timeOf(i, reading);
        meshtastic_MeshPacket *p = alloc(toTelemetry(reading));
        if (!p)
            return false;
        p->to = NODENUM_BROADCAST;
        p->decoded.want_response = false;
        p->priority = meshtastic_MeshPacket_Priority_RELIABLE;
        if (service->sendToMesh(p, RX_SRC_LOCAL, false) != ERRNO_OK)
            return false;
        const uint16_t one[] = {i};
        store.markPublished(one, 1, TELEMETRY_PUBLISHED_MESH);
        return true;
    }
    return false;
}

/// Publish the readings the broker has not had one by one as Telemetry, oldest first, until one is refused.
/// @return readings published
template <typename T, typename Alloc>
uint16_t publishTelemetryReadings(TelemetryStore<T> &store, uint32_t newestTime, Alloc alloc)
{
#if !MESHTASTIC_EXCLUDE_MQTT && HAS_NETWORKING
    uint16_t sent = 0;
    TelemetryReading<T> reading;
    TelemetryDating<T> dating(store, newestTime);
    for (uint16_t i = 0; i < store.size() && sent < TELEMETRY_MAX_READINGS_PER_BATCH; i++) {
        if (!store.at(i, reading) || (reading.publishedMask & TELEMETRY_PUBLISHED_MQTT))
            continue;
        reading.time = dating.timeOf(i, reading);
        meshtastic_MeshPacket *p = alloc(toTelemetry(reading));
        if (!p)
            break;
        p->to = NODENUM_BROADCAST;
        p->decoded.want_response = false;
        const bool ok = mqtt && mqtt->publishOwnPacket(*p);
        packetPool.release(p);
        if (!ok)
            break;
        store.markPublished(i, TELEMETRY_PUBLISHED_MQTT);
        sent++;
    }
    if (sent)
        LOG_INFO("Telemetry: publish %u readings to MQTT", (unsigned)sent);
    return sent;
#else
    (void)store;
    (void)newestTime;
    (void)alloc;
    return 0;
#endif
}
