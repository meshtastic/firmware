#pragma once
#if HAS_UDP_MULTICAST
#include "concurrency/OSThread.h"
#include "configuration.h"
#include "main.h"
#include "mesh/Router.h"
#include "mesh/udp/UdpRxQueue.h"

#if HAS_ETHERNET && defined(ARCH_NRF52)
#include "mesh/eth/ethClient.h"
#else
#include <WiFi.h>
#endif

#include <AsyncUDP.h>
#ifdef PIO_UNIT_TESTING
#include <optional>
#endif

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

class UdpMulticastHandler final : private concurrency::OSThread
{
  public:
#ifdef PIO_UNIT_TESTING
    using TestWriteHook = bool (*)(const uint8_t *data, size_t len, IPAddress ip, uint16_t port, void *ctx);

    UdpMulticastHandler() : concurrency::OSThread("UdpMulticast"), isRunning(false), testWriteHook(nullptr), testWriteCtx(nullptr)
    {
        udpIpAddress = IPAddress(239, 0, 0, 69);
    }

    void setTestTransportForUnitTest(bool running, TestWriteHook hook, void *ctx = nullptr)
    {
        isRunning = running;
        testWriteHook = hook;
        testWriteCtx = ctx;
    }
#else
    UdpMulticastHandler() : concurrency::OSThread("UdpMulticast"), isRunning(false) { udpIpAddress = IPAddress(239, 0, 0, 69); }
#endif

    void start()
    {
        if (isRunning) {
            LOG_DEBUG("UDP multicast already running");
            return;
        }
        if (getUdp().listenMulticast(udpIpAddress, UDP_MULTICAST_DEFAUL_PORT, 64)) {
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
            getUdp().onPacket([this](AsyncUDPPacket packet) { onReceive(packet); });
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
        getUdp().close();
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
        if (!isRunning) {
            return;
        }
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
        LOG_DEBUG("Decoding MeshPacket from UDP len=%u", packetLength);
        bool isPacketDecoded = pb_decode_from_bytes(data, packetLength, &meshtastic_MeshPacket_msg, &mp);
        if (isPacketDecoded && router && mp.which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
            // Drop packets with spoofed local origin - no legitimate LAN node should send from=0 or our own nodeNum
            if (isFromUs(&mp)) {
                LOG_WARN("UDP packet with spoofed local from=0x%08x, dropping", mp.from);
                return;
            }
            // Same clamp the MQTT ingress applies: an out-of-range hop count is not relayable.
            if (mp.hop_limit > HOP_MAX || mp.hop_start > HOP_MAX) {
                LOG_WARN("UDP packet with invalid hop_limit(%u) or hop_start(%u), dropping", mp.hop_limit, mp.hop_start);
                return;
            }
            mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP;
            // Authentication metadata is local-only; Router re-establishes it after successful PKI decryption.
            mp.pki_encrypted = false;
            mp.public_key.size = 0;
            // The LoRa header does not carry these, so a radio arrival has them at their defaults; a sent
            // MAX priority would outrank the ACK ceiling and evict one of ours from the TX queue.
            mp.tx_after = 0;
            mp.priority = meshtastic_MeshPacket_Priority_UNSET;
            UniquePacketPoolPacket p = packetPool.allocUniqueCopy(mp);
            if (!p)
                return;
            // Unset received SNR/RSSI - no local RF measurement exists for a UDP arrival. rx_rssi
            // has explicit presence, so also clear has_rx_rssi: `mp` may have arrived already
            // carrying a real measurement from whichever node forwarded it onto UDP, and leaving
            // the presence bit set would misrepresent that stale value as "0 dBm over UDP".
            p->rx_snr = 0;
            p->rx_rssi = 0;
            p->has_rx_rssi = false;
            router->enqueueReceivedMessage(p.release());
        }
    }

    static bool shouldSend(const meshtastic_MeshPacket *mp)
    {
        if (!mp) {
            return false;
        }
        if (mp->transport_mechanism == meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP) {
            LOG_DEBUG("Skip sending UDP-sourced packet 0x%08x back over UDP", mp->id);
            return false;
        }
        return true;
    }

    bool onSend(const meshtastic_MeshPacket *mp)
    {
        if (!shouldSend(mp) || !isRunning) {
            return false;
        }
#ifdef PIO_UNIT_TESTING
        const bool useTestWriter = (testWriteHook != nullptr);
#else
        constexpr bool useTestWriter = false;
#endif
        if (!useTestWriter && !isUdpReady()) {
            return false;
        }
#if defined(ARCH_NRF52)
        if (!useTestWriter && !isEthernetAvailable()) {
            return false;
        }
#elif defined(USE_WS5500)
        if (!useTestWriter && !ETH.connected()) {
            return false;
        }
#elif defined(USE_CH390D)
        if (!useTestWriter && !CH390.isConnected()) {
            return false;
        }
#elif !defined(ARCH_PORTDUINO)
        if (!useTestWriter && WiFi.status() != WL_CONNECTED) {
            return false;
        }
#endif
        LOG_DEBUG("Broadcasting packet over UDP (id=%u)", mp->id);
        uint8_t buffer[meshtastic_MeshPacket_size];
        size_t encodedLength = pb_encode_to_bytes(buffer, sizeof(buffer), &meshtastic_MeshPacket_msg, mp);
#ifdef PIO_UNIT_TESTING
        if (testWriteHook) {
            return testWriteHook(buffer, encodedLength, udpIpAddress, UDP_MULTICAST_DEFAUL_PORT, testWriteCtx);
        }
#endif
        return getUdp().writeTo(buffer, encodedLength, udpIpAddress, UDP_MULTICAST_DEFAUL_PORT);
    }

  private:
    IPAddress udpIpAddress;
#ifdef PIO_UNIT_TESTING
    // Portduino's AsyncUDP::~AsyncUDP() joins _ioThread unconditionally; defer construction
    // under unit tests so handlers that never call start() destroy cleanly.
    AsyncUDP &getUdp()
    {
        if (!udp) {
            udp.emplace();
        }
        return *udp;
    }
    bool isUdpReady() { return udp && static_cast<bool>(*udp); }
    std::optional<AsyncUDP> udp;
#else
    AsyncUDP &getUdp() { return udp; }
    bool isUdpReady() { return static_cast<bool>(udp); }
    AsyncUDP udp;
#endif
    bool isRunning;
    UdpRxQueue<UDP_RX_SLOTS, meshtastic_MeshPacket_size> rxQueue;
#ifdef PIO_UNIT_TESTING
    TestWriteHook testWriteHook;
    void *testWriteCtx;
#endif
};
#endif // HAS_UDP_MULTICAST
