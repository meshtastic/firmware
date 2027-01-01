// Receive-path LoRa -> UDP forwarding and next_hop clearing on UDP egress:
//   - UdpMulticastHandler::prepareForTransmit() in src/mesh/udp/UdpMulticastHandler.h
//   - Router::sendToUdp(), Router::dispatchReceived(), Router::perhapsHandleReceived(), and
//     Router::perhapsForwardOpaqueToUdp() in src/mesh/Router.cpp
//
// Why: LoRa packets that never enter Router::send() (hop_limit == 0, isToUs, next_hop for another
// node, CLIENT_MUTE, or opaque PKI DMs to LAN/Docker nodes) were never forwarded to UDP, while
// relayed packets stamped with a local RF next_hop caused remote UDP gateways/nodes to drop them.
// Regressions guarded:
//   - Relayed LoRa packets emitting twice to UDP (once in Router::send(), once on receive fallback).
//   - Opaque LoRa packets duplicated on UDP across multiple RF relays.
//   - Inbound TRANSPORT_MULTICAST_UDP frames re-forwarded to UDP by the receive-path fallback.
//   - prepareForTransmit() mutating the caller's LoRa TX packet next_hop.

#include "MeshTypes.h" // BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#if ARCH_PORTDUINO && HAS_UDP_MULTICAST && !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA)

#include "main.h"
#include "mesh/udp/UdpMulticastHandler.h"
#include "support/AuthPipelineHarness.h"
#include <vector>

class UdpCaptureRouter : public AuthPipelineRouter
{
  public:
    bool acceptUdp = true;
    std::vector<meshtastic_MeshPacket> udpSent;

    void clearUdpState()
    {
        acceptUdp = true;
        udpSent.clear();
        clearOpaqueUdpSeen();
    }

  protected:
    bool sendToUdp(const meshtastic_MeshPacket *p) override
    {
        if (!acceptUdp)
            return false;
        if (p)
            udpSent.push_back(*p);
        return true;
    }
};

static UdpCaptureRouter *udpRouter = nullptr;

// Unique packet IDs across tests because PacketHistory outlives each test case.
static constexpr PacketId ZERO_HOP_ID = 0x2F000001;
static constexpr PacketId RELAYED_ID = 0x2F000002;
static constexpr PacketId MUTE_DECODED_ID = 0x2F000003;
static constexpr PacketId MUTE_OPAQUE_ID = 0x2F000004;
static constexpr PacketId OPAQUE_DUP_ID = 0x2F000005;
static constexpr PacketId OPAQUE_RELAY_DUP_ID = 0x2F000006;
static constexpr PacketId TO_US_DM_ID = 0x2F000007;
static constexpr PacketId UDP_ZERO_HOP_ID = 0x2F000008;
static constexpr PacketId UDP_OPAQUE_ID = 0x2F000009;
static constexpr PacketId OPAQUE_RETRY_ID = 0x2F00000A;
static constexpr PacketId OPAQUE_ZERO_THEN_RELAY_ID = 0x2F00000B;
static constexpr PacketId OPAQUE_ZERO_THEN_ONE_HOP_ID = 0x2F00000C;

void setUp(void)
{
    pipelineHarnessSetUp();
    udpRouter->clearUdpState();
}

void tearDown(void)
{
    pipelineHarnessTearDown();
}

static meshtastic_MeshPacket makeLoraBroadcast(NodeNum from, PacketId id, uint8_t hopLimit, uint8_t hopStart, uint8_t relay)
{
    meshtastic_MeshPacket p = makeDecoded(from, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    p.id = id;
    p.hop_limit = hopLimit;
    p.hop_start = hopStart;
    p.relay_node = relay;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    return channelEncode(p);
}

void test_prepare_for_transmit_clears_next_hop_and_keeps_source_intact(void)
{
    meshtastic_MeshPacket src = meshtastic_MeshPacket_init_zero;
    src.from = REMOTE_NODE;
    src.to = 0x22222222;
    src.id = 0x11223344;
    src.next_hop = 0x7A;

    const meshtastic_MeshPacket wire = UdpMulticastHandler::prepareForTransmit(src);

    TEST_ASSERT_EQUAL_UINT8(NO_NEXT_HOP_PREFERENCE, wire.next_hop);
    TEST_ASSERT_EQUAL_UINT8(0x7A, src.next_hop);
}

void test_lora_zero_hop_decoded_packet_forwarded_to_udp_once(void)
{
    runPipelineIngress(makeLoraBroadcast(REMOTE_NODE, ZERO_HOP_ID, 0, 2, 0x42));

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineRadio->sendCalls, "0-hop packet must not be aired on LoRa");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, udpRouter->udpSent.size(), "0-hop LoRa RX must forward to UDP once");
    TEST_ASSERT_EQUAL_UINT32(ZERO_HOP_ID, udpRouter->udpSent[0].id);
    TEST_ASSERT_EQUAL_UINT8(0, udpRouter->udpSent[0].hop_limit);
    TEST_ASSERT_EQUAL_UINT8(0x42, udpRouter->udpSent[0].relay_node);
}

void test_lora_relayed_packet_forwarded_to_udp_exactly_once(void)
{
    runPipelineIngress(makeLoraBroadcast(REMOTE_NODE, RELAYED_ID, 3, 3, 0x42));

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRadio->sendCalls, "relayed LoRa broadcast must queue once on LoRa");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, udpRouter->udpSent.size(), "relayed LoRa broadcast must emit once to UDP, not twice");
    TEST_ASSERT_EQUAL_UINT32(RELAYED_ID, udpRouter->udpSent[0].id);
    TEST_ASSERT_EQUAL_UINT8(2, udpRouter->udpSent[0].hop_limit);
}

void test_client_mute_forwards_lora_decoded_and_opaque_to_udp_without_lora_tx(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT_MUTE;

    runPipelineIngress(makeLoraBroadcast(REMOTE_NODE, MUTE_DECODED_ID, 2, 3, 0x42));

    const RelayIdentity alice = makeIdentity(ADMIN_NODE);
    const RelayIdentity bob = makeIdentity(TARGET_NODE);
    meshtastic_MeshPacket opaque = makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, MUTE_OPAQUE_ID);
    opaque.hop_limit = 2;
    opaque.hop_start = 3;
    opaque.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(opaque);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineRadio->sendCalls, "CLIENT_MUTE must not transmit on LoRa");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, udpRouter->udpSent.size(),
                                     "CLIENT_MUTE must still forward both decoded and opaque LoRa RX to UDP");
    TEST_ASSERT_EQUAL_UINT32(MUTE_DECODED_ID, udpRouter->udpSent[0].id);
    TEST_ASSERT_EQUAL_UINT32(MUTE_OPAQUE_ID, udpRouter->udpSent[1].id);
}

void test_opaque_lora_duplicate_forwarded_to_udp_only_once(void)
{
    const RelayIdentity alice = makeIdentity(ADMIN_NODE);
    const RelayIdentity bob = makeIdentity(TARGET_NODE);

    // 0-hop opaque duplicates (never relayed on LoRa): only the first arrival reaches UDP.
    meshtastic_MeshPacket p0 = makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, OPAQUE_DUP_ID);
    p0.hop_limit = 0;
    p0.hop_start = 2;
    p0.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(p0);
    runPipelineIngress(p0);

    // Relayable opaque duplicates: relayed once on LoRa -> emitted once in Router::send(),
    // and the second LoRa arrival (ignored by relayOpaquePacket) must not emit a duplicate via fallback.
    meshtastic_MeshPacket p2 = makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, OPAQUE_RELAY_DUP_ID);
    p2.hop_limit = 2;
    p2.hop_start = 3;
    p2.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(p2);
    runPipelineIngress(p2);

    TEST_ASSERT_EQUAL_UINT32(1, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(2, udpRouter->udpSent.size());
    TEST_ASSERT_EQUAL_UINT32(OPAQUE_DUP_ID, udpRouter->udpSent[0].id);
    TEST_ASSERT_EQUAL_UINT32(OPAQUE_RELAY_DUP_ID, udpRouter->udpSent[1].id);
}

void test_lora_packet_to_us_with_ack_still_forwards_original_to_udp(void)
{
    pipelineRouting->deliverAcks = true;

    const RelayIdentity us = installOurIdentity();
    const RelayIdentity sender = makeIdentity(REMOTE_NODE);
    useDHKey(us.priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, sender.pub);

    meshtastic_MeshPacket p = makePkiUnicastBetween(sender, us, meshtastic_PortNum_TEXT_MESSAGE_APP, TO_US_DM_ID, true);
    p.hop_limit = 2;
    p.hop_start = 2;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(p);

    // ACK goes out through Router::send() (emitting ACK to UDP), and original DM still forwards via RX tap.
    TEST_ASSERT_EQUAL_UINT32(2, udpRouter->udpSent.size());
    TEST_ASSERT_EQUAL_UINT32(LOCAL_NODE, udpRouter->udpSent[0].from);
    TEST_ASSERT_EQUAL_UINT32(TO_US_DM_ID, udpRouter->udpSent[1].id);
    TEST_ASSERT_EQUAL_UINT32(REMOTE_NODE, udpRouter->udpSent[1].from);
}

void test_opaque_udp_failed_send_retries_after_reconnect(void)
{
    const RelayIdentity alice = makeIdentity(ADMIN_NODE);
    const RelayIdentity bob = makeIdentity(TARGET_NODE);

    meshtastic_MeshPacket p = makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, OPAQUE_RETRY_ID);
    p.hop_limit = 0;
    p.hop_start = 2;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;

    udpRouter->acceptUdp = false;
    runPipelineIngress(p);
    TEST_ASSERT_EQUAL_UINT32(0, udpRouter->udpSent.size());

    udpRouter->acceptUdp = true;
    runPipelineIngress(p);
    TEST_ASSERT_EQUAL_UINT32(1, udpRouter->udpSent.size());
    TEST_ASSERT_EQUAL_UINT32(OPAQUE_RETRY_ID, udpRouter->udpSent[0].id);

    runPipelineIngress(p);
    TEST_ASSERT_EQUAL_UINT32(1, udpRouter->udpSent.size());
}

void test_opaque_zero_hop_then_relayed_copy_upgrades_udp_once(void)
{
    const RelayIdentity alice = makeIdentity(ADMIN_NODE);
    const RelayIdentity bob = makeIdentity(TARGET_NODE);

    meshtastic_MeshPacket pZero =
        makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, OPAQUE_ZERO_THEN_RELAY_ID);
    pZero.hop_limit = 0;
    pZero.hop_start = 2;
    pZero.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(pZero);

    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(1, udpRouter->udpSent.size());
    TEST_ASSERT_EQUAL_UINT8(0, udpRouter->udpSent[0].hop_limit);

    meshtastic_MeshPacket pRelay =
        makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, OPAQUE_ZERO_THEN_RELAY_ID);
    pRelay.hop_limit = 2;
    pRelay.hop_start = 2;
    pRelay.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(pRelay);

    TEST_ASSERT_EQUAL_UINT32(1, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(2, udpRouter->udpSent.size());
    TEST_ASSERT_EQUAL_UINT32(OPAQUE_ZERO_THEN_RELAY_ID, udpRouter->udpSent[1].id);
    TEST_ASSERT_EQUAL_UINT8(1, udpRouter->udpSent[1].hop_limit);

    // Further originator retries are suppressed once a relayable copy has been sent to UDP.
    runPipelineIngress(pRelay);
    TEST_ASSERT_EQUAL_UINT32(2, udpRouter->udpSent.size());
}

void test_opaque_zero_hop_then_one_hop_relay_does_not_reemit_zero_hop_udp(void)
{
    const RelayIdentity alice = makeIdentity(ADMIN_NODE);
    const RelayIdentity bob = makeIdentity(TARGET_NODE);

    meshtastic_MeshPacket pZero =
        makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, OPAQUE_ZERO_THEN_ONE_HOP_ID);
    pZero.hop_limit = 0;
    pZero.hop_start = 2;
    pZero.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(pZero);

    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(1, udpRouter->udpSent.size());

    // Decremented to hop_limit=0 before Router::send(), so it still cannot be relayed by UDP peers.
    meshtastic_MeshPacket pOne =
        makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, OPAQUE_ZERO_THEN_ONE_HOP_ID);
    pOne.hop_limit = 1;
    pOne.hop_start = 2;
    pOne.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(pOne);

    TEST_ASSERT_EQUAL_UINT32(1, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(1, udpRouter->udpSent.size());
}

void test_udp_sourced_zero_hop_and_opaque_not_forwarded_by_rx_tap(void)
{
    meshtastic_MeshPacket pZero = makeLoraBroadcast(REMOTE_NODE, UDP_ZERO_HOP_ID, 0, 2, 0x42);
    pZero.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP;
    runPipelineIngress(pZero);

    const RelayIdentity alice = makeIdentity(ADMIN_NODE);
    const RelayIdentity bob = makeIdentity(TARGET_NODE);
    meshtastic_MeshPacket pOpaque = makePkiUnicastBetween(alice, bob, meshtastic_PortNum_TEXT_MESSAGE_APP, UDP_OPAQUE_ID);
    pOpaque.hop_limit = 0;
    pOpaque.hop_start = 2;
    pOpaque.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP;
    runPipelineIngress(pOpaque);

    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(0, udpRouter->udpSent.size());
}

void setup()
{
    pipelineHarnessCreate();
    delete pipelineRouter;
    udpRouter = new UdpCaptureRouter();
    auto radioOwner = std::make_unique<AuthPipelineRadio>();
    pipelineRadio = radioOwner.get();
    udpRouter->addInterface(std::move(radioOwner));
    pipelineRouter = udpRouter;
    router = udpRouter;

    UNITY_BEGIN();
    RUN_TEST(test_prepare_for_transmit_clears_next_hop_and_keeps_source_intact);
    RUN_TEST(test_lora_zero_hop_decoded_packet_forwarded_to_udp_once);
    RUN_TEST(test_lora_relayed_packet_forwarded_to_udp_exactly_once);
    RUN_TEST(test_client_mute_forwards_lora_decoded_and_opaque_to_udp_without_lora_tx);
    RUN_TEST(test_opaque_lora_duplicate_forwarded_to_udp_only_once);
    RUN_TEST(test_lora_packet_to_us_with_ack_still_forwards_original_to_udp);
    RUN_TEST(test_opaque_udp_failed_send_retries_after_reconnect);
    RUN_TEST(test_opaque_zero_hop_then_relayed_copy_upgrades_udp_once);
    RUN_TEST(test_opaque_zero_hop_then_one_hop_relay_does_not_reemit_zero_hop_udp);
    RUN_TEST(test_udp_sourced_zero_hop_and_opaque_not_forwarded_by_rx_tap);
    const int result = UNITY_END();
    pipelineHarnessDestroy();
    exit(result);
}

void loop() {}

#else

void setUp(void) {}
void tearDown(void) {}

void test_udp_rx_forward_skipped(void)
{
    TEST_IGNORE_MESSAGE("Requires ARCH_PORTDUINO, HAS_UDP_MULTICAST, and PKI/XEdDSA enabled");
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_udp_rx_forward_skipped);
    exit(UNITY_END());
}

void loop() {}

#endif
