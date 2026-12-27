#pragma once
#if HAS_UDP_MULTICAST
#include "concurrency/OSThread.h"
#include "configuration.h"
#include "main.h"
#include "mesh/MeshTransportBase.h"
#include "mesh/NodeDB.h"
#include "mesh/Router.h"
#include "mesh/TransportConfig.h"
#include "mesh/udp/UdpRxQueue.h"

#if HAS_ETHERNET && defined(ARCH_NRF52)
#include "mesh/eth/ethClient.h"
#else
#include <WiFi.h>
#endif

#include <AsyncUDP.h>

#if HAS_ETHERNET && defined(ARCH_ESP32)
#include <ETH.h>
#if HAS_ETHERNET && defined(ETH_SHARED_SPI)
#include "platform/esp32/SharedBusEthernet.h"
#endif
#if HAS_ETHERNET && defined(USE_CH390D)
#include "ESP32_CH390.h"
#endif
#endif // HAS_ETHERNET

#define UDP_MULTICAST_DEFAUL_PORT 4403 // Default port for UDP multicast is same as TCP api server

// The receive callback runs on the UDP task (libuv's thread on meshtasticd, async_udp on ESP32), but the router's
// receive queue and the packet pool belong to the main loop. The callback only queues the datagram; runOnce() decodes it.
#ifdef ARCH_NRF52
static constexpr size_t UDP_RX_SLOTS = 4;
#else
static constexpr size_t UDP_RX_SLOTS = 8;
#endif
static constexpr int32_t UDP_RX_POLL_MS = 20;

class UdpMulticastHandler final : public MeshTransportBase, private concurrency::OSThread
{
  public:
    UdpMulticastHandler() : concurrency::OSThread("UdpMulticast"), isRunning(false) { udpIpAddress = IPAddress(239, 0, 0, 69); }

    bool isEnabled() const override
    {
        return TransportConfig::enables(config.transport, meshtastic_Config_TransportConfig_Transport_TRANSPORT_MULTICAST_UDP);
    }

    void start()
    {
        if (isRunning) {
            LOG_DEBUG("UDP multicast already running");
            return;
        }
        if (udp.listenMulticast(udpIpAddress, UDP_MULTICAST_DEFAUL_PORT, 64)) {
#if defined(ARCH_NRF52) || defined(ARCH_PORTDUINO)
            LOG_DEBUG("UDP Listening on IP: %u.%u.%u.%u:%u", udpIpAddress[0], udpIpAddress[1], udpIpAddress[2], udpIpAddress[3],
                      UDP_MULTICAST_DEFAUL_PORT);
#elif defined(USE_WS5500)
            LOG_DEBUG("UDP Listening on IP: %s", ETH.localIP().toString().c_str());
#elif defined(USE_CH390D)
            LOG_DEBUG("UDP Listening on IP: %s", CH390.localIP().toString().c_str());
#else
            LOG_DEBUG("UDP Listening on IP: %s", WiFi.localIP().toString().c_str());
#endif
            udp.onPacket([this](AsyncUDPPacket packet) { onReceive(packet); });
            isRunning = true;
        } else {
            LOG_DEBUG("Failed to listen on UDP");
        }
    }

    void stop()
    {
        if (!isRunning) {
            return;
        }
        LOG_DEBUG("Stopping UDP multicast");
#if defined(ARCH_ESP32) || defined(ARCH_NRF52)
        udp.close();
#endif
        isRunning = false;
    }

    // On the UDP task: hand the datagram to the main loop.
    void onReceive(AsyncUDPPacket &packet)
    {
        if (!isRunning) {
            return;
        }
        size_t packetLength = packet.length();
#if defined(ARCH_NRF52)
        IPAddress ip = packet.remoteIP();
        LOG_DEBUG("UDP broadcast from: %u.%u.%u.%u, len=%u", ip[0], ip[1], ip[2], ip[3], packetLength);
#elif !defined(ARCH_PORTDUINO)
        // FIXME(PORTDUINO): arduino lacks IPAddress::toString()
        LOG_DEBUG("UDP broadcast from: %s, len=%u", packet.remoteIP().toString().c_str(), packetLength);
#endif
        if (!rxQueue.push(packet.data(), packetLength))
            LOG_WARN("UDP drop: queue full or len %u too long", packetLength);
    }

    int32_t runOnce() override
    {
        static uint8_t datagram[meshtastic_MeshPacket_size];
        rxQueue.drain(datagram, [this](const uint8_t *data, size_t len) { handleDatagram(data, len); });
        return UDP_RX_POLL_MS; // anything left over waits for the next poll
    }

    // On the main loop: decode and hand to the router.
    void handleDatagram(const uint8_t *data, size_t packetLength)
    {
        // Switched off without a reboot, the socket stays open
        if (!isRunning || !isEnabled()) {
            return;
        }
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
        LOG_DEBUG("Decoding MeshPacket from UDP len=%u", packetLength);
        if (!router || !decodeIngress(data, packetLength, mp))
            return;
        UniquePacketPoolPacket p = packetPool.allocUniqueCopy(mp);
        if (!p)
            return;
        router->enqueueReceivedMessage(p.release());
    }

    /** Decodes a UDP datagram into `mp` and applies the shared ingress rules. No RF measurement exists
     * for a UDP arrival, so rx_rssi stays cleared. False means drop. */
    static bool decodeIngress(const uint8_t *data, size_t len, meshtastic_MeshPacket &mp)
    {
        if (!pb_decode_from_bytes(data, len, &meshtastic_MeshPacket_msg, &mp))
            return false;
        if (mp.which_payload_variant != meshtastic_MeshPacket_encrypted_tag)
            return false;
        return sanitizeIngress(mp, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP);
    }

    bool onSend(const meshtastic_MeshPacket *mp) override
    {
        if (!isRunning || !mp || !udp) {
            return false;
        }
#if defined(ARCH_NRF52)
        if (!isEthernetAvailable()) {
            return false;
        }
#elif defined(USE_WS5500)
        if (!ETH.connected()) {
            return false;
        }
#elif defined(USE_CH390D)
        if (!CH390.isConnected()) {
            return false;
        }
#elif !defined(ARCH_PORTDUINO)
        if (WiFi.status() != WL_CONNECTED) {
            return false;
        }
#endif
        if (mp->transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP) {
            LOG_ERROR("Attempt to send UDP sourced packet over UDP");
        }
        LOG_DEBUG("Broadcasting packet over UDP (id=%u)", mp->id);
        const meshtastic_MeshPacket air = stripForTransmit(*mp);
        uint8_t buffer[meshtastic_MeshPacket_size];
        size_t encodedLength = pb_encode_to_bytes(buffer, sizeof(buffer), &meshtastic_MeshPacket_msg, &air);
        return udp.writeTo(buffer, encodedLength, udpIpAddress, UDP_MULTICAST_DEFAUL_PORT);
    }

  private:
    IPAddress udpIpAddress;
    AsyncUDP udp;
    bool isRunning;
    UdpRxQueue<UDP_RX_SLOTS, meshtastic_MeshPacket_size> rxQueue;
};
#endif // HAS_UDP_MULTICAST
