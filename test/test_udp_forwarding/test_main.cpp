// UdpMulticastHandler::shouldSend and UdpMulticastHandler::onSend in src/mesh/udp/UdpMulticastHandler.h:
// verify UDP-sourced packets are rejected on UDP egress instead of echoing back onto UDP multicast.
//
// Why: when a node receives a packet over UDP multicast and relays it through Router::send(),
// UdpMulticastHandler::onSend() previously logged an error for TRANSPORT_MULTICAST_UDP and fell
// through to udp.writeTo(), echoing every relayed UDP packet back onto the LAN/link.
// Regression guarded: UDP-to-UDP echo loop on relayed multicast packets.

#include "MeshTypes.h" // before TestUtil.h: provides NodeNum etc.
#include "TestUtil.h"
#include <cstring>
#include <unity.h>

#if HAS_UDP_MULTICAST
#include "main.h"
#include "mesh/udp/UdpMulticastHandler.h"

static meshtastic_MeshPacket makePacketWithTransport(meshtastic_MeshPacket_TransportMechanism transport)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = 0x12345678;
    p.to = NODENUM_BROADCAST;
    p.id = 0xAABBCCDD;
    p.transport_mechanism = transport;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.encrypted.size = 4;
    p.encrypted.bytes[0] = 0xDE;
    p.encrypted.bytes[1] = 0xAD;
    p.encrypted.bytes[2] = 0xBE;
    p.encrypted.bytes[3] = 0xEF;
    return p;
}

struct TestUdpCapture
{
    int count = 0;
    IPAddress lastIp;
    uint16_t lastPort = 0;
    size_t lastLen = 0;
    uint8_t lastBuf[meshtastic_MeshPacket_size] = {};
};

static bool captureUdpWrite(const uint8_t *data, size_t len, IPAddress ip, uint16_t port, void *ctx)
{
    auto *cap = static_cast<TestUdpCapture *>(ctx);
    cap->count++;
    cap->lastIp = ip;
    cap->lastPort = port;
    cap->lastLen = len;
    if (data && len <= sizeof(cap->lastBuf)) {
        memcpy(cap->lastBuf, data, len);
    }
    return true;
}

void setUp(void) {}
void tearDown(void) {}

void test_should_send_rejects_null_packet(void)
{
    TEST_ASSERT_FALSE(UdpMulticastHandler::shouldSend(nullptr));
}

void test_should_send_rejects_udp_sourced_packet(void)
{
    meshtastic_MeshPacket p = makePacketWithTransport(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP);
    TEST_ASSERT_FALSE(UdpMulticastHandler::shouldSend(&p));
}

void test_should_send_allows_lora_packet(void)
{
    meshtastic_MeshPacket p = makePacketWithTransport(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_TRUE(UdpMulticastHandler::shouldSend(&p));
}

void test_should_send_allows_internal_packet(void)
{
    meshtastic_MeshPacket p = makePacketWithTransport(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_INTERNAL);
    TEST_ASSERT_TRUE(UdpMulticastHandler::shouldSend(&p));
}

void test_should_send_allows_mqtt_packet(void)
{
    meshtastic_MeshPacket p = makePacketWithTransport(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT);
    TEST_ASSERT_TRUE(UdpMulticastHandler::shouldSend(&p));
}

void test_on_send_rejects_udp_sourced_packet(void)
{
    UdpMulticastHandler handler;
    TestUdpCapture cap;
    handler.setTestTransportForUnitTest(true, captureUdpWrite, &cap);
    meshtastic_MeshPacket p = makePacketWithTransport(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP);

    TEST_ASSERT_FALSE(handler.onSend(&p));
    TEST_ASSERT_EQUAL_INT(0, cap.count);
}

void test_on_send_writes_lora_sourced_packet(void)
{
    UdpMulticastHandler handler;
    TestUdpCapture cap;
    handler.setTestTransportForUnitTest(true, captureUdpWrite, &cap);
    meshtastic_MeshPacket p = makePacketWithTransport(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);

    TEST_ASSERT_TRUE(handler.onSend(&p));
    TEST_ASSERT_EQUAL_INT(1, cap.count);
    TEST_ASSERT_EQUAL_UINT16(UDP_MULTICAST_DEFAUL_PORT, cap.lastPort);
    TEST_ASSERT_EQUAL_UINT8(239, cap.lastIp[0]);
    TEST_ASSERT_EQUAL_UINT8(0, cap.lastIp[1]);
    TEST_ASSERT_EQUAL_UINT8(0, cap.lastIp[2]);
    TEST_ASSERT_EQUAL_UINT8(69, cap.lastIp[3]);

    meshtastic_MeshPacket decoded = meshtastic_MeshPacket_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(cap.lastBuf, cap.lastLen, &meshtastic_MeshPacket_msg, &decoded));
    TEST_ASSERT_EQUAL_UINT32(p.id, decoded.id);
    TEST_ASSERT_EQUAL_UINT32(p.from, decoded.from);
}

void test_on_send_rejects_when_stopped(void)
{
    UdpMulticastHandler handler;
    TestUdpCapture cap;
    handler.setTestTransportForUnitTest(false, captureUdpWrite, &cap);
    meshtastic_MeshPacket p = makePacketWithTransport(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);

    TEST_ASSERT_FALSE(handler.onSend(&p));
    TEST_ASSERT_EQUAL_INT(0, cap.count);
}
#else
void setUp(void) {}
void tearDown(void) {}

void test_udp_multicast_disabled_skipped(void)
{
    TEST_IGNORE_MESSAGE("HAS_UDP_MULTICAST disabled in this build");
}
#endif

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();

#if HAS_UDP_MULTICAST
    RUN_TEST(test_should_send_rejects_null_packet);
    RUN_TEST(test_should_send_rejects_udp_sourced_packet);
    RUN_TEST(test_should_send_allows_lora_packet);
    RUN_TEST(test_should_send_allows_internal_packet);
    RUN_TEST(test_should_send_allows_mqtt_packet);
    RUN_TEST(test_on_send_rejects_udp_sourced_packet);
    RUN_TEST(test_on_send_writes_lora_sourced_packet);
    RUN_TEST(test_on_send_rejects_when_stopped);
#else
    RUN_TEST(test_udp_multicast_disabled_skipped);
#endif

    exit(UNITY_END());
}

void loop() {}
