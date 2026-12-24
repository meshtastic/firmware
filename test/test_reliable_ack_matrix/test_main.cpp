// ReliableRouter ACK/NAK decision matrix: which ACK or NAK sniffReceived() emits per inbound
// shape, retransmission bookkeeping, the #11502 implicit ACK for our own overheard opaque DM
// (Group 5b drives the real OPAQUE_RELAY_ONLY ingress path, 5c binds it to our PKI ciphertext),
// the pending-timer extensions, the ack proof verdict reported to the phone (Group 4b), and the
// three-tier implicit ACK frame check through real ingress (Group 5d). Harness copied from
// test_nexthop_routing (ReliableRouterTestShim + MockRoutingModule).
//
// Groups 5, 5b and 5c run the implicit ACK for our own overheard packet end to end: it goes through
// Router::sendLocal(), back up through RoutingModule into sniffReceived(), and out to the phone
// queue, which is where it is asserted. perhapsAckOurRelayedPacket() in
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

#include "airtime.h"
#include "configuration.h"
#include "gps/RTC.h"
#include "mesh/Channels.h"
#include "mesh/CryptoEngine.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioInterface.h"
#include "mesh/RadioPathService.h"
#include "mesh/ReliableRouter.h"
#include "mesh/Throttle.h"
#include "mesh/mesh-pb-constants.h"
#include "modules/NodeInfoModule.h"
#include "modules/RoutingModule.h"
#if !(MESHTASTIC_EXCLUDE_PKI)
#include "mesh/AckProof.h"
#include "mesh/CryptoEngine.h"
#endif
#include <cstdio>
#include <cstring>
#include <list>
#include <memory>
#include <pb_encode.h>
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

    void makeRetryDue(NodeNum from, PacketId id)
    {
        PendingPacket *record = findPendingPacket(from, id);
        TEST_ASSERT_NOT_NULL(record);
        record->nextTxMsec = 0;
    }

    int32_t runDueRetries() { return doRetransmissions(); }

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

    size_t pendingWireSize(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        TEST_ASSERT_NOT_NULL(entry);
        return entry->wireSize;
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
        PacketContext ctx;
        PathRef bound;
        uint8_t channelIndex = RADIO_PATH_CHANNEL_INVALID;
        if (packetPool.lookupPacketContext(p, ctx) == PacketContextLookup::Present && (ctx.flags & PACKET_CONTEXT_BOUND)) {
            bound = ctx.path;
            channelIndex = ctx.channelIndex;
        }
        sentPackets.push_back(*p);
        sentPaths.push_back(bound);
        sentChannels.push_back(channelIndex);
        packetPool.release(p);
        return ERRNO_OK;
    }

    bool cancelSending(NodeNum from, PacketId id) override
    {
        (void)from;
        (void)id;
        cancelCount++;
        return false;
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

    void reset()
    {
        sentPackets.clear();
        sentPaths.clear();
        sentChannels.clear();
        cancelCount = 0;
        packetTimeMsec = 0;
    }

    std::vector<meshtastic_MeshPacket> sentPackets;
    std::vector<PathRef> sentPaths;
    std::vector<uint8_t> sentChannels;
    uint32_t cancelCount = 0;
    uint32_t packetTimeMsec = 0;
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
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr,
                    const RxContext *arrival = nullptr) override
    {
        (void)arrival;
        ackNaks.emplace_back(err, to, idFrom, chIndex, hopLimit, ackWantsAck);
        if (relaySource)
            relaySources.push_back(
                {true, relaySource->relay_node, relaySource->has_rx_rssi, relaySource->rx_rssi, relaySource->rx_snr});
        else
            relaySources.push_back({false, NO_RELAY_NODE, false, 0, 0.0f});
    }

    std::list<std::tuple<meshtastic_Routing_Error, NodeNum, PacketId, ChannelIndex, uint8_t, bool>> ackNaks;
    std::vector<RelaySource> relaySources;
};

// With loopback on, a recorded ACK/NAK also goes through the real RoutingModule::sendAckNak(), so a
// from-us ack reaches Router::sendLocal() and sniffReceived() as it does on a device. Off by
// default: the Group 1-4 acks go to a remote and would otherwise enter the TX path.
class LoopbackRoutingModule : public MockRoutingModule
{
  public:
    void sendAckNak(meshtastic_Routing_Error err, NodeNum to, PacketId idFrom, ChannelIndex chIndex, uint8_t hopLimit = 0,
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr,
                    const RxContext *arrival = nullptr) override
    {
        MockRoutingModule::sendAckNak(err, to, idFrom, chIndex, hopLimit, ackWantsAck, relaySource, arrival);
        if (loopback)
            RoutingModule::sendAckNak(err, to, idFrom, chIndex, hopLimit, ackWantsAck, relaySource, arrival);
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
static PacketId nextTestPacketId = 0x7A000000;

/// Send `p` through the router for real - send() encodes it, records what a relay copy must carry, and
/// starts the retransmission - and return the frame as it left the radio. The wire form, not a stand-in.
static meshtastic_MeshPacket seedViaSend(const meshtastic_MeshPacket &p)
{
    auto *copy = packetPool.allocCopy(p);
    TEST_ASSERT_NOT_NULL(copy);
    const size_t before = radio->sentPackets.size();
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, reliableShim->send(copy));
    TEST_ASSERT_EQUAL_MESSAGE(before + 1, radio->sentPackets.size(), "send() must hand exactly one frame to the radio");
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, radio->sentPackets.back().which_payload_variant);
    return radio->sentPackets.back();
}

/// The frame a neighbour repeats: our bytes, one hop spent, its own relay_node and link quality.
static meshtastic_MeshPacket relayedCopyOf(const meshtastic_MeshPacket &wire, uint8_t relayNode,
                                           meshtastic_MeshPacket_TransportMechanism transport)
{
    meshtastic_MeshPacket p = wire;
    p.hop_limit = wire.hop_limit > 0 ? wire.hop_limit - 1 : 0;
    p.relay_node = relayNode;
    p.transport_mechanism = transport;
    p.has_rx_rssi = true;
    p.rx_rssi = -87;
    p.rx_snr = 6.25f;
    return p;
}

/// Forget the channel a frame was sent on, so our own frame is as unreadable to us as a PKI DM we
/// originated: the wire hash matches nothing we hold and ingress classifies it opaque.
static void forgetChannelOf(const meshtastic_MeshPacket &wire, ChannelIndex sentOn = 1)
{
    meshtastic_Channel &ch = channels.getByIndex(sentOn);
    ch.settings.psk.bytes[0] ^= 0xFF;
    channels.onConfigChanged();
    bool stillHeld = false;
    for (ChannelIndex i = 0; i < channels.getNumChannels(); i++)
        if (channels.getHash(i) == wire.channel)
            stillHeld = true;
    TEST_ASSERT_FALSE_MESSAGE(stillHeld, "fixture: the wire hash must no longer match a held channel");
}

/// Give us a keypair and the remote a known public key, so a DM to it goes out PKI-encrypted for real.
static void installPkiPeer(NodeNum peer)
{
    uint8_t ourPub[32], ourPriv[32], peerPub[32], peerPriv[32];
    crypto->generateKeyPair(ourPub, ourPriv);
    crypto->generateKeyPair(peerPub, peerPriv);
    crypto->setDHPrivateKey(ourPriv);
    config.security.private_key.size = 32;
    memcpy(config.security.private_key.bytes, ourPriv, 32);
    owner.public_key.size = 32;
    memcpy(owner.public_key.bytes, ourPub, 32);
    mockNodeDB->addNode(peer, 32);
    memcpy(mockNodeDB->testNodes.back().public_key.bytes, peerPub, 32);
}

/// send() a DM that must leave as PKI: channel byte 0 and flagged, the shape our own relayed copy comes
/// back in - opaque to us, since only the recipient holds the key.
static meshtastic_MeshPacket seedPkiDmViaSend(const meshtastic_MeshPacket &p)
{
    const auto wire = seedViaSend(p);
    TEST_ASSERT_TRUE_MESSAGE(wire.pki_encrypted, "fixture: the DM must have gone out PKI-encrypted");
    TEST_ASSERT_EQUAL_UINT8(0, wire.channel);
    return wire;
}

/// What a relay that holds the channel key puts back on the air after touching the payload, as a
/// traceroute hop does: `decoded` re-encoded and re-encrypted under the same channel, our header kept.
static meshtastic_MeshPacket reencodedRelayOf(const meshtastic_MeshPacket &decoded, const meshtastic_MeshPacket &wire,
                                              uint8_t relayNode)
{
    meshtastic_MeshPacket p = relayedCopyOf(wire, relayNode, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    uint8_t bytes[MAX_LORA_PAYLOAD_LEN + 1];
    size_t numbytes = pb_encode_to_bytes(bytes, sizeof(bytes), &meshtastic_Data_msg, &decoded.decoded);
    TEST_ASSERT_NOT_EQUAL(0, numbytes);
    TEST_ASSERT_EQUAL_INT(wire.channel, channels.setActiveByIndex(decoded.channel));
    crypto->encryptPacket(decoded.from, decoded.id, numbytes, bytes);
    memcpy(p.encrypted.bytes, bytes, numbytes);
    p.encrypted.size = numbytes;
    return p;
}

/// Decrypt a channel frame under chIndex and return the Data it encodes (for fixtures that re-encode copies).
static meshtastic_Data decodedDataOf(const meshtastic_MeshPacket &wire, ChannelIndex chIndex)
{
    uint8_t bytes[MAX_LORA_PAYLOAD_LEN + 1];
    TEST_ASSERT_EQUAL_INT(wire.channel, channels.setActiveByIndex(chIndex));
    memcpy(bytes, wire.encrypted.bytes, wire.encrypted.size);
    crypto->decrypt(wire.from, wire.id, wire.encrypted.size, bytes);
    meshtastic_Data data = meshtastic_Data_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(bytes, wire.encrypted.size, &meshtastic_Data_msg, &data));
    return data;
}

/// Offset in a channel frame's ciphertext where plaintext needle begins; CTR keeps the offset.
static size_t plaintextOffsetOf(const meshtastic_MeshPacket &wire, ChannelIndex chIndex, const char *needle)
{
    uint8_t bytes[MAX_LORA_PAYLOAD_LEN + 1];
    TEST_ASSERT_EQUAL_INT(wire.channel, channels.setActiveByIndex(chIndex));
    memcpy(bytes, wire.encrypted.bytes, wire.encrypted.size);
    crypto->decrypt(wire.from, wire.id, wire.encrypted.size, bytes);
    const size_t needleLen = strlen(needle);
    for (size_t i = 0; i + needleLen <= wire.encrypted.size; i++)
        if (memcmp(bytes + i, needle, needleLen) == 0)
            return i;
    TEST_FAIL_MESSAGE("fixture: plaintext needle not found in channel frame");
    return 0;
}

/// A channel frame a phone handed us already encrypted, with from=0 as phone packets use and the nonce
/// built from our node number (what Router::send() puts in the radio header).
static meshtastic_MeshPacket encryptedFromPhone(const meshtastic_MeshPacket &plain, ChannelIndex chIndex)
{
    meshtastic_MeshPacket p = plain;
    p.from = 0;
    p.channel = channels.setActiveByIndex(chIndex);
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    uint8_t bytes[MAX_LORA_PAYLOAD_LEN + 1];
    size_t numbytes = pb_encode_to_bytes(bytes, sizeof(bytes), &meshtastic_Data_msg, &plain.decoded);
    TEST_ASSERT_NOT_EQUAL(0, numbytes);
    crypto->encryptPacket(nodeDB->getNodeNum(), plain.id, numbytes, bytes);
    memcpy(p.encrypted.bytes, bytes, numbytes);
    p.encrypted.size = numbytes;
    return p;
}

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

/// Give us a signing keypair (the last generated pair owns CryptoEngine's XEdDSA keys).
static void installSigningIdentity()
{
    uint8_t ourPub[32], ourPriv[32];
    crypto->generateKeyPair(ourPub, ourPriv);
    crypto->setDHPrivateKey(ourPriv);
    config.security.private_key.size = 32;
    memcpy(config.security.private_key.bytes, ourPriv, 32);
    owner.public_key.size = 32;
    memcpy(owner.public_key.bytes, ourPub, 32);
}

/// A signed channel broadcast from us: installs our signing keypair and selects Balanced signing.
static meshtastic_MeshPacket makeSignedChannelBroadcast(const char *text)
{
    installSigningIdentity();
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_BALANCED;
    auto p = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, NODENUM_BROADCAST, 1, /*wantAck=*/true);
    p.decoded.payload.size = static_cast<pb_size_t>(strlen(text));
    memcpy(p.decoded.payload.bytes, text, p.decoded.payload.size);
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
    config.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE;
    owner.is_licensed = false;
    // No keypair of our own unless a test installs one (installPkiPeer), so DMs go out on the channel by default.
    owner.public_key.size = 0;
    mockNodeDB->clearTestNodes();
    reliableShim->clearPendingForTest();
    reliableShim->resetRouteHealthForTest();
    radio->reset();
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->relaySources.clear();
    mockRoutingModule->loopback = false;
    drainPhoneAcksFor(0);
    configureChannels();
    radioPathService.reset();
}

void tearDown(void) {}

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
    auto decoded = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kRemoteNode, NODENUM_BROADCAST, 0, /*wantAck=*/true);
    meshtastic_MeshPacket *p = packetPool.allocCopy(decoded);
    TEST_ASSERT_NOT_NULL(p);

    reliableShim->sniffForTest(p, nullptr);
    packetPool.release(p);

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

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
void test_pki_unknown_pubkey_nak_on_side_path_sends_nodeinfo_there(void)
{
    const meshtastic_LocalModuleConfig savedModuleConfig = moduleConfig;
    const meshtastic_Config_LoRaConfig savedLora = config.lora;
    memset(&channelFile, 0, sizeof(channelFile));
    channelFile.channels_count = 2;
    auto &main = channelFile.channels[0];
    main = meshtastic_Channel_init_zero;
    main.index = 0;
    main.has_settings = true;
    main.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(main.settings.name, "Main", sizeof(main.settings.name) - 1);
    main.settings.psk.size = 1;
    main.settings.psk.bytes[0] = 1;
    main.settings.uplink_enabled = main.settings.downlink_enabled = true;
    auto &sideChannel = channelFile.channels[1];
    sideChannel = meshtastic_Channel_init_zero;
    sideChannel.index = 1;
    sideChannel.has_settings = true;
    sideChannel.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(sideChannel.settings.name, "Side", sizeof(sideChannel.settings.name) - 1);
    sideChannel.settings.psk.size = 1;
    sideChannel.settings.psk.bytes[0] = 2;
    sideChannel.settings.uplink_enabled = sideChannel.settings.downlink_enabled = true;
    channels.onConfigChanged();

    radioPathService.reset();
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.channel_num = 0;
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    auto &bt = moduleConfig.mesh_beacon.broadcast_targets[0];
    bt.has_channel_index = true;
    bt.channel_index = 1;
    bt.has_preset = true;
    bt.preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW;
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    const PathRef homeRef = radioPathService.refFor(0);
    const PathRef sideRef = radioPathService.beaconPathForTarget(0);
    TEST_ASSERT_TRUE(homeRef.valid() && sideRef.valid());
    const PathRef placed[2] = {homeRef, sideRef};
    radioPathService.noteReceivePlacedPaths(placed, 2);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    TEST_ASSERT_EQUAL_UINT8(1, radioPathService.channelForPath(sideRef, 0));

    owner.public_key.size = 32;
    memset(owner.public_key.bytes, 0x55, owner.public_key.size);
    auto *ni = new NodeInfoModule();
    nodeInfoModule = ni;

    meshtastic_MeshPacket *nak = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(nak);
    nak->from = kRemoteNode;
    nak->to = kLocalNode;
    nak->id = nextTestPacketId++;
    nak->channel = 0;
    nak->hop_start = 3;
    nak->hop_limit = 3;
    nak->transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    nak->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    nak->decoded.portnum = meshtastic_PortNum_ROUTING_APP;
    RxContext rx;
    rx.path = sideRef;
    rx.radio = 0;
    rx.detector = 1;
    rx.flags = RX_CONTEXT_VALID | RX_CONTEXT_PHYSICAL;
    TEST_ASSERT_TRUE(radioPathService.bindRxContext(nak, rx));

    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.error_reason = meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY;
    radio->sentPackets.clear();
    radio->sentPaths.clear();
    radio->sentChannels.clear();
    reliableShim->sniffForTest(nak, &routing);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, radio->sentPaths.size(), "PKI_UNKNOWN_PUBKEY answer sends one NodeInfo");
    TEST_ASSERT_TRUE_MESSAGE(radio->sentPaths[0] == sideRef, "the NodeInfo answer follows the NAK's arrival path");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radio->sentChannels[0], "the side path's member channel carries the NodeInfo");
    TEST_ASSERT_EQUAL_HEX32(kRemoteNode, radio->sentPackets[0].to);

    packetPool.release(nak);
    nodeInfoModule = nullptr;
    delete ni;
    owner.public_key.size = 0;
    moduleConfig = savedModuleConfig;
    config.lora = savedLora;
}
#endif

void test_pki_unknown_pubkey_nak_stops_retransmissions(void)
{
    // The remote lost our key: its PKI_UNKNOWN_PUBKEY NAK must still clear the pending record.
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

void test_overheard_own_dm_rebroadcast_mints_implicit_ack(void)
{
    // A neighbour repeats the frame exactly as we sent it, still encrypted; the LoRa copy mints the
    // ACK and stops the retransmissions.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto wire = seedViaSend(original);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    auto overheard = relayedCopyOf(wire, 0x99, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    reliableShim->filterForTest(&overheard);

    auto ack = expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    expectPhoneAckRelay(ack, 0x99, -87, 6.25f);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_overheard_own_dm_via_mqtt_acks_but_keeps_retransmissions(void)
{
    // The MQTT copy still surfaces "Delivered to mesh" but must not cancel the LoRa retries.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto wire = seedViaSend(original);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    auto overheard = relayedCopyOf(wire, 0x99, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT);
    reliableShim->filterForTest(&overheard);

    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
    TEST_ASSERT_TRUE(reliableShim->hasPending(kLocalNode, original.id));
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT);
}

void test_overheard_own_dm_via_udp_acks_but_keeps_retransmissions(void)
{
    // Same contract on multicast UDP: not a LoRa copy, so Delivered but the LoRa retries continue.
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto wire = seedViaSend(original);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    auto overheard = relayedCopyOf(wire, 0x99, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP);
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
    const auto wire = seedViaSend(original);
    mockRoutingModule->ackNaks.clear();
    forgetChannelOf(wire);

    mockRoutingModule->loopback = true;

    ingressOverheard(relayedCopyOf(wire, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA));

    auto ack = expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    // Relay attribution survives the opaque short-circuit too: the header fields are all it needs.
    expectPhoneAckRelay(ack, 0x4D, -87, 6.25f);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_ingress_opaque_own_dm_mqtt_acks_but_keeps_retries(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto wire = seedViaSend(original);
    mockRoutingModule->ackNaks.clear();
    forgetChannelOf(wire);

    mockRoutingModule->loopback = true;

    ingressOverheard(relayedCopyOf(wire, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT));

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
// Group 5c - the implicit ACK for a PKI DM is bound to our ciphertext. Its header is cleartext anyone
// can copy, but no relay can alter a PKI payload, so a genuine relayed copy carries our exact bytes
// and a copy with our (from,id) but other bytes is a forgery. Real PKI DMs through send(), driven
// through the public ingress queue, where our own PKI DM is opaque to us.
// ===========================================================================

static meshtastic_MeshPacket makePkiDm()
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 0, /*wantAck=*/true);
    // A real-length text so the ciphertext is a wire-sized frame, not the fixture's two-byte Data.
    static const char text[] = "meet at the north gate at six, bring the spare radio";
    original.decoded.payload.size = sizeof(text) - 1;
    memcpy(original.decoded.payload.bytes, text, original.decoded.payload.size);
    return original;
}

void test_ingress_relayed_copy_of_own_pki_dm_mints_implicit_ack(void)
{
    installPkiPeer(kRemoteNode);
    auto original = makePkiDm();
    const auto wire = seedPkiDmViaSend(original);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(relayedCopyOf(wire, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA));

    auto ack = expectSinglePhoneAck(original.id, 0, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    expectPhoneAckRelay(ack, 0x4D, -87, 6.25f);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_ingress_forged_copy_of_own_pki_dm_mints_no_implicit_ack(void)
{
    installPkiPeer(kRemoteNode);
    auto original = makePkiDm();
    const auto wire = seedPkiDmViaSend(original);
    TEST_ASSERT_TRUE(wire.encrypted.size > original.decoded.payload.size);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    auto forged = relayedCopyOf(wire, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    forged.encrypted.bytes[wire.encrypted.size / 2] ^= 0x01; // same length, one bit off, mid-frame
    ingressOverheard(forged);
    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(0, drainPhoneAcksFor(original.id));
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    auto shorter = relayedCopyOf(wire, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    shorter.encrypted.size = wire.encrypted.size - 1;
    ingressOverheard(shorter);
    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(0, drainPhoneAcksFor(original.id));
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    // The retransmission the forgery tried to stop is still scheduled and still goes out.
    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
}

// PKI encryption draws a fresh nonce per encode, so a re-encoded retry would be a different frame and a
// late relay of an earlier attempt would stop matching. Retries therefore resend the first frame
// unchanged, and a relay of the retry mints the implicit ACK like a relay of the first attempt.
void test_ingress_relayed_copy_of_own_pki_retry_mints_implicit_ack(void)
{
    installPkiPeer(kRemoteNode);
    auto original = makePkiDm();
    const auto first = seedPkiDmViaSend(original);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    const auto retry = radio->sentPackets.back();
    TEST_ASSERT_TRUE(retry.pki_encrypted);
    TEST_ASSERT_EQUAL_UINT8(first.channel, retry.channel);
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, retry.encrypted.size);
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(first.encrypted.bytes, retry.encrypted.bytes, first.encrypted.size,
                                     "a retry must resend the first frame, not a fresh encryption");

    ingressOverheard(relayedCopyOf(retry, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA));
    expectSinglePhoneAck(original.id, 0, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// A neighbour may repeat the first attempt after our retry has already gone out. Both attempts carry the
// same bytes, so that late relay still proves the DM left us and cancels the remaining retries.
void test_ingress_late_relay_of_first_pki_attempt_mints_implicit_ack(void)
{
    installPkiPeer(kRemoteNode);
    auto original = makePkiDm();
    const auto first = seedPkiDmViaSend(original);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    ingressOverheard(relayedCopyOf(first, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA));
    expectSinglePhoneAck(original.id, 0, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// Only the copy each retry sends carries the recorded frame. The pending packet stays decoded on its local
// channel index, because the NAK sent when retries run out is addressed by that index, not by the wire's
// channel byte (always 0 for PKI). Every attempt, including the final flood, must be the first frame.
void test_pki_retries_resend_first_frame_and_nak_on_local_channel(void)
{
    installPkiPeer(kRemoteNode);
    auto original = makePkiDm();
    original.channel = 1;
    const auto first = seedPkiDmViaSend(original);
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, reliableShim->pendingWireSize(kLocalNode, original.id));
    mockRoutingModule->ackNaks.clear();

    size_t rounds = 0;
    while (reliableShim->hasPending(kLocalNode, original.id) && rounds++ < 10) {
        const meshtastic_MeshPacket *pending = reliableShim->pendingPacket(kLocalNode, original.id);
        TEST_ASSERT_EQUAL(meshtastic_MeshPacket_decoded_tag, pending->which_payload_variant);
        TEST_ASSERT_EQUAL_UINT8(1, pending->channel);
        reliableShim->makeRetryDue(kLocalNode, original.id);
        reliableShim->runDueRetries();
    }
    TEST_ASSERT_FALSE_MESSAGE(reliableShim->hasPending(kLocalNode, original.id), "retries must run out");
    TEST_ASSERT_TRUE_MESSAGE(radio->sentPackets.size() > 2, "fixture: at least two retries must have gone out");

    for (const auto &sent : radio->sentPackets) {
        TEST_ASSERT_TRUE(sent.pki_encrypted);
        TEST_ASSERT_EQUAL_UINT8(first.channel, sent.channel);
        TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, sent.encrypted.size);
        TEST_ASSERT_EQUAL_MEMORY(first.encrypted.bytes, sent.encrypted.bytes, first.encrypted.size);
    }

    bool nakOnLocalChannel = false;
    for (const auto &ackNak : mockRoutingModule->ackNaks)
        if (std::get<0>(ackNak) == meshtastic_Routing_Error_MAX_RETRANSMIT && std::get<2>(ackNak) == original.id)
            nakOnLocalChannel = std::get<3>(ackNak) == 1;
    TEST_ASSERT_TRUE_MESSAGE(nakOnLocalChannel, "the give-up NAK must go out on the DM's local channel index");
}

// Every reliable packet we originate records its first frame, so retries resend the same bytes and an
// overheard copy can be matched against it; channel DM and want-ACK broadcast both qualify.
void test_channel_dm_and_want_ack_broadcast_record_wire_form(void)
{
    auto dm = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto dmWire = seedViaSend(dm);
    TEST_ASSERT_FALSE(dmWire.pki_encrypted);
    TEST_ASSERT_EQUAL_UINT32(dmWire.encrypted.size, reliableShim->pendingWireSize(kLocalNode, dm.id));

    auto broadcast = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, NODENUM_BROADCAST, 1, true);
    const auto broadcastWire = seedViaSend(broadcast);
    TEST_ASSERT_FALSE(broadcastWire.pki_encrypted);
    TEST_ASSERT_EQUAL_UINT32(broadcastWire.encrypted.size, reliableShim->pendingWireSize(kLocalNode, broadcast.id));
    TEST_ASSERT_EQUAL_UINT32(2, reliableShim->pendingCount());
}

void test_channel_dm_retry_resends_recorded_first_frame(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto first = seedViaSend(original);
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, reliableShim->pendingWireSize(kLocalNode, original.id));
    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();

    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    const auto &retry = radio->sentPackets.back();
    TEST_ASSERT_FALSE(retry.pki_encrypted);
    TEST_ASSERT_EQUAL_UINT8(first.channel, retry.channel);
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, retry.encrypted.size);
    TEST_ASSERT_EQUAL_MEMORY(first.encrypted.bytes, retry.encrypted.bytes, first.encrypted.size);
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
}

// A signed broadcast used to be re-signed on every retry, giving each attempt different bytes; resending
// the recorded frame makes every attempt byte-identical and lets a late relay of attempt 1 ACK.
void test_signed_channel_broadcast_retry_resends_first_frame(void)
{
    auto original = makeSignedChannelBroadcast("signed broadcast retry");
    const auto first = seedViaSend(original);
    TEST_ASSERT_FALSE(first.pki_encrypted);
    auto sentData = decodedDataOf(first, 1);
    TEST_ASSERT_EQUAL_UINT32(XEDDSA_SIGNATURE_SIZE, sentData.xeddsa_signature.size);
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, reliableShim->pendingWireSize(kLocalNode, original.id));

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    const auto &retry = radio->sentPackets.back();
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, retry.encrypted.size);
    TEST_ASSERT_EQUAL_MEMORY(first.encrypted.bytes, retry.encrypted.bytes, first.encrypted.size);
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
}

void test_ingress_exact_relay_of_own_channel_dm_mints_implicit_ack(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto wire = seedViaSend(original);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(relayedCopyOf(wire, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA));

    auto ack = expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    expectPhoneAckRelay(ack, 0x4D, -87, 6.25f);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_ingress_late_relay_of_first_channel_attempt_mints_implicit_ack(void)
{
    auto original = makeSignedChannelBroadcast("late relay of first attempt");
    const auto first = seedViaSend(original);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    const auto &retry = radio->sentPackets.back();
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, retry.encrypted.size);
    TEST_ASSERT_EQUAL_MEMORY(first.encrypted.bytes, retry.encrypted.bytes, first.encrypted.size);

    ingressOverheard(relayedCopyOf(first, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA));
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// Tier 2: a relay old enough to drop a field it does not know (a signature, or bitfield plus signature)
// re-encodes a channel copy; it ACKs when the decoded message still matches our recorded frame.
void test_ingress_reencoded_copy_without_signature_mints_implicit_ack(void)
{
    auto original = makeSignedChannelBroadcast("drop only the signature");
    const auto first = seedViaSend(original);
    auto data = decodedDataOf(first, 1);
    TEST_ASSERT_EQUAL_UINT32(XEDDSA_SIGNATURE_SIZE, data.xeddsa_signature.size);
    data.xeddsa_signature.size = 0;

    auto altered = original;
    altered.channel = 1;
    altered.decoded = data;
    auto relayed = reencodedRelayOf(altered, first, 0x4D);
    TEST_ASSERT_NOT_EQUAL(first.encrypted.size, relayed.encrypted.size);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(relayed);
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

void test_ingress_reencoded_pre_2_5_copy_without_bitfield_or_signature_mints_implicit_ack(void)
{
    auto original = makeSignedChannelBroadcast("pre 2.5 relay drops bitfield");
    const auto first = seedViaSend(original);
    auto data = decodedDataOf(first, 1);
    TEST_ASSERT_TRUE(data.has_bitfield);
    data.has_bitfield = false;
    data.bitfield = 0;
    data.xeddsa_signature.size = 0;

    auto altered = original;
    altered.channel = 1;
    altered.decoded = data;
    auto relayed = reencodedRelayOf(altered, first, 0x4D);
    TEST_ASSERT_NOT_EQUAL(first.encrypted.size, relayed.encrypted.size);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(relayed);
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// Tier 3: bytes that differ and decode to a different message are not ours, so retries continue.
void test_ingress_reencoded_copy_with_changed_payload_mints_no_implicit_ack(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    static const char text[] = "channel payload copy";
    original.decoded.payload.size = sizeof(text) - 1;
    memcpy(original.decoded.payload.bytes, text, original.decoded.payload.size);
    const auto first = seedViaSend(original);
    auto data = decodedDataOf(first, 1);
    data.payload.bytes[0] ^= 0x01;

    auto altered = original;
    altered.channel = 1;
    altered.decoded = data;
    auto relayed = reencodedRelayOf(altered, first, 0x4D);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(relayed);
    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(0, drainPhoneAcksFor(original.id));
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
}

void test_ingress_bit_flipped_channel_copy_mints_no_implicit_ack(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    static const char text[] = "bit flipped payload stays decodable";
    original.decoded.payload.size = sizeof(text) - 1;
    memcpy(original.decoded.payload.bytes, text, original.decoded.payload.size);
    const auto first = seedViaSend(original);
    const size_t offset = plaintextOffsetOf(first, 1, text);
    TEST_ASSERT_TRUE(offset + 2 < first.encrypted.size);

    auto flipped = relayedCopyOf(first, 0x4D, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    flipped.encrypted.bytes[offset + 2] ^= 0x01;
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(flipped);
    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(0, drainPhoneAcksFor(original.id));
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
}

// A forged copy with our header that fails the frame check must not cancel retries through the dupe
// branch; only perhapsAckOurRelayedPacket() may stop our own pending entry.
void test_ingress_forged_header_copy_of_channel_dm_keeps_retries(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    static const char text[] = "forged header copy keeps retrying";
    original.decoded.payload.size = sizeof(text) - 1;
    memcpy(original.decoded.payload.bytes, text, original.decoded.payload.size);
    const auto first = seedViaSend(original);
    auto data = decodedDataOf(first, 1);
    data.payload.bytes[0] ^= 0x01;

    auto altered = original;
    altered.channel = 1;
    altered.decoded = data;
    auto forged = reencodedRelayOf(altered, first, 0x4D);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(forged);
    TEST_ASSERT_EQUAL_UINT32(0, mockRoutingModule->ackNaks.size());
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    const auto &retry = radio->sentPackets.back();
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, retry.encrypted.size);
    TEST_ASSERT_EQUAL_MEMORY(first.encrypted.bytes, retry.encrypted.bytes, first.encrypted.size);
    TEST_ASSERT_EQUAL_UINT32(1, reliableShim->pendingCount());
}

// A phone-supplied encrypted channel frame is sent as handed and its retries resend those bytes; a
// re-encoded copy matching its decoded content ACKs on the channel index its recorded frame decodes on.
void test_phone_supplied_encrypted_channel_frame_records_frame_and_tier2_acks(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    static const char text[] = "phone encrypted frame";
    original.decoded.payload.size = sizeof(text) - 1;
    memcpy(original.decoded.payload.bytes, text, original.decoded.payload.size);
    auto phoneFrame = encryptedFromPhone(original, 1);

    auto *copy = packetPool.allocCopy(phoneFrame);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, reliableShim->send(copy));
    const auto wire = radio->sentPackets.back();
    TEST_ASSERT_FALSE(wire.pki_encrypted);
    TEST_ASSERT_EQUAL_UINT32(wire.encrypted.size, reliableShim->pendingWireSize(kLocalNode, original.id));

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    const auto &retry = radio->sentPackets.back();
    TEST_ASSERT_EQUAL_UINT32(wire.encrypted.size, retry.encrypted.size);
    TEST_ASSERT_EQUAL_MEMORY(wire.encrypted.bytes, retry.encrypted.bytes, wire.encrypted.size);

    auto altered = original;
    altered.channel = 1;
    altered.decoded = decodedDataOf(wire, 1);
    altered.decoded.has_bitfield = true; // a relay's re-encode differs in ignored field 9
    altered.decoded.bitfield = 0;
    auto relayed = reencodedRelayOf(altered, wire, 0x4D);
    TEST_ASSERT_NOT_EQUAL(wire.encrypted.size, relayed.encrypted.size);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(relayed);
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// A frame at the radio payload ceiling stays inside meshtastic_MeshPacket_encrypted_t, so useEncodedPayload()
// swaps it and the retry is byte-identical (the old guard path cannot trigger for recorded frames).
void test_max_size_channel_retry_resends_recorded_first_frame(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    original.decoded.payload.size = meshtastic_Constants_DATA_PAYLOAD_LEN - 1;
    memset(original.decoded.payload.bytes, 'M', original.decoded.payload.size);
    const auto first = seedViaSend(original);
    TEST_ASSERT_FALSE(first.pki_encrypted);
    TEST_ASSERT_EQUAL_UINT32(MAX_RADIO_PAYLOAD_LEN, first.encrypted.size);
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, reliableShim->pendingWireSize(kLocalNode, original.id));

    reliableShim->makeRetryDue(kLocalNode, original.id);
    reliableShim->runDueRetries();
    TEST_ASSERT_EQUAL_UINT32(2, radio->sentPackets.size());
    const auto &retry = radio->sentPackets.back();
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size, retry.encrypted.size);
    TEST_ASSERT_EQUAL_MEMORY(first.encrypted.bytes, retry.encrypted.bytes, first.encrypted.size);
}

// A phone-supplied encrypted traceroute is recorded, but tier 2 decodes our recorded frame first and takes
// the traceroute exception: it ACKs on the header without comparing the re-encoded content.
void test_phone_supplied_encrypted_traceroute_acks_on_header(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TRACEROUTE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    auto phoneFrame = encryptedFromPhone(original, 1);
    auto *copy = packetPool.allocCopy(phoneFrame);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, reliableShim->send(copy));
    const auto wire = radio->sentPackets.back();
    TEST_ASSERT_EQUAL_UINT32(wire.encrypted.size, reliableShim->pendingWireSize(kLocalNode, original.id));

    auto altered = original;
    altered.channel = 1;
    altered.decoded = decodedDataOf(wire, 1);
    altered.decoded.payload.bytes[altered.decoded.payload.size++] = 0x4D;
    auto relayed = reencodedRelayOf(altered, wire, 0x4D);
    TEST_ASSERT_NOT_EQUAL(wire.encrypted.size, relayed.encrypted.size);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(relayed);
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// Tier 2 decodes our own recorded frame without receive signature policy, so it must not verify our
// signature or set the signer bit on our NodeDB self row.
void test_tier2_own_frame_decode_leaves_node_state_unchanged(void)
{
    auto original = makeSignedChannelBroadcast("own frame state unchanged");
    mockNodeDB->addNodeWithKey(kLocalNode, owner.public_key.bytes);
    TEST_ASSERT_FALSE(nodeInfoLiteHasXeddsaSigned(&mockNodeDB->testNodes.back()));
    const size_t nodeCountBefore = mockNodeDB->testNodes.size();

    const auto first = seedViaSend(original);
    auto data = decodedDataOf(first, 1);
    data.xeddsa_signature.size = 0;
    auto altered = original;
    altered.channel = 1;
    altered.decoded = data;
    auto relayed = reencodedRelayOf(altered, first, 0x4D);
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    ingressOverheard(relayed);
    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(nodeCountBefore, mockNodeDB->testNodes.size());
    TEST_ASSERT_FALSE(nodeInfoLiteHasXeddsaSigned(&mockNodeDB->testNodes.back()));
    TEST_ASSERT_EQUAL_UINT32(32, mockNodeDB->testNodes.back().public_key.size);
    TEST_ASSERT_EQUAL_MEMORY(owner.public_key.bytes, mockNodeDB->testNodes.back().public_key.bytes, 32);
}

// A traceroute relay re-encodes the packet after appending its hop, so traceroute keeps the header match.
void test_ingress_reencoded_traceroute_relay_mints_implicit_ack_on_header(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TRACEROUTE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto wire = seedViaSend(original);
    TEST_ASSERT_FALSE(wire.pki_encrypted);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingWireSize(kLocalNode, original.id));
    mockRoutingModule->ackNaks.clear();
    mockRoutingModule->loopback = true;

    auto altered = original;
    altered.decoded.payload.bytes[altered.decoded.payload.size++] = 0x4D; // the relay wrote itself in
    auto relayed = reencodedRelayOf(altered, wire, 0x4D);
    TEST_ASSERT_NOT_EQUAL(wire.encrypted.size, relayed.encrypted.size);
    ingressOverheard(relayed);

    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
}

// Portduino's SimRadio and the local send path hand the router copies that are already decoded, so
// there is no ciphertext to check: a decoded overheard copy of our own DM is matched on the header
// alone, as before. Without this the simulator never sees "Delivered to mesh".
void test_ingress_decoded_copy_of_own_dm_mints_implicit_ack_on_header(void)
{
    auto original = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 1, /*wantAck=*/true);
    const auto wire = seedViaSend(original);
    mockRoutingModule->ackNaks.clear();

    mockRoutingModule->loopback = true;

    meshtastic_MeshPacket decodedCopy = original; // as SimRadio delivers it: plaintext, our header
    decodedCopy.hop_limit = wire.hop_limit - 1;
    decodedCopy.relay_node = 0x4D;
    decodedCopy.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    ingressOverheard(decodedCopy);

    expectSinglePhoneAck(original.id, 1, meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA);
    TEST_ASSERT_EQUAL_UINT32(0, reliableShim->pendingCount());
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

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
void test_send_extends_other_pending_deadlines_by_selected_path_airtime(void)
{
    RadioPath paths[2] = {};
    paths[0].region = meshtastic_Config_LoRaConfig_RegionCode_US;
    paths[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    paths[0].usePreset = true;
    paths[0].frequencyMHz = 915.0f;
    paths[0].bandwidthKHz = 250.0f;
    paths[0].spreadFactor = 11;
    paths[0].codingRate = 5;
    paths[1] = paths[0];
    paths[1].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    paths[1].spreadFactor = 9;
    channelFile.channels[0].settings.psk.size = 1;
    channelFile.channels[0].settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    uint8_t masks[MAX_NUM_CHANNELS] = {};
    masks[0] = 3; // shared channel on intended and receive-placed side path
    channels.applyPathTable(paths, 2, masks, radioPathService.channelRevision());
    PathRef home = radioPathService.refFor(0), side = radioPathService.refFor(1);
    TEST_ASSERT_TRUE(home.valid() && side.valid());
    TEST_ASSERT_TRUE(channels.channelOnPath(0, home));
    const PathRef placed[2] = {home, side};
    radioPathService.noteReceivePlacedPaths(placed, 2);
    TEST_ASSERT_FALSE(radioPathService.singlePath());

    mockNodeDB->addNode(kRemoteNode);
    nodeDB->noteRfEvidence(kRemoteNode, side, 0, true);
    radio->packetTimeMsec = 50000;

    auto a = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 0, /*wantAck=*/true);
    reliableShim->seedRetry(a, NextHopRouter::NUM_RELIABLE_UNICAST_ATTEMPTS);
    uint32_t aBefore = reliableShim->pendingNextTx(kLocalNode, a.id);

    auto b = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 0, /*wantAck=*/true);
    uint8_t encoded[MAX_LORA_PAYLOAD_LEN + 1] = {};
    const size_t encodedSize = pb_encode_to_bytes(encoded, sizeof(encoded), &meshtastic_Data_msg, &b.decoded);
    const uint32_t expectedAirtime = radioPathTimeOnAirMsec(paths[1], (uint32_t)(encodedSize + sizeof(PacketHeader)));
    TEST_ASSERT_GREATER_THAN_UINT32(0, expectedAirtime);
    TEST_ASSERT_NOT_EQUAL(50000, expectedAirtime);
    auto *allocated = packetPool.allocCopy(b);
    TEST_ASSERT_NOT_NULL(allocated);
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, reliableShim->send(allocated));

    PacketContext ctx;
    TEST_ASSERT_TRUE(packetPool.readPacketContext(reliableShim->pendingPacket(kLocalNode, b.id), ctx));
    TEST_ASSERT_TRUE_MESSAGE(ctx.path == side, "send must bind the selected side path");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(aBefore + expectedAirtime, reliableShim->pendingNextTx(kLocalNode, a.id),
                                     "pending timers extend by the outgoing packet's selected-path airtime");

    // The peer's ACK proves the path only when our radio heard it there, not when a gateway delivered it.
    auto ack = makeDecodedPacket(meshtastic_PortNum_ROUTING_APP, kRemoteNode, kLocalNode, 0, /*wantAck=*/false);
    ack.decoded.request_id = b.id;
    ack.via_mqtt = true;
    ack.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    auto *viaMqtt = packetPool.allocCopy(ack);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(viaMqtt, side, 0));
    reliableShim->sniffForTest(viaMqtt, nullptr);
    packetPool.release(viaMqtt);
    TEST_ASSERT_FALSE_MESSAGE(nodeDB->isPathProven(kRemoteNode, side), "an ACK over MQTT says nothing about the path");

    auto c = makeDecodedPacket(meshtastic_PortNum_TEXT_MESSAGE_APP, kLocalNode, kRemoteNode, 0, /*wantAck=*/true);
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, reliableShim->send(packetPool.allocCopy(c)));
    ack.decoded.request_id = c.id;
    ack.via_mqtt = false;
    ack.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    auto *heard = packetPool.allocCopy(ack);
    RxContext rx;
    rx.path = side;
    rx.radio = 0;
    rx.detector = 1;
    rx.flags = RX_CONTEXT_VALID | RX_CONTEXT_PHYSICAL | RX_CONTEXT_AUTHENTICATED;
    TEST_ASSERT_TRUE(radioPathService.bindRxContext(heard, rx));
    reliableShim->sniffForTest(heard, nullptr);
    packetPool.release(heard);
    TEST_ASSERT_TRUE_MESSAGE(nodeDB->isPathProven(kRemoteNode, side), "an ACK heard on the path must prove it");
    radioPathService.reset();
}
#endif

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
    // reaches the phone through the global service.
    router = reliableShim;
    phoneService = new MeshService();
    service = phoneService;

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
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_pki_unknown_pubkey_nak_on_side_path_sends_nodeinfo_there);
#endif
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
    RUN_TEST(test_ingress_relayed_copy_of_own_pki_dm_mints_implicit_ack);
    RUN_TEST(test_ingress_forged_copy_of_own_pki_dm_mints_no_implicit_ack);
    RUN_TEST(test_ingress_relayed_copy_of_own_pki_retry_mints_implicit_ack);
    RUN_TEST(test_ingress_late_relay_of_first_pki_attempt_mints_implicit_ack);
    RUN_TEST(test_pki_retries_resend_first_frame_and_nak_on_local_channel);
    RUN_TEST(test_channel_dm_and_want_ack_broadcast_record_wire_form);
    RUN_TEST(test_channel_dm_retry_resends_recorded_first_frame);
    RUN_TEST(test_signed_channel_broadcast_retry_resends_first_frame);
    RUN_TEST(test_ingress_exact_relay_of_own_channel_dm_mints_implicit_ack);
    RUN_TEST(test_ingress_late_relay_of_first_channel_attempt_mints_implicit_ack);
    RUN_TEST(test_ingress_reencoded_copy_without_signature_mints_implicit_ack);
    RUN_TEST(test_ingress_reencoded_pre_2_5_copy_without_bitfield_or_signature_mints_implicit_ack);
    RUN_TEST(test_ingress_reencoded_copy_with_changed_payload_mints_no_implicit_ack);
    RUN_TEST(test_ingress_bit_flipped_channel_copy_mints_no_implicit_ack);
    RUN_TEST(test_ingress_forged_header_copy_of_channel_dm_keeps_retries);
    RUN_TEST(test_phone_supplied_encrypted_channel_frame_records_frame_and_tier2_acks);
    RUN_TEST(test_max_size_channel_retry_resends_recorded_first_frame);
    RUN_TEST(test_phone_supplied_encrypted_traceroute_acks_on_header);
    RUN_TEST(test_tier2_own_frame_decode_leaves_node_state_unchanged);
    RUN_TEST(test_ingress_reencoded_traceroute_relay_mints_implicit_ack_on_header);
    RUN_TEST(test_ingress_decoded_copy_of_own_dm_mints_implicit_ack_on_header);

    printf("\n=== pending-timer airtime extension ===\n");
    RUN_TEST(test_send_extends_other_pending_deadlines_not_own);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_send_extends_other_pending_deadlines_by_selected_path_airtime);
#endif
    RUN_TEST(test_receive_extends_all_pending_deadlines);
    RUN_TEST(test_receive_off_lora_does_not_extend_pending_deadlines);

    int result = UNITY_END();
    airTimeFixture.reset();
    exit(result);
}

void loop() {}
