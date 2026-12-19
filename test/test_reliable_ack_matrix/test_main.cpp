// ReliableRouter ACK/NAK decision matrix: which ACK or NAK sniffReceived() emits per inbound
// shape, retransmission bookkeeping, the #11502 implicit ACK for our own overheard opaque DM
// (Group 5b drives the real OPAQUE_RELAY_ONLY ingress path), the pending-timer extensions, and the
// ack proof verdict reported to the phone (Group 4b).
// Harness copied from test_nexthop_routing (ReliableRouterTestShim + MockRoutingModule).
//
// Groups 5 and 5b run the implicit ACK for our own overheard packet end to end: it goes through
// Router::sendLocal(), back up through RoutingModule into sniffReceived(), and out to the phone
// queue, which is where it is asserted. perhapsGenerateImplicitAckForOwnOverheard() in
// src/mesh/ReliableRouter.cpp stamps the ack with the transport the copy was heard on, and
// sniffReceived() lets only a LoRa (or INTERNAL) from-us ack stop retransmission. The contract,
// per #6777, #7872 and #8939: any overheard copy raises Delivered to the phone, but only a LoRa
// copy ends LoRa retries. The regression guarded is an ack minted INTERNAL, which sniffReceived()
// cannot tell apart from a LoRa one, so an MQTT or UDP copy silently cancels the LoRa retries.
// A mock that records the ack without looping it back hides exactly that, so these tests must
// observe the looped-back ack and the pending table, never the mock's record.

#include "MeshTypes.h" // before TestUtil.h: provides NodeNum etc.
#include "TestUtil.h"
#include <unity.h>

#include "UptimeClock.h"
#include "airtime.h"
#include "configuration.h"
#include "gps/RTC.h"
#include "mesh/Channels.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioInterface.h"
#include "mesh/ReliableRouter.h"
#include "mesh/Throttle.h"
#include "mesh/mesh-pb-constants.h"
#include "modules/RoutingModule.h"
#if !(MESHTASTIC_EXCLUDE_PKI)
#include "mesh/AckProof.h"
#include "mesh/CryptoEngine.h"
#endif
#include "support/MockMeshService.h"
#include <cstdio>
#include <cstring>
#include <functional>
#include <list>
#include <memory>
#include <tuple>
#include <vector>

static constexpr NodeNum kLocalNode = 0x11111111; // last byte 0x11
static constexpr NodeNum kRemoteNode = 0x22222222;
static constexpr NodeNum kThirdNode = 0x33333333;

// ---------------------------------------------------------------------------
// MockNodeDB - inject sender records with a controlled public-key size, so the PKI_UNKNOWN_PUBKEY
// vs NO_CHANNEL discrimination in sniffReceived() can be driven per test.
// ---------------------------------------------------------------------------
class MockNodeDB : public NodeDB
{
  public:
    void clearTestNodes()
    {
        testNodes.clear();
        meshNodes = &testNodes;
        numMeshNodes = 0;
    }

    void addNode(NodeNum num, uint8_t publicKeySize = 0)
    {
        meshtastic_NodeInfoLite node = meshtastic_NodeInfoLite_init_zero;
        node.num = num;
        node.last_heard = getTime();
        node.public_key.size = publicKeySize;
        if (publicKeySize)
            memset(node.public_key.bytes, 0x5C, publicKeySize);
        nodeInfoLiteSetBit(&node, NODEINFO_BITFIELD_HAS_USER_MASK, true);
        testNodes.push_back(node);
        meshNodes = &testNodes;
        numMeshNodes = testNodes.size();
    }

    void addNodeWithKey(NodeNum num, const uint8_t *publicKey)
    {
        addNode(num, 32);
        memcpy(testNodes.back().public_key.bytes, publicKey, 32);
    }

    std::vector<meshtastic_NodeInfoLite> testNodes;
};

// ---------------------------------------------------------------------------
// Test shim - expose the protected sniff/filter entry points and the pending/route-health state.
// ---------------------------------------------------------------------------
class ReliableRouterTestShim : public ReliableRouter
{
  public:
    ReliableRouterTestShim() : ReliableRouter() {}

    using NextHopRouter::findRouteHealth;
    using NextHopRouter::noteRouteFailure;
    using NextHopRouter::noteRouteLearned;

    size_t pendingCount() const { return pending.size(); }

    void seedRetry(const meshtastic_MeshPacket &p, uint8_t attempts)
    {
        auto *copy = packetPool.allocCopy(p);
        TEST_ASSERT_NOT_NULL(copy);
        startRetransmission(copy, attempts);
    }

    void sniffForTest(const meshtastic_MeshPacket *p, const meshtastic_Routing *routing)
    {
        ReliableRouter::sniffReceived(p, routing);
    }

    bool filterForTest(const meshtastic_MeshPacket *p) { return ReliableRouter::shouldFilterReceived(p); }

    bool hasPending(NodeNum from, PacketId id) { return findPendingPacket(from, id) != nullptr; }

    uint32_t pendingNextTx(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        TEST_ASSERT_NOT_NULL(entry);
        return entry->nextTxMsec;
    }

    const meshtastic_MeshPacket *pendingPacket(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        TEST_ASSERT_NOT_NULL(entry);
        return entry->packet;
    }

    void clearPendingForTest()
    {
        while (!pending.empty())
            stopRetransmission(pending.begin()->first);
    }

    void resetRouteHealthForTest()
    {
        for (auto &h : routeHealth)
            h = RouteHealth{};
    }
};

// Capture radio with a configurable per-packet airtime, so the pending-timer extension loops
// (which are no-ops with a 0-returning stub) become observable.
class TimedCaptureRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sentPackets.push_back(*p);
        packetPool.release(p);
        return ERRNO_OK;
    }

    // Answers `cancelResult`: true plays a copy still waiting in the TX queue, withdrawn by this call.
    bool cancelSending(NodeNum from, PacketId id) override
    {
        cancelCount++;
        lastCancel = GlobalPacketId(from, id);
        const bool r = cancelResult;
        cancelResult = false;
        return r;
    }

    bool findInTxQueue(NodeNum from, PacketId id) override
    {
        (void)from;
        (void)id;
        return false;
    }

    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return packetTimeMsec;
    }

    uint32_t queuedAirtimeMsec() override { return queuedMsec; }

    void reset()
    {
        sentPackets.clear();
        cancelCount = 0;
        cancelResult = false;
        lastCancel = GlobalPacketId(0, 0);
        packetTimeMsec = 0;
        queuedMsec = 0;
    }

    std::vector<meshtastic_MeshPacket> sentPackets;
    uint32_t cancelCount = 0;
    bool cancelResult = false;
    GlobalPacketId lastCancel{0, 0};
    uint32_t packetTimeMsec = 0;
    uint32_t queuedMsec = 0;
};

class MockRoutingModule : public RoutingModule
{
  public:
    // The relaying copy the caller handed us, flattened to the fields allocAckNak() forwards onto
    // the ack. One entry per sendAckNak() call, so it stays aligned with ackNaks.
    struct RelaySource {
        bool present;
        uint8_t relayNode;
        bool hasRxRssi;
        int32_t rxRssi;
        float rxSnr;
    };

    void sendAckNak(meshtastic_Routing_Error err, NodeNum to, PacketId idFrom, ChannelIndex chIndex, uint8_t hopLimit = 0,
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr) override
    {
        ackNaks.emplace_back(err, to, idFrom, chIndex, hopLimit, ackWantsAck);
        if (relaySource)
            relaySources.push_back(
                {true, relaySource->relay_node, relaySource->has_rx_rssi, relaySource->rx_rssi, relaySource->rx_snr});
        else
            relaySources.push_back({false, NO_RELAY_NODE, false, 0, 0.0f});
        // The real module hands a NAK to ourselves straight to handleReceived(), and the router
        // sniffs it before sendAckNak() returns. Off by default: most cases want the record alone.
        if (onAckNak && to == myNodeInfo.my_node_num)
            onAckNak(err, to, idFrom, chIndex);
    }

    std::list<std::tuple<meshtastic_Routing_Error, NodeNum, PacketId, ChannelIndex, uint8_t, bool>> ackNaks;
    std::vector<RelaySource> relaySources;
    std::function<void(meshtastic_Routing_Error, NodeNum, PacketId, ChannelIndex)> onAckNak;
};

// With loopback on, a recorded ACK/NAK also goes through the real RoutingModule::sendAckNak(), so a
// from-us ack reaches Router::sendLocal() and sniffReceived() as it does on a device. Off by
// default: the Group 1-4 acks go to a remote and would otherwise enter the TX path.
class LoopbackRoutingModule : public MockRoutingModule
{
  public:
    void sendAckNak(meshtastic_Routing_Error err, NodeNum to, PacketId idFrom, ChannelIndex chIndex, uint8_t hopLimit = 0,
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr) override
    {
        MockRoutingModule::sendAckNak(err, to, idFrom, chIndex, hopLimit, ackWantsAck, relaySource);
        if (loopback)
            RoutingModule::sendAckNak(err, to, idFrom, chIndex, hopLimit, ackWantsAck, relaySource);
    }

    bool loopback = false;
};

class ScopedAirTimeFixture
{
  public:
    ScopedAirTimeFixture() : previous(airTime) { airTime = &instance; }
    ~ScopedAirTimeFixture() { airTime = previous; }

  private:
    AirTime instance;
    AirTime *previous;
};

static MockNodeDB *mockNodeDB = nullptr;
static ReliableRouterTestShim *reliableShim = nullptr;
static TimedCaptureRadio *radio = nullptr;
static LoopbackRoutingModule *mockRoutingModule = nullptr;
static MeshService *phoneService = nullptr;
static std::unique_ptr<ScopedAirTimeFixture> airTimeFixture;
static MockMeshService *mockService = nullptr;
static PacketId nextTestPacketId = 0x7A000000;

// ---------------------------------------------------------------------------
// Packet builders
// ---------------------------------------------------------------------------

static meshtastic_MeshPacket makeDecodedPacket(meshtastic_PortNum portnum, NodeNum from, NodeNum to, uint8_t channel,
                                               bool wantAck = false)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = to;
    p.id = nextTestPacketId++;
    p.channel = channel;
    p.hop_start = 3;
    p.hop_limit = 3; // hop_start == hop_limit -> getHopsAway() == 0 ("heard directly")
    p.relay_node = 0x22;
    p.next_hop = NO_NEXT_HOP_PREFERENCE;
    p.want_ack = wantAck;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = portnum;
    return p;
}

static meshtastic_MeshPacket makeEncryptedToUs(uint8_t channel, bool wantAck)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = kRemoteNode;
    p.to = kLocalNode;
    p.id = nextTestPacketId++;
    p.channel = channel;
    p.hop_start = 3;
    p.hop_limit = 3;
    p.relay_node = 0x22;
    p.next_hop = NO_NEXT_HOP_PREFERENCE;
    p.want_ack = wantAck;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.encrypted.size = 32;
    return p;
}

static void expectSingleAckNak(meshtastic_Routing_Error err, NodeNum to, PacketId id, ChannelIndex chIndex, uint8_t hopLimit,
                               bool ackWantsAck)
{
    TEST_ASSERT_EQUAL_UINT32(1, mockRoutingModule->ackNaks.size());
    const auto &ack = mockRoutingModule->ackNaks.front();
    TEST_ASSERT_EQUAL_INT(err, std::get<0>(ack));
    TEST_ASSERT_EQUAL_HEX32(to, std::get<1>(ack));
    TEST_ASSERT_EQUAL_HEX32(id, std::get<2>(ack));
    TEST_ASSERT_EQUAL_UINT8(chIndex, std::get<3>(ack));
    TEST_ASSERT_EQUAL_UINT8(hopLimit, std::get<4>(ack));
    TEST_ASSERT_EQUAL(ackWantsAck, std::get<5>(ack));
}

// #10767: only the implicit ack for an overheard rebroadcast of our own packet carries a relay
// source; every other ACK/NAK must leave it unset so the phone is never told a relayer we did not
// hear. The implicit ack's own relay fields are asserted at the phone (expectPhoneAckRelay).
static void expectNoRelaySource()
{
    TEST_ASSERT_EQUAL_UINT32(1, mockRoutingModule->relaySources.size());
    TEST_ASSERT_FALSE(mockRoutingModule->relaySources.front().present);
}

// Empties the phone queue, counting the routing acks for requestId and copying the first into *out.
static size_t drainPhoneAcksFor(PacketId requestId, meshtastic_MeshPacket *out = nullptr)
{
    size_t count = 0;
    while (meshtastic_MeshPacket *queued = phoneService->getForPhone()) {
        if (queued->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
            queued->decoded.portnum == meshtastic_PortNum_ROUTING_APP && queued->decoded.request_id == requestId) {
            if (count == 0 && out)
                *out = *queued;
            count++;
        }
        phoneService->releaseToPool(queued);
    }
    return count;
}

// Exactly one implicit ack reached the phone: a 0-hop success ack to us on the pending copy's
// channel, stamped with the transport the overheard copy arrived on.
static meshtastic_MeshPacket expectSinglePhoneAck(PacketId requestId, ChannelIndex chIndex,
                                                  meshtastic_MeshPacket_TransportMechanism transport)
{
    meshtastic_MeshPacket ack = meshtastic_MeshPacket_init_zero;
    TEST_ASSERT_EQUAL_UINT32(1, drainPhoneAcksFor(requestId, &ack));
    TEST_ASSERT_EQUAL_HEX32(kLocalNode, ack.from);
    TEST_ASSERT_EQUAL_HEX32(kLocalNode, ack.to);
    TEST_ASSERT_EQUAL_UINT8(chIndex, ack.channel);
    TEST_ASSERT_EQUAL_UINT8(0, ack.hop_limit);
    TEST_ASSERT_FALSE(ack.want_ack);
    TEST_ASSERT_EQUAL_INT(transport, ack.transport_mechanism);
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    TEST_ASSERT_TRUE(
        pb_decode_from_bytes(ack.decoded.payload.bytes, ack.decoded.payload.size, &meshtastic_Routing_msg, &routing));
    TEST_ASSERT_EQUAL_INT(meshtastic_Routing_error_reason_tag, routing.which_variant);
    TEST_ASSERT_EQUAL_INT(meshtastic_Routing_Error_NONE, routing.error_reason);
    return ack;
}

// #10767: the phone learns who relayed our packet and at what quality from the implicit ack.
static void expectPhoneAckRelay(const meshtastic_MeshPacket &ack, uint8_t relayNode, int32_t rxRssi, float rxSnr)
{
    TEST_ASSERT_EQUAL_HEX8(relayNode, ack.relay_node);
    TEST_ASSERT_TRUE(ack.has_rx_rssi);
    TEST_ASSERT_EQUAL_INT32(rxRssi, ack.rx_rssi);
    TEST_ASSERT_EQUAL_FLOAT(rxSnr, ack.rx_snr);
}

static void configureChannels()
{
    memset(&channelFile, 0, sizeof(channelFile));
    channelFile.channels_count = 2;

    meshtastic_Channel primary = meshtastic_Channel_init_default;
    primary.index = 0;
    primary.has_settings = true;
    primary.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(primary.settings.name, "primary", sizeof(primary.settings.name) - 1);

    meshtastic_Channel secondary = meshtastic_Channel_init_default;
    secondary.index = 1;
    secondary.has_settings = true;
    secondary.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(secondary.settings.name, "second", sizeof(secondary.settings.name) - 1);
    secondary.settings.psk.size = 32;
    memset(secondary.settings.psk.bytes, 0xAB, secondary.settings.psk.size);

    channelFile.channels[0] = primary;
    channelFile.channels[1] = secondary;
    channels.onConfigChanged();
}

void setUp(void)
{
    myNodeInfo.my_node_num = kLocalNode;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;
    config.lora.override_duty_cycle = true;
    config.lora.hop_limit = 3; // keep getHopLimitForResponse() deterministic across tests
    config.security.private_key.size = 0;
    owner.is_licensed = false;
    // Keep our own key unset: the PKI_UNKNOWN_PUBKEY NAK handler dereferences nodeInfoModule (a null
    // global here) only when owner.public_key.size == 32.
    owner.public_key.size = 0;
    mockNodeDB->clearTestNodes();
    reliableShim->clearPendingForTest();
    reliableShim->resetRouteHealthForTest();
    radio->reset();
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->relaySources.clear();
    mockRoutingModule->onAckNak = nullptr;
    mockRoutingModule->loopback = false;
    mockService->notificationCount = 0;
    drainPhoneAcksFor(0);
    configureChannels();
}

static void leaveDutyCycleScene();

void tearDown(void)
{
    // Group 7 enters a scene; an aborted body must not leave it behind.
    leaveDutyCycleScene();
}

// ===========================================================================
// Group 1 - want_ack ACK variants (decoded packets to us)
// ===========================================================================

void test_text_dm_want_ack_gets_want_ack_ack(void)
{
    auto p = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/true);
    p.relay_node = 0x77; // this ACK travels the mesh for someone else's DM; it must claim no relayer
    p.has_rx_rssi = true;
    p.rx_rssi = -55;
    uint8_t expectedHop = mockRoutingModule->getHopLimitForResponse(p);
    TEST_ASSERT_NOT_EQUAL(0, expectedHop); // must be distinguishable from the 0-hop ACK branch

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_NONE, kRemoteNode, p.id, 1, expectedHop, /*ackWantsAck=*/true);
    expectNoRelaySource();
}

void test_text_reply_still_gets_want_ack_ack(void)
{
    // shouldSuccessAckWithWantAck() runs before the response branch, so a text DM that is itself a
    // reply still gets the reliable want-ack ACK (not the 0-hop response treatment).
    auto p = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/true);
    p.decoded.reply_id = 0x1234;
    uint8_t expectedHop = mockRoutingModule->getHopLimitForResponse(p);

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_NONE, kRemoteNode, p.id, 1, expectedHop, /*ackWantsAck=*/true);
}

void test_nontext_dm_want_ack_gets_plain_ack(void)
{
    auto p = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/true);
    uint8_t expectedHop = mockRoutingModule->getHopLimitForResponse(p);
    TEST_ASSERT_NOT_EQUAL(0, expectedHop);

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_NONE, kRemoteNode, p.id, 1, expectedHop, /*ackWantsAck=*/false);
}

void test_response_heard_directly_gets_zero_hop_ack(void)
{
    // A response (request_id set) heard at 0 hops: the original sender cannot overhear an implicit
    // ACK, so we ACK - but only with hop limit 0.
    auto p = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/true);
    p.decoded.request_id = 0x4242;

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_NONE, kRemoteNode, p.id, 1, /*hopLimit=*/0, /*ackWantsAck=*/false);
}

void test_response_relayed_gets_no_ack(void)
{
    // A relayed response with no next-hop addressing already got its implicit ACK from the
    // rebroadcast; ACKing again would only burn airtime.
    auto p = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/true);
    p.decoded.request_id = 0x4242;
    p.hop_limit = 2; // hop_start 3 -> 1 hop away

    reliableShim->sniffForTest(&p, nullptr);

    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
}

void test_response_relayed_via_next_hop_gets_zero_hop_ack(void)
{
    // Relayed, but directed at a next_hop: the immediate relayer retransmits until stopped, so a
    // 0-hop ACK is still required.
    auto p = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/true);
    p.decoded.request_id = 0x4242;
    p.hop_limit = 2;
    p.next_hop = 0x77;

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_NONE, kRemoteNode, p.id, 1, /*hopLimit=*/0, /*ackWantsAck=*/false);
}

void test_broadcast_want_ack_gets_no_ack(void)
{
    // 0-hop reliability is unicast-only: a want_ack broadcast is never ACKed (isToUs() is false).
    auto p = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, NODENUM_BROADCAST, 0, /*wantAck=*/true);

    reliableShim->sniffForTest(&p, nullptr);

    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
}

// ===========================================================================
// Group 2 - undecodable want_ack NAKs (encrypted packets to us)
// ===========================================================================

void test_pki_unknown_sender_gets_pki_unknown_pubkey_nak(void)
{
    // channel==0 + sender absent from NodeDB -> the PKI key-amnesia NAK, on the primary channel.
    auto p = makeEncryptedToUs(/*channel=*/0, /*wantAck=*/true);
    uint8_t expectedHop = mockRoutingModule->getHopLimitForResponse(p);

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, kRemoteNode, p.id, channels.getPrimaryIndex(), expectedHop,
                       /*ackWantsAck=*/false);
}

void test_pki_keyless_sender_record_gets_pki_unknown_pubkey_nak(void)
{
    // The sender is in the DB but we hold no key for it - same NAK as a fully unknown node.
    mockNodeDB->addNode(kRemoteNode, /*publicKeySize=*/0);
    auto p = makeEncryptedToUs(/*channel=*/0, /*wantAck=*/true);
    uint8_t expectedHop = mockRoutingModule->getHopLimitForResponse(p);

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, kRemoteNode, p.id, channels.getPrimaryIndex(), expectedHop,
                       /*ackWantsAck=*/false);
}

void test_pki_known_key_sender_gets_no_channel_nak(void)
{
    // Discriminator: with the sender's key on hand an undecodable channel-0 want_ack packet is NOT a
    // key problem, so it falls through to the generic NO_CHANNEL NAK.
    mockNodeDB->addNode(kRemoteNode, /*publicKeySize=*/32);
    auto p = makeEncryptedToUs(/*channel=*/0, /*wantAck=*/true);
    uint8_t expectedHop = mockRoutingModule->getHopLimitForResponse(p);

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_NO_CHANNEL, kRemoteNode, p.id, channels.getPrimaryIndex(), expectedHop,
                       /*ackWantsAck=*/false);
}

void test_unknown_channel_hash_gets_no_channel_nak(void)
{
    // Nonzero channel hash we cannot decode -> NO_CHANNEL on the primary channel (not the hash).
    auto p = makeEncryptedToUs(/*channel=*/0x5A, /*wantAck=*/true);
    uint8_t expectedHop = mockRoutingModule->getHopLimitForResponse(p);

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_NO_CHANNEL, kRemoteNode, p.id, channels.getPrimaryIndex(), expectedHop,
                       /*ackWantsAck=*/false);
}

// ===========================================================================
// Group 3 - no want_ack, but we are the addressed next hop
// ===========================================================================

void test_next_hop_addressed_to_us_gets_zero_hop_ack(void)
{
    // We were the addressed next hop: a 0-hop ACK stops the relayer's retransmissions even though
    // the packet itself did not ask for an ACK.
    auto p = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/false);
    p.next_hop = 0x11; // our last byte
    p.hop_limit = 1;

    reliableShim->sniffForTest(&p, nullptr);

    expectSingleAckNak(meshtastic_Routing_Error_NONE, kRemoteNode, p.id, 1, /*hopLimit=*/0, /*ackWantsAck=*/false);
}

void test_next_hop_with_hop_limit_zero_gets_no_ack(void)
{
    auto p = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/false);
    p.next_hop = 0x11;
    p.hop_limit = 0;

    reliableShim->sniffForTest(&p, nullptr);

    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
}

void test_next_hop_other_byte_gets_no_ack(void)
{
    auto p = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/false);
    p.next_hop = 0x22; // someone else's byte
    p.hop_limit = 1;

    reliableShim->sniffForTest(&p, nullptr);

    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
}

// ===========================================================================
// Group 4 - explicit ACK/NAK vs pending retransmissions, MQTT gate, route health
// ===========================================================================

void test_explicit_ack_stops_retransmissions_and_clears_route_failures(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    reliableShim->noteRouteLearned(kRemoteNode, 0xAB, millis());
    reliableShim->noteRouteFailure(kRemoteNode);
    reliableShim->noteRouteFailure(kRemoteNode);
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    auto ack = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, kRemoteNode, kLocalNode, 1);
    ack.decoded.request_id = original.id;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.error_reason = meshtastic_Routing_Error_NONE;

    reliableShim->sniffForTest(&ack, &routing);

    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
    // The end-to-end ACK proves the route to its sender works -> noteRouteSuccess clears failures.
    RouteHealth *h = reliableShim->findRouteHealth(kRemoteNode);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQUAL_UINT8(0, h->consecutiveFailures);
}

void test_nak_stops_retransmissions_but_keeps_route_failures(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    reliableShim->noteRouteLearned(kRemoteNode, 0xAB, millis());
    reliableShim->noteRouteFailure(kRemoteNode);
    reliableShim->noteRouteFailure(kRemoteNode);

    auto nak = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, kRemoteNode, kLocalNode, 1);
    nak.decoded.request_id = original.id;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.error_reason = meshtastic_Routing_Error_MAX_RETRANSMIT;

    reliableShim->sniffForTest(&nak, &routing);

    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
    // A NAK is not a delivery success: the failure count must survive.
    RouteHealth *h = reliableShim->findRouteHealth(kRemoteNode);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQUAL_UINT8(2, h->consecutiveFailures);
}

void test_pki_unknown_pubkey_nak_stops_retransmissions(void)
{
    // The remote lost our key: its PKI_UNKNOWN_PUBKEY NAK must still clear the pending record.
    // owner.public_key.size == 0 (setUp) keeps the NodeInfo re-send branch (a nodeInfoModule
    // dereference, null in this harness) out of the path.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    auto nak = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, kRemoteNode, kLocalNode, 1);
    nak.decoded.request_id = original.id;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.error_reason = meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY;

    reliableShim->sniffForTest(&nak, &routing);

    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_own_ack_echo_via_mqtt_keeps_retransmissions(void)
{
    // An implicit ACK that is our own traffic echoed back via MQTT must not stop LoRa retries.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    auto echo = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, kLocalNode, kLocalNode, 1);
    echo.decoded.request_id = original.id;
    echo.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;

    reliableShim->sniffForTest(&echo, nullptr);

    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
    TEST_ASSERT_TRUE(reliableShim->hasPending(kLocalNode, original.id));
}

void test_own_ack_echo_via_lora_stops_retransmissions(void)
{
    // Control for the MQTT gate: the identical from-us echo via LoRa does stop the retries.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    auto echo = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, kLocalNode, kLocalNode, 1);
    echo.decoded.request_id = original.id;
    echo.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;

    reliableShim->sniffForTest(&echo, nullptr);

    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_remote_ack_via_mqtt_still_stops_retransmissions(void)
{
    // The gate is scoped to from-us echoes: a genuine end-to-end ACK arriving over MQTT counts.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    auto ack = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, kRemoteNode, kLocalNode, 1);
    ack.decoded.request_id = original.id;
    ack.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.error_reason = meshtastic_Routing_Error_NONE;

    reliableShim->sniffForTest(&ack, &routing);

    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// ===========================================================================
// Group 4b - the ack proof verdict ackProofStatusFor() reports, which MeshService::handleFromRadio()
// stamps onto MeshPacket.ack_proof_status for the phone. VALID must mean "the node we addressed
// received it", so a proof minted by any other keyed peer reads ABSENT, never VALID. The verdict is
// keyed to the ack that carried it, so every other packet delivered to the phone reads ABSENT. The
// ingress clear is covered in test_packet_signing (C-group).
// ===========================================================================

#if !(MESHTASTIC_EXCLUDE_PKI)
struct TestIdentity {
    uint8_t pub[32];
    uint8_t priv[32];
};

static TestIdentity makeTestIdentity()
{
    TestIdentity id;
    crypto->generateKeyPair(id.pub, id.priv);
    return id;
}

static void actAs(const TestIdentity &id)
{
    uint8_t priv[32];
    memcpy(priv, id.priv, sizeof(priv));
    crypto->setDHPrivateKey(priv);
}

/** A success ack from `from` for `requestId`, carrying a proof `from` mints against `proofPeer`. */
static meshtastic_MeshPacket makeProvenAck(NodeNum from, PacketId requestId, const TestIdentity &author, const uint8_t *proofPeer)
{
    auto ack = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, from, kLocalNode, 1);
    ack.decoded.request_id = requestId;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    routing.error_reason = meshtastic_Routing_Error_NONE;
    ack.decoded.payload.size =
        pb_encode_to_bytes(ack.decoded.payload.bytes, sizeof(ack.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
    TEST_ASSERT_GREATER_THAN(0, ack.decoded.payload.size);
    actAs(author);
    TEST_ASSERT_TRUE(ackProofAttachWithKey(&ack, proofPeer));
    return ack;
}

static meshtastic_MeshPacket_AckProofStatus sniffAck(const meshtastic_MeshPacket &ack, const TestIdentity &local)
{
    actAs(local);
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.error_reason = meshtastic_Routing_Error_NONE;
    reliableShim->sniffForTest(&ack, &routing);
    return reliableShim->ackProofStatusFor(ack);
}

void test_ack_proof_from_the_addressed_node_reports_valid(void)
{
    const TestIdentity local = makeTestIdentity();
    const TestIdentity remote = makeTestIdentity();
    mockNodeDB->addNodeWithKey(kRemoteNode, remote.pub);
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    auto ack = makeProvenAck(kRemoteNode, original.id, remote, local.pub);

    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_VALID, sniffAck(ack, local));
}

void test_ack_proof_that_fails_to_verify_reports_invalid(void)
{
    const TestIdentity local = makeTestIdentity();
    const TestIdentity remote = makeTestIdentity();
    const TestIdentity other = makeTestIdentity();
    mockNodeDB->addNodeWithKey(kRemoteNode, remote.pub);
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    // Minted under a secret the remote shares with someone else, so it cannot verify against ours.
    auto ack = makeProvenAck(kRemoteNode, original.id, remote, other.pub);

    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_INVALID, sniffAck(ack, local));
}

void test_ack_proof_from_a_third_peer_reports_absent(void)
{
    const TestIdentity local = makeTestIdentity();
    const TestIdentity remote = makeTestIdentity();
    const TestIdentity third = makeTestIdentity();
    mockNodeDB->addNodeWithKey(kRemoteNode, remote.pub);
    mockNodeDB->addNodeWithKey(kThirdNode, third.pub);
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    // A proof that verifies under the third peer's own key, for a packet that went to the remote.
    auto ack = makeProvenAck(kThirdNode, original.id, third, local.pub);

    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_ABSENT, sniffAck(ack, local));
}

void test_ack_proof_verdict_is_reported_only_for_its_own_ack(void)
{
    const TestIdentity local = makeTestIdentity();
    const TestIdentity remote = makeTestIdentity();
    mockNodeDB->addNodeWithKey(kRemoteNode, remote.pub);
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    auto ack = makeProvenAck(kRemoteNode, original.id, remote, local.pub);
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_VALID, sniffAck(ack, local));

    // Arrives claiming VALID; the phone must see ABSENT, because we reached no verdict for it.
    auto spoofed = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, kLocalNode, 1);
    spoofed.ack_proof_status = meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_VALID;
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_ABSENT, reliableShim->ackProofStatusFor(spoofed));
}
#endif

// ===========================================================================
// Group 5 - implicit ACK for our own overheard DM through shouldFilterReceived. This is the
// pre-existing route (a decodable copy still in encrypted wire form reaches it); the #11502
// opaque short-circuit is exercised separately in Group 5b.
// ===========================================================================

// A still-encrypted copy of our own DM as heard back on `transport`.
static meshtastic_MeshPacket makeOwnOverheard(PacketId id, meshtastic_MeshPacket_TransportMechanism transport)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = kLocalNode;
    p.to = kRemoteNode;
    p.id = id;
    p.hop_start = 3;
    p.hop_limit = 2;
    p.transport_mechanism = transport;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.encrypted.size = 32;
    p.relay_node = 0x99;
    p.has_rx_rssi = true;
    p.rx_rssi = -87;
    p.rx_snr = 6.25f;
    return p;
}

void test_overheard_own_dm_rebroadcast_mints_implicit_ack(void)
{
    // The implicit ACK is minted from the header alone (from/id), so this route must work on a
    // still-encrypted packet, and the LoRa copy stops the retransmissions.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    mockRoutingModule->loopback = true;

    auto overheard = makeOwnOverheard(original.id, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    reliableShim->filterForTest(&overheard);

    auto ack = expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    expectPhoneAckRelay(ack, 0x99, -87, 6.25f);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_overheard_own_dm_via_mqtt_acks_but_keeps_retransmissions(void)
{
    // The MQTT copy still surfaces "Delivered to mesh" but must not cancel the LoRa retries.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    mockRoutingModule->loopback = true;

    auto overheard = makeOwnOverheard(original.id, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT);
    reliableShim->filterForTest(&overheard);

    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
    TEST_ASSERT_TRUE(reliableShim->hasPending(kLocalNode, original.id));
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT);
}

void test_overheard_own_dm_via_udp_acks_but_keeps_retransmissions(void)
{
    // Same contract on multicast UDP: not a LoRa copy, so Delivered but the LoRa retries continue.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    mockRoutingModule->loopback = true;

    auto overheard = makeOwnOverheard(original.id, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP);
    reliableShim->filterForTest(&overheard);

    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
    TEST_ASSERT_TRUE(reliableShim->hasPending(kLocalNode, original.id));
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP);
}

void test_overheard_foreign_packet_mints_no_implicit_ack(void)
{
    // Someone else's traffic must never mint an ACK, even with a colliding packet id.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    meshtastic_MeshPacket foreign = meshtastic_MeshPacket_init_zero;
    foreign.from = kRemoteNode;
    foreign.to = kThirdNode;
    foreign.id = original.id;
    foreign.hop_start = 3;
    foreign.hop_limit = 2;
    foreign.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    foreign.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    foreign.encrypted.size = 32;

    mockRoutingModule->loopback = true;
    reliableShim->filterForTest(&foreign);

    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(0, drainPhoneAcksFor(original.id));
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
}

// ===========================================================================
// Group 5b - the real #11502 wiring: an overheard own DM under a channel hash we cannot decode
// (a PKI DM we sent) is OPAQUE_RELAY_ONLY in Router::perhapsHandleReceived and returns BEFORE
// shouldFilterReceived; the fix is the isFromUs branch there. Driven through the public ingress
// queue (enqueueReceivedMessage + runOnce), so deleting that branch fails these tests.
// ===========================================================================

// An encrypted copy of our own DM under an unknown channel hash: not to us (no PKI attempt), no
// hash match -> DECODE_OPAQUE -> OPAQUE_RELAY_ONLY. hop_limit > 0 so the opaque relay does not
// short-circuit before the ACK branch.
static meshtastic_MeshPacket makeOpaqueOwnOverheard(PacketId id, meshtastic_MeshPacket_TransportMechanism transport)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = kLocalNode;
    p.to = kRemoteNode;
    p.id = id;
    p.channel = 0x5A;
    p.hop_start = 3;
    p.hop_limit = 2;
    p.transport_mechanism = transport;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.encrypted.size = 32;
    memset(p.encrypted.bytes, 0xC3, p.encrypted.size);
    p.relay_node = 0x4D;
    p.has_rx_rssi = true;
    p.rx_rssi = -112;
    p.rx_snr = -3.5f;
    return p;
}

static void ingressOverheard(const meshtastic_MeshPacket &p)
{
    meshtastic_MeshPacket *copy = packetPool.allocCopy(p);
    TEST_ASSERT_NOT_NULL(copy);
    reliableShim->enqueueReceivedMessage(copy);
    reliableShim->runOnce();
}

void test_ingress_opaque_own_dm_lora_mints_implicit_ack_and_stops_retries(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    mockRoutingModule->loopback = true;

    ingressOverheard(makeOpaqueOwnOverheard(original.id, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA));

    auto ack = expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    // Relay attribution survives the opaque short-circuit too: the header fields are all it needs.
    expectPhoneAckRelay(ack, 0x4D, -112, -3.5f);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_ingress_opaque_own_dm_mqtt_acks_but_keeps_retries(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    mockRoutingModule->loopback = true;

    ingressOverheard(makeOpaqueOwnOverheard(original.id, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT));

    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT);
}

void test_ingress_opaque_foreign_packet_mints_no_implicit_ack(void)
{
    // The isFromUs guard on the opaque branch: someone else's opaque traffic with a colliding id
    // is relayed but never ACKed.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(original, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    auto foreign = makeOpaqueOwnOverheard(original.id, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    foreign.from = kRemoteNode;
    foreign.to = kThirdNode;
    mockRoutingModule->loopback = true;
    ingressOverheard(foreign);

    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(0, drainPhoneAcksFor(original.id));
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
}

// ===========================================================================
// Group 6 - pending-timer airtime extension in send() and shouldFilterReceived()
// ===========================================================================

void test_send_extends_other_pending_deadlines_not_own(void)
{
    // While we transmit packet B we cannot hear an (implicit) ACK for pending A, so A's deadline
    // must move out by B's airtime. B's own fresh record must not be self-extended.
    radio->packetTimeMsec = 50000; // dwarfs any real time elapsed inside the test

    auto a = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(a, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    uint32_t aBefore = reliableShim->pendingNextTx(kLocalNode, a.id);

    auto b = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, NODENUM_BROADCAST, 0, /*wantAck=*/true);
    auto *allocated = packetPool.allocCopy(b);
    TEST_ASSERT_NOT_NULL(allocated);
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, reliableShim->send(allocated));

    TEST_ASSERT_EQUAL_UINT32(2, reliableShim->pendingCount());
    TEST_ASSERT_EQUAL_UINT32(aBefore + 50000, reliableShim->pendingNextTx(kLocalNode, a.id));

    // B's deadline is millis-at-set + getRetransmissionMsec(B); a self-extension would push it a
    // further 50s out, past anything the wall clock could account for.
    uint32_t bTx = reliableShim->pendingNextTx(kLocalNode, b.id);
    uint32_t retrans = radio->getRetransmissionMsec(reliableShim->pendingPacket(kLocalNode, b.id));
    // Via Throttle rather than a bare millis() compare, per the house deadline rule.
    TEST_ASSERT_TRUE_MESSAGE(Throttle::deadlinePassed(bTx - retrans), "own record must not be extended by its own send");
}

void test_receive_extends_all_pending_deadlines(void)
{
    // While receiving any packet we cannot hear an ACK either: every pending deadline moves out by
    // the received packet's airtime.
    radio->packetTimeMsec = 40000;

    auto a = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(a, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    auto b = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kThirdNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(b, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    uint32_t aBefore = reliableShim->pendingNextTx(kLocalNode, a.id);
    uint32_t bBefore = reliableShim->pendingNextTx(kLocalNode, b.id);

    auto inbound = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/false);
    reliableShim->filterForTest(&inbound);

    TEST_ASSERT_EQUAL_UINT32(aBefore + 40000, reliableShim->pendingNextTx(kLocalNode, a.id));
    TEST_ASSERT_EQUAL_UINT32(bBefore + 40000, reliableShim->pendingNextTx(kLocalNode, b.id));
}

void test_receive_off_lora_does_not_extend_pending_deadlines(void)
{
    // A copy heard on MQTT or UDP never occupied the radio, so it must not push the LoRa retries out.
    radio->packetTimeMsec = 40000;

    auto a = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->seedRetry(a, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    uint32_t aBefore = reliableShim->pendingNextTx(kLocalNode, a.id);

    auto viaMqtt = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 1, /*wantAck=*/false);
    viaMqtt.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    reliableShim->filterForTest(&viaMqtt);
    TEST_ASSERT_EQUAL_UINT32(aBefore, reliableShim->pendingNextTx(kLocalNode, a.id));

    auto viaUdp = makeDecodedPacket(meshtastic_PortNum_TELEMETRY_APP, kRemoteNode, kLocalNode, 2, /*wantAck=*/false);
    viaUdp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP;
    reliableShim->filterForTest(&viaUdp);
    TEST_ASSERT_EQUAL_UINT32(aBefore, reliableShim->pendingNextTx(kLocalNode, a.id));
}

// ===========================================================================
// Group 7 - a retry rung with no airtime under the duty cycle
// ===========================================================================
//
// doRetransmissions() asks Router::dutyCycleWaitMinutes() before a rung's side effects. A refused
// rung is not an attempt: nothing is sent, nothing is decremented, the route is not charged, and
// the ladder ends. Ours tells the client once - the packet went out and is unconfirmed - and NAKs
// DUTY_CYCLE_LIMIT, not MAX_RETRANSMIT, so the app stops waiting and the reason is the true one. A
// copy still waiting at the radio is withdrawn first, so nothing goes out under that NAK. A
// relayed one ends quietly.

// The scene: EU_866 at CLIENT, 2.5% - 90 000 ms an hour - on the suite's own AirTime under a test
// clock. One entry per case; tearDown() leaves it whether or not the body ran to the end.
//
// The AirTime remembers the uptime of its last sync, so the scene clock only ever moves forward:
// each entry starts two hours past the last, and every bucket the previous case filled has aged
// out. Nothing is swapped and nothing is saved, so there is nothing to restore but the config.
static uint32_t sceneClockMs = 0;
static bool inDutyCycleScene = false;

static void advanceClock(uint32_t ms)
{
    sceneClockMs += ms;
    Time::setTestMillis(sceneClockMs);
    Time::serviceMonotonic();
}

static void enterDutyCycleScene()
{
    TEST_ASSERT_FALSE_MESSAGE(inDutyCycleScene, "the scene is entered once per case");
    inDutyCycleScene = true;
    config.lora.override_duty_cycle = false;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    initRegion();
    Time::resetMonotonicForTests();
    advanceClock(2u * MS_IN_HOUR);
}

static void leaveDutyCycleScene()
{
    inDutyCycleScene = false;
    Time::useRealClock();
    Time::resetMonotonicForTests();
    config.lora.override_duty_cycle = true;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
}

// Spends the hour's allowance down to `remainingMs`, at the current clock.
static void spendAirtimeLeaving(uint32_t remainingMs)
{
    airTime->logAirtime(TX_LOG, 90000 - remainingMs);
}

// Seeds `p` on the ladder with `attempts` and moves the clock past its first deadline.
static void seedDueRetry(const meshtastic_MeshPacket &p, uint8_t attempts)
{
    reliableShim->seedRetry(p, attempts);
    advanceClock(5u * 60u * 1000u); // well past any getRetransmissionMsec()
}

void test_refused_retry_rung_ends_our_ladder_and_tells_the_client_once(void)
{
    radio->packetTimeMsec = 7; // every frame, the ack included: a rung needs 14 ms
    enterDutyCycleScene();
    spendAirtimeLeaving(10);

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    reliableShim->noteRouteLearned(kRemoteNode, 0xAB, Time::getMillis());
    // Two attempts: the due rung is the last-but-one, the one that marks the route failed and
    // clears next_hop before it sends. Refused first, it must do neither.
    seedDueRetry(dm, 2);

    reliableShim->runOnce();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, radio->sentPackets.size(), "nothing went to the radio");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, reliableShim->pendingCount(), "the ladder is over");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, mockService->notificationCount, "the client is told once");
    TEST_ASSERT_EQUAL_INT_MESSAGE(meshtastic_ClientNotification_NotificationType_DUTY_CYCLE_LIMIT_EXCEEDED, mockService->lastType,
                                  "and the notice carries the duty-cycle type");
    RouteHealth *h = reliableShim->findRouteHealth(kRemoteNode);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, h->consecutiveFailures, "a rung never tried is not a route failure");
}

// The app drives message state from Routing packets, not notifications: without a NAK the message
// sits pending for good. The reason is the true one, DUTY_CYCLE_LIMIT, not MAX_RETRANSMIT.
void test_refused_retry_rung_naks_the_client_with_the_reason(void)
{
    radio->packetTimeMsec = 7;
    enterDutyCycleScene();
    spendAirtimeLeaving(10);

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    seedDueRetry(dm, 2);

    reliableShim->runOnce();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, mockRoutingModule->ackNaks.size(), "NAKed, so the message is not left pending");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_DUTY_CYCLE_LIMIT, std::get<0>(mockRoutingModule->ackNaks.front()),
                              "with the reason, not MAX_RETRANSMIT");
}

// The notice counts the rungs that went out, taken from the ladder's own counters. Two rungs go
// out on top of the first send before the airtime runs out, so the count is one a constant cannot
// produce: "Sent 3 of 5".
void test_refused_retry_notice_counts_the_rungs_that_went_out(void)
{
    radio->packetTimeMsec = 7;
    enterDutyCycleScene();
    spendAirtimeLeaving(1000);

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    seedDueRetry(dm, 5);
    reliableShim->runOnce(); // rung 2
    advanceClock(5u * 60u * 1000u);
    reliableShim->runOnce(); // rung 3
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, radio->sentPackets.size(), "two rungs went out");
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    advanceClock(2u * MS_IN_HOUR); // the ring has aged out and the ladder is long overdue
    spendAirtimeLeaving(10);
    reliableShim->runOnce(); // rung 4, refused

    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT32(1, mockService->notificationCount);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(mockService->lastMessage, "Sent 3 of 5 attempts"), mockService->lastMessage);
}

// The ladder's counter is decremented when a rung is handed to the radio, not when it goes out. If
// the deadline passes while the first copy is still queued, the refusal must withdraw it - a copy
// left queued would go out under a terminal "not sent" NAK - and the notice must not count it.
void test_refused_retry_rung_withdraws_a_copy_still_queued_and_does_not_count_it(void)
{
    radio->packetTimeMsec = 7;
    enterDutyCycleScene();
    spendAirtimeLeaving(10);

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    seedDueRetry(dm, 2);
    radio->cancelResult = true; // the original is still in the TX queue

    reliableShim->runOnce();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radio->cancelCount, "the queued copy is withdrawn");
    TEST_ASSERT_TRUE(radio->lastCancel == GlobalPacketId(kLocalNode, dm.id));
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
    TEST_ASSERT_EQUAL_UINT32(1, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(1, mockService->notificationCount);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(mockService->lastMessage, "Not sent"), mockService->lastMessage);
}

// The NAK to ourselves is sniffed before sendAckNak() returns, and sniffReceived() erases the
// pending entry then and there. doRetransmissions() must not touch the entry after the NAK.
static void sniffNakSynchronously(meshtastic_Routing_Error err, NodeNum to, PacketId idFrom, ChannelIndex chIndex)
{
    auto nak = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, kLocalNode, to, chIndex);
    nak.decoded.request_id = idFrom;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    routing.error_reason = err;
    reliableShim->sniffForTest(&nak, &routing);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, reliableShim->pendingCount(), "the NAK itself ended the ladder");
}

void test_refused_retry_rung_survives_its_own_nak_ending_the_ladder_first(void)
{
    radio->packetTimeMsec = 7;
    enterDutyCycleScene();
    spendAirtimeLeaving(10);
    mockRoutingModule->onAckNak = sniffNakSynchronously;

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    seedDueRetry(dm, 2);

    reliableShim->runOnce();

    TEST_ASSERT_EQUAL_UINT32(1, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
    TEST_ASSERT_EQUAL_UINT32(1, mockService->notificationCount);
}

// The exhausted ladder takes the same path with MAX_RETRANSMIT, and must survive it the same way.
void test_exhausted_ladder_survives_its_own_nak_ending_it_first(void)
{
    mockRoutingModule->onAckNak = sniffNakSynchronously;

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    seedDueRetry(dm, 1); // no rungs left: the next deadline is the give-up

    reliableShim->runOnce();

    TEST_ASSERT_EQUAL_UINT32(1, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_MAX_RETRANSMIT, std::get<0>(mockRoutingModule->ackNaks.front()), "");
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// The control: the original went out and is unconfirmed, so nothing is withdrawn and it counts.
void test_refused_retry_rung_counts_a_copy_that_went_out(void)
{
    radio->packetTimeMsec = 7;
    enterDutyCycleScene();
    spendAirtimeLeaving(10);

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    seedDueRetry(dm, 2);

    reliableShim->runOnce();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, reliableShim->pendingCount(), "the ladder is over");
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(mockService->lastMessage, "Sent 1 of 2 attempts"), mockService->lastMessage);
}

void test_refused_retry_rung_ends_a_relayed_ladder_quietly(void)
{
    radio->packetTimeMsec = 7;
    enterDutyCycleScene();
    spendAirtimeLeaving(10);

    auto relayed = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, kThirdNode, 1, /*wantAck=*/true);
    relayed.next_hop = 0x33;
    reliableShim->noteRouteLearned(kThirdNode, 0x33, Time::getMillis());
    seedDueRetry(relayed, 2); // the route-charging rung, as above

    reliableShim->runOnce();

    TEST_ASSERT_EQUAL_UINT32(0, radio->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, reliableShim->pendingCount(), "the relay owes nothing further");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, mockService->notificationCount, "no client to tell");
    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    RouteHealth *h = reliableShim->findRouteHealth(kThirdNode);
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, h->consecutiveFailures, "the next hop is not charged for our airtime");
}

// The minutes quoted to the client are for the ladder, not the rung. 89 990 ms spent in two
// buckets fifty minutes ago, 8 s frames: one rung and its ack need 16 s, which fit once the older
// bucket (29 990 ms) has aged out - nine minutes; a reliable DM's five rungs need 48 s and must
// wait for the fuller one too - ten.
void test_quoted_wait_covers_the_whole_ladder(void)
{
    radio->packetTimeMsec = 8000;
    enterDutyCycleScene();
    spendAirtimeLeaving(10);
    advanceClock(50u * 60u * 1000u);

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    auto plain = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/false);

    TEST_ASSERT_EQUAL_UINT8(NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS, reliableShim->sendAttempts(&dm));
    TEST_ASSERT_EQUAL_UINT8(1, reliableShim->sendAttempts(&plain));

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(9, reliableShim->dutyCycleWaitMinutes(&plain), "one rung and its ack: nine minutes");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(10, reliableShim->dutyCycleWaitMinutes(&dm), "five rungs and an ack: ten");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(airTime->getSilentMinutes(2.5f, 5u * 8000u + 8000u), reliableShim->dutyCycleWaitMinutes(&dm),
                                    "...which is the ring's own answer for that much airtime");
}

// Admission counts what the radio already holds. A packet admitted a moment ago is in the queue,
// not the ring, until it completes; a burst that only asked the ring would let every packet in.
void test_admission_counts_airtime_already_queued_at_the_radio(void)
{
    radio->packetTimeMsec = 7;
    enterDutyCycleScene();
    spendAirtimeLeaving(30);

    auto plain = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/false);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, reliableShim->dutyCycleWaitMinutes(&plain), "7 ms and a 7 ms reserve fit in 30");

    radio->queuedMsec = 20; // admitted earlier, still waiting at the radio
    TEST_ASSERT_TRUE_MESSAGE(reliableShim->dutyCycleWaitMinutes(&plain) > 0, "7 + 7 + 20 queued do not");

    radio->queuedMsec = 10;
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, reliableShim->dutyCycleWaitMinutes(&plain), "7 + 7 + 10 queued do");

    // The queued packet completes: it leaves the radio and its 10 ms is logged to the ring in the
    // same step. Counted once, it still fits; still at the radio as well, it would not.
    airTime->logAirtime(TX_LOG, 10);
    TEST_ASSERT_TRUE_MESSAGE(reliableShim->dutyCycleWaitMinutes(&plain) > 0, "in the ring and still queued: twice");
    radio->queuedMsec = 0;
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, reliableShim->dutyCycleWaitMinutes(&plain), "in the ring alone: once, and it fits");
}

// The control: with airtime for the rung, the ladder runs exactly as before.
void test_admitted_retry_rung_still_goes(void)
{
    radio->packetTimeMsec = 7;
    enterDutyCycleScene();
    spendAirtimeLeaving(1000);

    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    seedDueRetry(dm, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);

    reliableShim->runOnce();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radio->sentPackets.size(), "the rung went out");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, reliableShim->pendingCount(), "...and the ladder continues");
    TEST_ASSERT_EQUAL_UINT32(0, mockService->notificationCount);
}

// ===========================================================================

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();

    airTimeFixture = std::make_unique<ScopedAirTimeFixture>();
    mockNodeDB = new MockNodeDB();
    nodeDB = mockNodeDB;
    reliableShim = new ReliableRouterTestShim();

    auto capture = std::make_unique<TimedCaptureRadio>();
    radio = capture.get();
    reliableShim->addInterface(std::move(capture));

    mockRoutingModule = new LoopbackRoutingModule();
    routingModule = mockRoutingModule;
    // The looped-back implicit ack allocates through, and is sniffed by, the global router, and
    // reaches the phone through the global service, which also counts the client notifications.
    router = reliableShim;
    mockService = new MockMeshService();
    phoneService = mockService;
    service = mockService;

    printf("\n=== want_ack ACK variants ===\n");
    RUN_TEST(test_text_dm_want_ack_gets_want_ack_ack);
    RUN_TEST(test_text_reply_still_gets_want_ack_ack);
    RUN_TEST(test_nontext_dm_want_ack_gets_plain_ack);
    RUN_TEST(test_response_heard_directly_gets_zero_hop_ack);
    RUN_TEST(test_response_relayed_gets_no_ack);
    RUN_TEST(test_response_relayed_via_next_hop_gets_zero_hop_ack);
    RUN_TEST(test_broadcast_want_ack_gets_no_ack);

    printf("\n=== undecodable want_ack NAKs ===\n");
    RUN_TEST(test_pki_unknown_sender_gets_pki_unknown_pubkey_nak);
    RUN_TEST(test_pki_keyless_sender_record_gets_pki_unknown_pubkey_nak);
    RUN_TEST(test_pki_known_key_sender_gets_no_channel_nak);
    RUN_TEST(test_unknown_channel_hash_gets_no_channel_nak);

    printf("\n=== next-hop 0-hop ACK without want_ack ===\n");
    RUN_TEST(test_next_hop_addressed_to_us_gets_zero_hop_ack);
    RUN_TEST(test_next_hop_with_hop_limit_zero_gets_no_ack);
    RUN_TEST(test_next_hop_other_byte_gets_no_ack);

    printf("\n=== ACK/NAK vs pending retransmissions ===\n");
    RUN_TEST(test_explicit_ack_stops_retransmissions_and_clears_route_failures);
    RUN_TEST(test_nak_stops_retransmissions_but_keeps_route_failures);
    RUN_TEST(test_pki_unknown_pubkey_nak_stops_retransmissions);
    RUN_TEST(test_own_ack_echo_via_mqtt_keeps_retransmissions);
    RUN_TEST(test_own_ack_echo_via_lora_stops_retransmissions);
    RUN_TEST(test_remote_ack_via_mqtt_still_stops_retransmissions);

#if !(MESHTASTIC_EXCLUDE_PKI)
    printf("\n=== ack proof verdict reported to the phone ===\n");
    RUN_TEST(test_ack_proof_from_the_addressed_node_reports_valid);
    RUN_TEST(test_ack_proof_that_fails_to_verify_reports_invalid);
    RUN_TEST(test_ack_proof_from_a_third_peer_reports_absent);
    RUN_TEST(test_ack_proof_verdict_is_reported_only_for_its_own_ack);
#endif

    printf("\n=== implicit ACK for our own overheard DM ===\n");
    RUN_TEST(test_overheard_own_dm_rebroadcast_mints_implicit_ack);
    RUN_TEST(test_overheard_own_dm_via_mqtt_acks_but_keeps_retransmissions);
    RUN_TEST(test_overheard_own_dm_via_udp_acks_but_keeps_retransmissions);
    RUN_TEST(test_overheard_foreign_packet_mints_no_implicit_ack);

    printf("\n=== implicit ACK through the opaque ingress short-circuit (#11502) ===\n");
    RUN_TEST(test_ingress_opaque_own_dm_lora_mints_implicit_ack_and_stops_retries);
    RUN_TEST(test_ingress_opaque_own_dm_mqtt_acks_but_keeps_retries);
    RUN_TEST(test_ingress_opaque_foreign_packet_mints_no_implicit_ack);

    printf("\n=== pending-timer airtime extension ===\n");
    RUN_TEST(test_send_extends_other_pending_deadlines_not_own);
    RUN_TEST(test_receive_extends_all_pending_deadlines);
    RUN_TEST(test_receive_off_lora_does_not_extend_pending_deadlines);

    printf("\n=== retry rungs under the duty cycle ===\n");
    RUN_TEST(test_refused_retry_rung_ends_our_ladder_and_tells_the_client_once);
    RUN_TEST(test_refused_retry_rung_ends_a_relayed_ladder_quietly);
    RUN_TEST(test_admitted_retry_rung_still_goes);
    RUN_TEST(test_refused_retry_rung_naks_the_client_with_the_reason);
    RUN_TEST(test_refused_retry_notice_counts_the_rungs_that_went_out);
    RUN_TEST(test_refused_retry_rung_withdraws_a_copy_still_queued_and_does_not_count_it);
    RUN_TEST(test_refused_retry_rung_counts_a_copy_that_went_out);
    RUN_TEST(test_refused_retry_rung_survives_its_own_nak_ending_the_ladder_first);
    RUN_TEST(test_exhausted_ladder_survives_its_own_nak_ending_it_first);
    RUN_TEST(test_quoted_wait_covers_the_whole_ladder);
    RUN_TEST(test_admission_counts_airtime_already_queued_at_the_radio);

    int result = UNITY_END();
    airTimeFixture.reset();
    exit(result);
}

void loop() {}
