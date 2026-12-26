// Tests for XEdDSA packet-signing *policy* - the receive-path accept/reject behavior and the
// send-path signing policy - as opposed to the raw sign/verify primitive (covered in test_crypto).
//
// The decision logic under test lives in Router.cpp free functions. Groups A/B drive a real
// encode -> decode round-trip through the default channel (perhapsEncode/perhapsDecode, black-box,
// no production changes); later groups exercise routing order and policy helpers directly.
//
// The policy contract pinned here:
//   - Compatible (the default) never signs; Balanced and Strict sign broadcasts, and NodeInfo and
//     position even when unicast. Ham mode, which has no PKI, also signs the unicasts PKI would cover;
//     its acks carry an ack proof instead.
//   - A signed NodeInfo must claim the key that signed it, and that key must hash to the sender.
//   - An AES-CCM channel is never signed and overrides the policy: its tag authenticates the packet.
//   - Only Strict drops a packet for lacking a signature, and not on an AES-CCM channel, nor an ack or
//     other routing packet (it carries its own proof), a traceroute, or a key verification message.
//   - A traceroute is never signed, and a signature on one is ignored: every hop rewrites it.
//   - A bad or malformed signature drops the packet in every mode. A relay passes on one that failed against
//     the key it holds (or the key a NodeInfo claims) as opaque traffic, unless it is to or from us.
//   - Balanced and Strict refuse an unsigned identity update from a known signer, except on an
//     AES-CCM channel (NodeDB::refusesUnsignedIdentity); Compatible accepts it.
//   - A PKI NodeInfo updates the identity but not the node's stored channel: it proves no channel key.
//   - An encrypted unicast from a sender whose key we do not hold is answered with PKI_UNKNOWN_PUBKEY, once per
//     sender and id, and nothing else; every other undecodable frame is dropped silently.
// The regressions guarded are both directions of each rule: signatures spent where they buy nothing
// (Compatible, CCM), and unsigned traffic dropped or trusted where the rule says otherwise.
//
//   Group A  receive-side accept/reject matrix (verify, Strict, AES-CCM override, signer-bit learning)
//   Group B  send-side signing policy (which outgoing packets perhapsEncode signs)
//   Group C  routing pipeline ordering (authenticate before duplicate/retry/relay state), and the opaque
//            relay of a packet whose signature fails against our key
//   Group E  decoded-ingress policy (checkXeddsaReceivePolicy, the plaintext-MQTT trust boundary)

#include "MeshTypes.h" // include BEFORE TestUtil.h
#include "NodeStatus.h"
#include "TestUtil.h"
#include "airtime.h"
#include "support/MockMeshService.h"
#include <unity.h>

// The whole suite exercises XEdDSA sign/verify and checkXeddsaReceivePolicy, all of which are
// compiled out unless both PKI and XEdDSA are enabled (e.g. stm32 sets MESHTASTIC_EXCLUDE_XEDDSA).
#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA)

#include "UptimeClock.h"
#include "mesh/AckProof.h"
#include "mesh/Channels.h"
#include "mesh/CryptoEngine.h"
#include "mesh/MeshRadio.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "mesh/ReliableRouter.h"
#include "mesh/Router.h"
#include "mesh/SinglePortModule.h"
#include "mesh/TransmitHistory.h"
#include "modules/NodeInfoModule.h"
#include "modules/RoutingModule.h"
#include "mqtt/MQTT.h"
#include <ErriezCRC32.h>
#include <cstdio>
#include <cstring>
#include <memory>
#include <pb_decode.h>
#include <pb_encode.h>
#include <vector>

// ---------------------------------------------------------------------------
// Test fixture identifiers
// ---------------------------------------------------------------------------
static constexpr NodeNum LOCAL_NODE = 0x0A0A0A0A;
static constexpr NodeNum REMOTE_NODE = 0x0B0B0B0B;

// A "small" broadcast payload whose signed encoding easily fits a LoRa frame, and an "oversized"
// one whose signed encoding does not, yet still encodes within a LoRa frame unsigned.
static constexpr size_t SMALL_PAYLOAD = 16;
static constexpr size_t OVERSIZED_PAYLOAD = 180;

// ---------------------------------------------------------------------------
// MockNodeDB - inject nodes with controlled public keys / signer bits.
// Mirrors the pattern in test/test_hop_scaling. meshNodes/numMeshNodes are public on NodeDB.
// ---------------------------------------------------------------------------
class MockNodeDB : public NodeDB
{
  public:
    void installDefaultsPreservingIdentity() { installDefaultConfig(true); }

    void clearTestNodes()
    {
        testNodes.clear();
        meshNodes = &testNodes;
        numMeshNodes = 0;
    }

    // Add a bare node and return a stable handle (fetch via getMeshNode so the pointer stays valid
    // even if the vector reallocates after later adds).
    void addNode(NodeNum num)
    {
        meshtastic_NodeInfoLite node = meshtastic_NodeInfoLite_init_zero;
        node.num = num;
        testNodes.push_back(node);
        meshNodes = &testNodes;
        numMeshNodes = testNodes.size();
    }

    void setPublicKey(NodeNum num, const uint8_t *pubKey)
    {
        meshtastic_NodeInfoLite *n = getMeshNode(num);
        TEST_ASSERT_NOT_NULL(n);
        n->public_key.size = 32;
        memcpy(n->public_key.bytes, pubKey, 32);
    }

    void setSignerBit(NodeNum num, bool value)
    {
        meshtastic_NodeInfoLite *n = getMeshNode(num);
        TEST_ASSERT_NOT_NULL(n);
        nodeInfoLiteSetBit(n, NODEINFO_BITFIELD_HAS_XEDDSA_SIGNED_MASK, value);
    }

    void setLongName(NodeNum num, const char *name)
    {
        meshtastic_NodeInfoLite *n = getMeshNode(num);
        TEST_ASSERT_NOT_NULL(n);
        strncpy(n->long_name, name, sizeof(n->long_name) - 1);
        n->long_name[sizeof(n->long_name) - 1] = '\0';
    }

    const char *longName(NodeNum num)
    {
        meshtastic_NodeInfoLite *n = getMeshNode(num);
        TEST_ASSERT_NOT_NULL(n);
        return n->long_name;
    }

    std::vector<meshtastic_NodeInfoLite> testNodes;
};

static MockNodeDB *mockNodeDB = nullptr;

class AuthPipelineRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sendCalls++;
        lastSent = *p;
        packetPool.release(p);
        return failSend ? ERRNO_DISABLED : ERRNO_OK;
    }
    bool cancelSending(NodeNum, PacketId) override
    {
        cancelCalls++;
        return true;
    }
    bool findInTxQueue(NodeNum, PacketId) override
    {
        findCalls++;
        return false;
    }
    bool removePendingTXPacket(NodeNum, PacketId, uint32_t) override
    {
        removeCalls++;
        return true;
    }
    uint32_t getPacketTime(uint32_t, bool = false) override { return 7; }
    void reset()
    {
        sendCalls = cancelCalls = findCalls = removeCalls = 0;
        failSend = false;
        lastSent = meshtastic_MeshPacket_init_zero;
    }

    bool failSend = false;
    meshtastic_MeshPacket lastSent = meshtastic_MeshPacket_init_zero;
    uint32_t sendCalls = 0;
    uint32_t cancelCalls = 0;
    uint32_t findCalls = 0;
    uint32_t removeCalls = 0;
};

class AuthPipelineRouter : public ReliableRouter
{
  public:
    bool filter(meshtastic_MeshPacket *p) { return ReliableRouter::shouldFilterReceived(p); }
    bool historyContains(const meshtastic_MeshPacket *p) { return wasSeenRecently(p, false); }
    void remember(const meshtastic_MeshPacket *p) { wasSeenRecently(p, true); }
    void forgetRelayer(uint8_t relay, PacketId id, NodeNum from) { removeRelayer(relay, id, from); }
    bool handleUpgrade(meshtastic_MeshPacket *p) { return perhapsHandleUpgradedPacket(p); }
    void addPending(const meshtastic_MeshPacket &p, uint32_t nextTx)
    {
        auto *copy = packetPool.allocCopy(p);
        TEST_ASSERT_NOT_NULL(copy);
        const GlobalPacketId key(copy);
        pending.emplace(key, PendingPacket(copy, NUM_INTERMEDIATE_RETX));
        pending.at(key).nextTxMsec = nextTx;
    }
    uint32_t pendingNextTx(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        return entry ? entry->nextTxMsec : 0;
    }
    uint8_t pendingTotalAttempts(NodeNum from, PacketId id)
    {
        PendingPacket *entry = findPendingPacket(from, id);
        return entry ? entry->initialNumRetransmissions + 1 : 0;
    }
    size_t pendingCount() const { return pending.size(); }
    void clearPending()
    {
        for (auto &entry : pending)
            packetPool.release(entry.second.packet);
        pending.clear();
    }
};

class AuthPipelineRoutingModule : public RoutingModule
{
  public:
    bool sendAckNak(meshtastic_Routing_Error error, NodeNum to, PacketId idFrom, ChannelIndex chIndex, uint8_t hopLimit = 0,
                    bool ackWantsAck = false, const meshtastic_MeshPacket *relaySource = nullptr, bool preserveChannel = false) override
    {
        ackCalls++; // attempts, queued or not
        if (failAckQueue)
            return false; // pool-empty / duty-cycle / queue-full: nothing was queued
        lastAckNak = {error, to, idFrom};
        if (useRealSendAckNak) // follow the answer through sendLocal() to the radio (C37)
            return RoutingModule::sendAckNak(error, to, idFrom, chIndex, hopLimit, ackWantsAck, relaySource, preserveChannel);
        return true;
    }
    uint32_t ackCalls = 0;
    bool failAckQueue = false;
    bool useRealSendAckNak = false;
    struct AckNak {
        meshtastic_Routing_Error error;
        NodeNum to;
        PacketId idFrom;
    } lastAckNak{};
};

class AuthPipelineModule : public SinglePortModule
{
  public:
    AuthPipelineModule() : SinglePortModule("authPipeline", meshtastic_PortNum_POSITION_APP) {}
    ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override
    {
        calls++;
        if (hook)
            hook(); // C40: send from inside module dispatch, so loopback must defer
        lastAckProofStatus = mp.ack_proof_status;
        return ProcessMessage::CONTINUE;
    }
    uint32_t calls = 0;
    void (*hook)() = nullptr;
    meshtastic_MeshPacket_AckProofStatus lastAckProofStatus = meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_ABSENT;
};

class AuthPipelineMqtt : public MQTT
{
  public:
    int queueSize() { return mqttQueue.numUsed(); }
    std::string popTopic()
    {
        std::unique_ptr<QueueEntry> entry(mqttQueue.dequeuePtr(0));
        return entry ? entry->topic : std::string();
    }
    void clearQueue()
    {
        while (QueueEntry *entry = mqttQueue.dequeuePtr(0))
            delete entry;
    }
};

static AuthPipelineRouter *pipelineRouter = nullptr;
static AuthPipelineRadio *pipelineRadio = nullptr;
static AuthPipelineRoutingModule *pipelineRouting = nullptr;
static AuthPipelineModule *pipelineModule = nullptr;
static AuthPipelineMqtt *pipelineMqtt = nullptr;
static MeshService *pipelineService = nullptr;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Build a decoded packet with a deterministic payload of the requested size.
static meshtastic_MeshPacket makeDecoded(NodeNum from, NodeNum to, meshtastic_PortNum port, size_t payloadLen)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = to;
    p.id = 0x12345678;
    p.channel = 0; // primary channel index (perhapsEncode rewrites this to the channel hash)
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = port;
    p.decoded.payload.size = payloadLen;
    for (size_t i = 0; i < payloadLen; i++)
        p.decoded.payload.bytes[i] = (uint8_t)(i & 0xff);
    return p;
}

// Sign a decoded packet with the CryptoEngine's current key - used to simulate a *remote* signer,
// because perhapsEncode only auto-signs packets that originate from us.
static void signWithCurrentKey(meshtastic_MeshPacket *p)
{
    bool ok = crypto->xeddsa_sign(p->from, p->id, p->to, &p->decoded, p->decoded.xeddsa_signature.bytes);
    TEST_ASSERT_TRUE_MESSAGE(ok, "xeddsa_sign failed in test setup");
    p->decoded.xeddsa_signature.size = XEDDSA_SIGNATURE_SIZE;
}

// Encrypt (perhapsEncode) then decrypt+evaluate (perhapsDecode) the same packet in place.
static DecodeState roundTrip(meshtastic_MeshPacket *p)
{
    meshtastic_Routing_Error enc = perhapsEncode(p);
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_NONE, enc, "perhapsEncode did not succeed");
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_MeshPacket_encrypted_tag, p->which_payload_variant,
                              "perhapsEncode left packet unencrypted");
    return perhapsDecode(p);
}

static meshtastic_MeshPacket channelEncode(meshtastic_MeshPacket p)
{
    uint8_t encoded[MAX_LORA_PAYLOAD_LEN + 1] = {};
    const size_t encodedSize = pb_encode_to_bytes(encoded, sizeof(encoded), &meshtastic_Data_msg, &p.decoded);
    TEST_ASSERT_GREATER_THAN(0, encodedSize);
    const int16_t hash = channels.setActiveByIndex(p.channel);
    TEST_ASSERT_GREATER_OR_EQUAL(0, hash);
    crypto->encryptPacket(p.from, p.id, encodedSize, encoded);
    memcpy(p.encrypted.bytes, encoded, encodedSize);
    p.encrypted.size = encodedSize;
    p.channel = hash;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    return p;
}

static meshtastic_MeshPacket makeSignedWirePacket(NodeNum from, NodeNum to, PacketId id, uint8_t hopLimit = 1,
                                                  uint8_t hopStart = 2, uint8_t nextHop = NO_NEXT_HOP_PREFERENCE,
                                                  uint8_t relayNode = 0x33, bool valid = true)
{
    meshtastic_MeshPacket p = makeDecoded(from, to, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    p.id = id;
    p.hop_limit = hopLimit;
    p.hop_start = hopStart;
    p.next_hop = nextHop;
    p.relay_node = relayNode;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    signWithCurrentKey(&p);
    if (!valid)
        p.decoded.xeddsa_signature.bytes[0] ^= 0x80;
    return channelEncode(p);
}

static bool remoteSignerBit()
{
    return nodeInfoLiteHasXeddsaSigned(mockNodeDB->getMeshNode(REMOTE_NODE));
}

static void setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy policy)
{
    config.security.packet_signature_policy = policy;
}

// Size a Data message exactly as the wire encoder would.
static size_t encodedDataSize(const meshtastic_Data *d)
{
    size_t s = 0;
    TEST_ASSERT_TRUE_MESSAGE(pb_get_encoded_size(&s, &meshtastic_Data_msg, d), "pb_get_encoded_size failed");
    return s;
}

// Would this Data still fit a LoRa frame with a 64-byte signature attached? Mirror of the
// production gate in Router.cpp (signedDataFits).
static bool signedEncodingFits(const meshtastic_Data *d)
{
    meshtastic_Data copy = *d;
    copy.xeddsa_signature.size = XEDDSA_SIGNATURE_SIZE;
    return encodedDataSize(&copy) + MESHTASTIC_HEADER_LENGTH <= MAX_LORA_PAYLOAD_LEN;
}

// Switch the primary channel (index 0, default PSK) to AES-CCM, as `use_aead` on a real channel does.
// The default PSK keeps fixupChannel() from clearing the flag again.
static void useAeadPrimaryChannel()
{
    channels.getByIndex(0).settings.use_aead = true;
    channels.onConfigChanged();
    TEST_ASSERT_TRUE_MESSAGE(channels.isAEADEnabled(0), "fixture must leave channel 0 on AES-CCM");
}

// ---------------------------------------------------------------------------
// Unity lifecycle
// ---------------------------------------------------------------------------
void setUp(void)
{
    service = pipelineService;

    // Construct the mock FIRST: the NodeDB constructor can reload persisted state from the
    // host filesystem (portduino VFS) and repopulate the globals - a saved private key
    // re-enables the PKI encrypt path and fails the unicast tests on hosts with leftover prefs.
    mockNodeDB = new MockNodeDB();
    mockNodeDB->clearTestNodes();
#if WARM_NODE_COUNT > 0
    mockNodeDB->warmStore.clear();
#endif
    nodeDB = mockNodeDB;
    // The NodeDB ctor's createNewIdentity() creates TransmitHistory. These tests assume there is none,
    // so the 30-minute NodeInfo send floor stays out of the way: N8-N11 test the 12h reply window
    // alone, and a millis floor would carry a reply stamp from one test into the next.
    delete transmitHistory;
    transmitHistory = nullptr;

    // Clean global config/owner AFTER the ctor; zeroed config => rebroadcast ALL (no KNOWN_ONLY
    // drop) and security.private_key.size == 0 (PKI encrypt path skipped => simple channel crypto).
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    owner = meshtastic_User_init_zero;
    // Default to Balanced, the lowest policy that signs and guards signer identity. Production
    // defaults to COMPATIBLE; tests that cover that mode opt in explicitly.
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_BALANCED);
    myNodeInfo.my_node_num = LOCAL_NODE; // drives isFromUs()/getFrom()/isToUs()

    // Working primary channel with the default PSK so encrypt/decrypt round-trips.
    channels.initDefaults();
    channels.onConfigChanged();

    pipelineRouter->clearPending();
    pipelineRouter->rxDupe = 0;
    pipelineRouter->txRelayCanceled = 0;
    pipelineRadio->reset();
    pipelineRouting->ackCalls = 0;
    pipelineRouting->failAckQueue = false;
    pipelineRouting->useRealSendAckNak = false;
    pipelineModule->calls = 0;
    pipelineModule->hook = nullptr;
    pipelineMqtt->clearQueue();
    while (meshtastic_MeshPacket *queued = pipelineService->getForPhone())
        packetPool.release(queued);
    while (meshtastic_QueueStatus *queued = pipelineService->getQueueStatusForPhone())
        pipelineService->releaseQueueStatusToPool(queued);
    resetRoutingAuthEvaluationCount();
}

// Set while C14's saturated AirTime is installed; see useDutyCycleSaturatedAirTime() below.
static AirTime *c14SavedAirTime = nullptr;

void tearDown(void)
{
    delete mockNodeDB;
    mockNodeDB = nullptr;
    nodeDB = nullptr;

    // Restore globals here, not at the end of a test body: an assertion aborts the body, and these
    // would otherwise leak into every later case. The injected clock is the one the N8-N11
    // suppression-window cases drive; the region and the AirTime swap are C14's duty-cycle setup.
    Time::useRealClock();
    Time::resetMonotonicForTests();
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
    if (c14SavedAirTime) {
        airTime = c14SavedAirTime;
        c14SavedAirTime = nullptr;
    }
}

// ===========================================================================
// Group A - receive-side accept/reject matrix
// ===========================================================================

// A1: valid signature from a node whose key we know -> accepted, marked signed, signer bit learned.
void test_A1_valid_signature_accepted_and_learns_signer(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv); // engine now holds REMOTE's key
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    TEST_ASSERT_FALSE(remoteSignerBit()); // not known as a signer yet

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_TRUE(p.xeddsa_signed);
    TEST_ASSERT_TRUE_MESSAGE(remoteSignerBit(), "verified signature must set the signer bit");
}

// A2: a tampered signature from a known key -> dropped.
void test_A2_bad_signature_dropped(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);
    p.decoded.xeddsa_signature.bytes[0] ^= 0xFF; // corrupt the signature

    TEST_ASSERT_EQUAL(DECODE_SIGNATURE_MISMATCH, roundTrip(&p));
}

// A3: signed packet but we have no key for the sender -> accepted unverified, signer bit NOT set.
void test_A3_signed_no_pubkey_accepted_unverified(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_BALANCED);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE); // node exists, but no public key stored

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_FALSE_MESSAGE(p.xeddsa_signed, "cannot be marked verified without a key");
    TEST_ASSERT_FALSE_MESSAGE(remoteSignerBit(), "must not learn signer without verifying");
}

// A4: Balanced accepts an unsigned broadcast even from a known signer - only Strict drops a packet
// for being unsigned. Firmware before 2.8 strips signatures when relaying, so this is normal
// traffic. It must arrive unmarked, and the signer memory must survive for the identity guard
// (NodeDB::refusesUnsignedIdentity). A reject here means the removed downgrade drop is back.
void test_A4_balanced_accepts_unsigned_broadcast_from_signer(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true); // we've seen this node sign before

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    // from != us, so perhapsEncode leaves it unsigned.

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_FALSE(p.xeddsa_signed);
    TEST_ASSERT_TRUE_MESSAGE(remoteSignerBit(), "an unsigned packet must not erase the signer memory");
}

// A5: no prior knowledge - unsigned small broadcast from a non-signer -> accepted.
void test_A5_unsigned_broadcast_from_nonsigner_accepted(void)
{
    mockNodeDB->addNode(REMOTE_NODE); // signer bit clear

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// A6: unsigned UNICAST from a known signer -> accepted (unicasts are never signed).
void test_A6_unsigned_unicast_from_signer_accepted(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);

    // Unicast to us; PRIVATE_APP avoids the unrelated legacy-DM rejection for TEXT_MESSAGE_APP.
    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_PRIVATE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
}

void test_A10_compatible_accepts_unsigned_broadcast_from_signer(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
}

void test_A11_strict_rejects_unsigned_all_portnums_destinations_and_sizes(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    const meshtastic_PortNum ports[] = {
        meshtastic_PortNum_TEXT_MESSAGE_APP, meshtastic_PortNum_POSITION_APP, meshtastic_PortNum_TELEMETRY_APP,
        meshtastic_PortNum_NODEINFO_APP,     meshtastic_PortNum_WAYPOINT_APP,
    };
    for (const auto port : ports) {
        meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, port, SMALL_PAYLOAD);
        TEST_ASSERT_EQUAL(DECODE_POLICY_REJECT, roundTrip(&p));
    }

    meshtastic_MeshPacket unicast = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_POLICY_REJECT, roundTrip(&unicast));

    meshtastic_MeshPacket oversized =
        makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, OVERSIZED_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_POLICY_REJECT, roundTrip(&oversized));
}

void test_A12_strict_rejects_signed_packet_without_key(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);
    TEST_ASSERT_EQUAL(DECODE_POLICY_REJECT, roundTrip(&p));
}

void test_A13_strict_accepts_locally_authenticated_pki_packet(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);

    meshtastic_Data data = meshtastic_Data_init_zero;
    data.portnum = meshtastic_PortNum_PRIVATE_APP;
    data.payload.size = SMALL_PAYLOAD;
    memset(data.payload.bytes, 0x5A, data.payload.size);
    uint8_t plaintext[MAX_LORA_PAYLOAD_LEN + 1] = {};
    const size_t plaintextSize = pb_encode_to_bytes(plaintext, sizeof(plaintext), &meshtastic_Data_msg, &data);
    TEST_ASSERT_GREATER_THAN(0, plaintextSize);

    meshtastic_NodeInfoLite_public_key_t localKey = {32, {0}};
    memcpy(localKey.bytes, localPub, sizeof(localPub));
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = REMOTE_NODE;
    p.to = LOCAL_NODE;
    p.id = 0x0CC01234;
    p.channel = 0;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    crypto->setDHPrivateKey(remotePriv);
    TEST_ASSERT_TRUE(crypto->encryptCurve25519(p.to, p.from, localKey, p.id, plaintextSize, plaintext, p.encrypted.bytes));
    p.encrypted.size = plaintextSize + MESHTASTIC_PKC_OVERHEAD;

    // Only the receiver's private key can establish the local pki_encrypted authentication marker.
    crypto->setDHPrivateKey(localPriv);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, perhapsDecode(&p));
    TEST_ASSERT_TRUE(p.pki_encrypted);
    TEST_ASSERT_EQUAL(meshtastic_PortNum_PRIVATE_APP, p.decoded.portnum);
}

void test_A13b_strict_rejects_spoofed_pki_flag_on_encrypted_ingress(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, perhapsEncode(&p));
    p.pki_encrypted = true;
    p.public_key.size = 32;
    memset(p.public_key.bytes, 0xAB, p.public_key.size);

    TEST_ASSERT_EQUAL(DECODE_POLICY_REJECT, perhapsDecode(&p));
    TEST_ASSERT_FALSE(p.pki_encrypted);
    TEST_ASSERT_EQUAL(0, p.public_key.size);
}

void test_A14_strict_bootstraps_identity_bound_signed_nodeinfo(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    const NodeNum signer = crc32Buffer(pub, sizeof(pub));

    meshtastic_User user = meshtastic_User_init_zero;
    user.public_key.size = sizeof(pub);
    memcpy(user.public_key.bytes, pub, sizeof(pub));
    meshtastic_MeshPacket p = makeDecoded(signer, NODENUM_BROADCAST, meshtastic_PortNum_NODEINFO_APP, 0);
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_User_msg, &user);
    signWithCurrentKey(&p);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    const meshtastic_NodeInfoLite *node = mockNodeDB->getMeshNode(signer);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pub, node->public_key.bytes, sizeof(pub));
    TEST_ASSERT_TRUE(p.xeddsa_signed);
}

void test_A15_strict_rejects_nodeinfo_key_without_identity_binding(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);

    meshtastic_User user = meshtastic_User_init_zero;
    user.public_key.size = sizeof(pub);
    memcpy(user.public_key.bytes, pub, sizeof(pub));
    meshtastic_MeshPacket p =
        makeDecoded(crc32Buffer(pub, sizeof(pub)) ^ 1, NODENUM_BROADCAST, meshtastic_PortNum_NODEINFO_APP, 0);
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_User_msg, &user);
    signWithCurrentKey(&p);

    TEST_ASSERT_EQUAL(DECODE_SIGNATURE_MISMATCH, roundTrip(&p));
    TEST_ASSERT_NULL(mockNodeDB->getMeshNode(p.from));
}

void test_A16_compatible_rejects_invalid_first_contact_nodeinfo(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);

    meshtastic_User user = meshtastic_User_init_zero;
    user.public_key.size = sizeof(pub);
    memcpy(user.public_key.bytes, pub, sizeof(pub));
    meshtastic_MeshPacket p =
        makeDecoded(crc32Buffer(pub, sizeof(pub)) ^ 1, NODENUM_BROADCAST, meshtastic_PortNum_NODEINFO_APP, 0);
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_User_msg, &user);
    signWithCurrentKey(&p);

    TEST_ASSERT_EQUAL(DECODE_SIGNATURE_MISMATCH, roundTrip(&p));
}

#if WARM_NODE_COUNT > 0
void test_A17_strict_verifies_signer_from_warm_key_store(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    TEST_ASSERT_TRUE(mockNodeDB->warmStore.absorb(REMOTE_NODE, 1, pub));
    TEST_ASSERT_NULL(mockNodeDB->getMeshNode(REMOTE_NODE));

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_TRUE(p.xeddsa_signed);
    const meshtastic_NodeInfoLite *rehydrated = mockNodeDB->getMeshNode(REMOTE_NODE);
    TEST_ASSERT_NOT_NULL_MESSAGE(rehydrated, "verified warm signer must be re-admitted to the hot store");
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pub, rehydrated->public_key.bytes, sizeof(pub));
    TEST_ASSERT_TRUE_MESSAGE(nodeInfoLiteHasXeddsaSigned(rehydrated), "re-admitted signer must retain its signer memory");

    // Model its next hot-store eviction and prove Balanced still remembers the signer - so it keeps
    // refusing unsigned identity updates - without allocating a hot node merely to ask.
    // Mirror what NodeDB eviction actually stores for a signer: warmProtectedCategory() yields
    // XeddsaSigner *and* the dedicated warm signer bit is set from nodeInfoLiteHasXeddsaSigned().
    // isKnownXeddsaSigner() reads that signer bit, not the protected category.
    TEST_ASSERT_TRUE(mockNodeDB->warmStore.absorb(REMOTE_NODE, 2, pub, meshtastic_Config_DeviceConfig_Role_CLIENT,
                                                  static_cast<uint8_t>(WarmProtected::XeddsaSigner), /*signer=*/true));
    mockNodeDB->clearTestNodes();
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_BALANCED);
    TEST_ASSERT_TRUE_MESSAGE(mockNodeDB->refusesUnsignedIdentity(REMOTE_NODE, 0, false),
                             "Balanced signer memory must survive repeated hot-store eviction");
    TEST_ASSERT_NULL_MESSAGE(mockNodeDB->getMeshNode(REMOTE_NODE), "asking must not allocate a hot node");
}
#endif

// A18-A20: an AES-CCM channel overrides the signature policy. Its packets are never signed (B19),
// and the CCM tag already authenticates them, so Strict must not drop them for lacking a
// signature - otherwise Strict and a CCM channel could not be used together at all. A bad
// signature is still dropped there, as in every mode.

// A18: Strict accepts an unsigned packet on a CCM channel.
void test_A18_strict_accepts_unsigned_on_aead_channel(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    useAeadPrimaryChannel();
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// A19: Strict accepts a signature it cannot verify on a CCM channel - an older node still signs
// there, and its key may not be known yet. Off a CCM channel A12 drops the same packet.
void test_A19_strict_accepts_unverifiable_signature_on_aead_channel(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    useAeadPrimaryChannel();
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv); // signing key the receiver does not hold

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_FALSE_MESSAGE(p.xeddsa_signed, "cannot be marked verified without a key");
}

// A20: a bad signature is dropped on a CCM channel too: the override relaxes what must be signed,
// not what a signature that is present must prove.
void test_A20_bad_signature_dropped_on_aead_channel(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    useAeadPrimaryChannel();
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);
    p.decoded.xeddsa_signature.bytes[0] ^= 0xFF;

    TEST_ASSERT_EQUAL(DECODE_SIGNATURE_MISMATCH, roundTrip(&p));
}

// A21-A23: a signed NodeInfo verified against a key we already store must be internally
// consistent - it claims the key that signed it, and that key hashes to the sender's node number,
// as first contact already requires (A14/A15). Without this, a valid signature would vouch for a
// NodeInfo advertising someone else's key, or a key planted on trust under the wrong node number
// could keep proving itself with fresh signatures.

// Encode a NodeInfo from `from` advertising `advertised`, signed with the engine's current key.
static meshtastic_MeshPacket makeSignedNodeInfo(NodeNum from, const uint8_t *advertised)
{
    meshtastic_User user = meshtastic_User_init_zero;
    user.public_key.size = 32;
    memcpy(user.public_key.bytes, advertised, 32);
    meshtastic_MeshPacket p = makeDecoded(from, LOCAL_NODE, meshtastic_PortNum_NODEINFO_APP, 0);
    p.decoded.request_id = 0x5EED0002; // shaped as a reply to our request
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_User_msg, &user);
    signWithCurrentKey(&p);
    return p;
}

// A21: signed by the stored key, but advertising a different key -> dropped, signer not learned.
void test_A21_signed_nodeinfo_advertising_another_key_dropped(void)
{
    uint8_t otherPub[32], otherPriv[32], pub[32], priv[32];
    crypto->generateKeyPair(otherPub, otherPriv);
    crypto->generateKeyPair(pub, priv); // generated last, so the engine signs with this one
    const NodeNum signer = crc32Buffer(pub, sizeof(pub));
    mockNodeDB->addNode(signer);
    mockNodeDB->setPublicKey(signer, pub);

    meshtastic_MeshPacket p = makeSignedNodeInfo(signer, otherPub);

    TEST_ASSERT_EQUAL(DECODE_SIGNATURE_MISMATCH, roundTrip(&p));
    TEST_ASSERT_FALSE(nodeInfoLiteHasXeddsaSigned(mockNodeDB->getMeshNode(signer)));
}

// A22: advertising the stored key that signed it, but that key does not hash to the sender -> a key
// planted on trust under the wrong node number, dropped.
void test_A22_signed_nodeinfo_with_unbound_stored_key_dropped(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE); // REMOTE_NODE is not crc32(pub)
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeSignedNodeInfo(REMOTE_NODE, pub);

    TEST_ASSERT_EQUAL(DECODE_SIGNATURE_MISMATCH, roundTrip(&p));
    TEST_ASSERT_FALSE(remoteSignerBit());
}

// A23: control - the consistent reply is accepted and marked signed.
void test_A23_consistent_signed_nodeinfo_reply_accepted(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    const NodeNum signer = crc32Buffer(pub, sizeof(pub));
    mockNodeDB->addNode(signer);
    mockNodeDB->setPublicKey(signer, pub);

    meshtastic_MeshPacket p = makeSignedNodeInfo(signer, pub);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_TRUE(p.xeddsa_signed);
}

// A24-A26: Strict does not drop acks or traceroutes. An ack carries its own proof (AckProof.h),
// and a traceroute is rewritten at every hop so it can never carry a valid signature. If A24 fails,
// a Strict node never sees an ack and retransmits every reliable packet to exhaustion; if A25
// fails, traceroutes through or to a Strict node stop working.

// A24: an unsigned ack reaches a Strict node.
void test_A24_strict_accepts_unsigned_ack(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket ack = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    ack.decoded.request_id = 0xACC0FFEE;

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&ack));
    TEST_ASSERT_FALSE(ack.xeddsa_signed);
}

// A25: unsigned traceroute requests and replies reach a Strict node.
void test_A25_strict_accepts_unsigned_traceroute(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket request = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_TRACEROUTE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&request));

    meshtastic_MeshPacket reply = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_TRACEROUTE_APP, SMALL_PAYLOAD);
    reply.decoded.request_id = 0x7AACE001;
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&reply));
}

// A27: Strict accepts an unsigned key verification message. The bootstrap messages (M1/M2) go out
// channel-encrypted precisely because the peer's key is not known yet, so they cannot carry a
// signature the receiver could verify; the handshake is authenticated by the security number the
// users exchange, which hash1 binds to both keys. If this fails, two Strict nodes that do not
// already hold each other's keys can never run key verification.
void test_A27_strict_accepts_unsigned_key_verification(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_KEY_VERIFICATION_APP, SMALL_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// A26: a signature on a traceroute is ignored rather than verified. Older firmware signed some
// traceroutes, and after one relay rewrote them those signatures no longer verify; dropping them as
// bad signatures would cut those traceroutes off. The packet is accepted but never marked signed.
void test_A26_traceroute_signature_ignored(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_TRACEROUTE_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);
    p.decoded.payload.bytes[0] ^= 0xFF; // a relay rewrote the route after it was signed

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// ===========================================================================
// Group B - send-side signing policy (perhapsEncode)
// ===========================================================================

// B1: our own small broadcast is auto-signed (and verifies on the way back in).
void test_B1_local_broadcast_is_signed(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv); // engine signs with this; store the matching pubkey for us
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_EQUAL_MESSAGE(XEDDSA_SIGNATURE_SIZE, p.decoded.xeddsa_signature.size, "broadcast should be auto-signed");
    TEST_ASSERT_TRUE(p.xeddsa_signed);
}

// B2: preserve the existing wire behavior: a non-PKI unicast is not signed, other than the NodeInfo
// and position unicasts B21/B23 pin.
void test_B2_local_unicast_not_signed(void)
{
    mockNodeDB->addNode(REMOTE_NODE);

    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_PRIVATE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_EQUAL_MESSAGE(0, p.decoded.xeddsa_signature.size, "unicast must remain unsigned");
}

// B3: our own oversized broadcast is NOT signed (signature wouldn't fit).
void test_B3_local_oversized_broadcast_not_signed(void)
{
    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, OVERSIZED_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_EQUAL_MESSAGE(0, p.decoded.xeddsa_signature.size, "oversized broadcast must not be signed");
}

// B4: F2 regression sweep - every broadcast payload size that fits a LoRa frame unsigned must
// still be deliverable: signing steps aside exactly when the signed encoding stops fitting,
// never producing TOO_LARGE (the old heuristic dead-banded payloads 167-168). Because the first
// verified packet sets our signer bit in the mock DB, the later unsigned sizes also prove an
// unsigned packet from a known signer is still accepted under Balanced.
void test_B4_all_broadcast_sizes_deliverable_no_deadband(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);

    bool sawSigned = false, sawUnsigned = false;
    for (size_t n = 1; n <= 232; n++) {
        char msg[32];
        snprintf(msg, sizeof(msg), "payload size %u", (unsigned)n);

        meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, n);
        TEST_ASSERT_EQUAL_MESSAGE(DECODE_SUCCESS, roundTrip(&p), msg);

        // Exact oracle: signed iff the signed encoding fits the frame. signedEncodingFits() forces
        // the signature size itself, so it reads the same whether or not p.decoded came back signed.
        const bool isSigned = p.decoded.xeddsa_signature.size == XEDDSA_SIGNATURE_SIZE;
        TEST_ASSERT_EQUAL_MESSAGE(signedEncodingFits(&p.decoded), isSigned, msg);

        if (isSigned) {
            TEST_ASSERT_FALSE_MESSAGE(sawUnsigned, msg);    // monotonic: once too big, never signed again
            TEST_ASSERT_TRUE_MESSAGE(p.xeddsa_signed, msg); // and it verified on the way back in
            sawSigned = true;
        } else {
            sawUnsigned = true;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(sawSigned, "sweep never produced a signed packet");
    TEST_ASSERT_TRUE_MESSAGE(sawUnsigned, "sweep never crossed the fit boundary");
}

// B5: a client-preset signature on a packet outside the existing broadcast sign class is discarded.
void test_B5_preset_signature_on_local_packet_cleared(void)
{
    mockNodeDB->addNode(REMOTE_NODE);

    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_PRIVATE_APP, SMALL_PAYLOAD);
    p.decoded.xeddsa_signature.size = XEDDSA_SIGNATURE_SIZE;
    memset(p.decoded.xeddsa_signature.bytes, 0xAB, XEDDSA_SIGNATURE_SIZE);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_EQUAL_MESSAGE(0, p.decoded.xeddsa_signature.size, "preset signature must be discarded on unicast");
}

// B6: the exact-fit gate tracks Data *shape*, not just payload size. A tapback-style broadcast
// (want_response + reply_id + emoji) carries extra wire bytes that shift the fit boundary; the
// sweep proves no dead band exists for that shape either, and - once the signer bit is learned -
// that its unsigned sizes are still accepted. Window
// straddles this shape's boundary; capped at 200 so even the unsigned rich encoding stays well
// inside the frame (at n=221 it first hits the pre-existing, signing-unrelated TOO_LARGE).
void test_B6_rich_shape_sweep_no_deadband(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);

    bool sawSigned = false, sawUnsigned = false;
    for (size_t n = 100; n <= 200; n++) {
        char msg[32];
        snprintf(msg, sizeof(msg), "payload size %u", (unsigned)n);

        meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, n);
        p.decoded.want_response = true;
        p.decoded.reply_id = 0x11223344;
        p.decoded.emoji = 1;
        TEST_ASSERT_EQUAL_MESSAGE(DECODE_SUCCESS, roundTrip(&p), msg);

        const bool isSigned = p.decoded.xeddsa_signature.size == XEDDSA_SIGNATURE_SIZE;
        TEST_ASSERT_EQUAL_MESSAGE(signedEncodingFits(&p.decoded), isSigned, msg);

        if (isSigned) {
            TEST_ASSERT_FALSE_MESSAGE(sawUnsigned, msg);
            TEST_ASSERT_TRUE_MESSAGE(p.xeddsa_signed, msg);
            sawSigned = true;
        } else {
            sawUnsigned = true;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(sawSigned, "rich sweep never produced a signed packet");
    TEST_ASSERT_TRUE_MESSAGE(sawUnsigned, "rich sweep never crossed the fit boundary");
}

void test_B7_infrastructure_port_signing_matrix(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);

    const meshtastic_PortNum ports[] = {
        meshtastic_PortNum_NODEINFO_APP,
        meshtastic_PortNum_ROUTING_APP,
        meshtastic_PortNum_TRACEROUTE_APP,
        meshtastic_PortNum_POSITION_APP,
    };
    for (const auto port : ports) {
        // A traceroute is never signed: every hop rewrites it (B22).
        const size_t broadcastExpected = port == meshtastic_PortNum_TRACEROUTE_APP ? 0 : XEDDSA_SIGNATURE_SIZE;
        meshtastic_MeshPacket broadcast = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, port, SMALL_PAYLOAD);
        TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&broadcast));
        TEST_ASSERT_EQUAL_MESSAGE(broadcastExpected, broadcast.decoded.xeddsa_signature.size,
                                  "signable infrastructure broadcast must be signed, traceroute never");

        // NodeInfo and position are signed even when unicast (B21, B23); acks and traceroutes are not.
        meshtastic_MeshPacket unicast = makeDecoded(LOCAL_NODE, REMOTE_NODE, port, SMALL_PAYLOAD);
        TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&unicast));
        const bool signedPort = port == meshtastic_PortNum_NODEINFO_APP || port == meshtastic_PortNum_POSITION_APP;
        TEST_ASSERT_EQUAL_MESSAGE(signedPort ? XEDDSA_SIGNATURE_SIZE : 0, unicast.decoded.xeddsa_signature.size,
                                  "only NodeInfo and position may be signed among infrastructure unicasts");
    }
}

void test_B8_licensed_broadcast_and_unicast_are_signed(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);
    owner.is_licensed = true;
    channels.ensureLicensedOperation();

    meshtastic_MeshPacket broadcast =
        makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&broadcast));
    TEST_ASSERT_EQUAL(XEDDSA_SIGNATURE_SIZE, broadcast.decoded.xeddsa_signature.size);
    TEST_ASSERT_TRUE(broadcast.xeddsa_signed);

    meshtastic_MeshPacket direct = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&direct));
    TEST_ASSERT_EQUAL(XEDDSA_SIGNATURE_SIZE, direct.decoded.xeddsa_signature.size);
    TEST_ASSERT_TRUE(direct.xeddsa_signed);
}

void test_B9_licensed_unicast_never_uses_pki_encryption(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    memcpy(config.security.private_key.bytes, localPriv, sizeof(localPriv));
    config.security.private_key.size = sizeof(localPriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);
    crypto->setDHPrivateKey(localPriv);

    owner.is_licensed = true;
    channels.ensureLicensedOperation();
    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, perhapsEncode(&p));
    TEST_ASSERT_FALSE(p.pki_encrypted);
    meshtastic_Data plaintext = meshtastic_Data_init_zero;
    TEST_ASSERT_TRUE(pb_decode_from_bytes(p.encrypted.bytes, p.encrypted.size, &meshtastic_Data_msg, &plaintext));
    TEST_ASSERT_EQUAL(XEDDSA_SIGNATURE_SIZE, plaintext.xeddsa_signature.size);
}

void test_B10_licensed_oversized_unicast_remains_unsigned(void)
{
    owner.is_licensed = true;
    channels.ensureLicensedOperation();
    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, OVERSIZED_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_EQUAL(0, p.decoded.xeddsa_signature.size);
}

void test_B11_normal_unicast_still_uses_pki(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);
    memcpy(config.security.private_key.bytes, localPriv, sizeof(localPriv));
    config.security.private_key.size = sizeof(localPriv);
    crypto->setDHPrivateKey(localPriv);

    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, perhapsEncode(&p));
    TEST_ASSERT_TRUE(p.pki_encrypted);

    myNodeInfo.my_node_num = REMOTE_NODE;
    crypto->setDHPrivateKey(remotePriv);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, perhapsDecode(&p));
    TEST_ASSERT_TRUE(p.pki_encrypted);
    TEST_ASSERT_EQUAL(0, p.decoded.xeddsa_signature.size);
}

void test_B12_licensed_receiver_does_not_decrypt_pki(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);
    memcpy(config.security.private_key.bytes, localPriv, sizeof(localPriv));
    config.security.private_key.size = sizeof(localPriv);
    crypto->setDHPrivateKey(localPriv);

    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, perhapsEncode(&p));
    TEST_ASSERT_TRUE(p.pki_encrypted);

    owner.is_licensed = true;
    channels.ensureLicensedOperation();
    myNodeInfo.my_node_num = REMOTE_NODE;
    crypto->setDHPrivateKey(remotePriv);
    TEST_ASSERT_EQUAL(DECODE_FAILURE, perhapsDecode(&p));
}

void test_B13_licensed_port_and_destination_signing_matrix(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);
    owner.is_licensed = true;
    channels.ensureLicensedOperation();

    const meshtastic_PortNum ports[] = {
        meshtastic_PortNum_TEXT_MESSAGE_APP, meshtastic_PortNum_POSITION_APP, meshtastic_PortNum_TELEMETRY_APP,
        meshtastic_PortNum_ROUTING_APP,      meshtastic_PortNum_NODEINFO_APP,
    };
    const NodeNum destinations[] = {NODENUM_BROADCAST, REMOTE_NODE};
    for (const auto port : ports) {
        for (const auto destination : destinations) {
            meshtastic_MeshPacket packet = makeDecoded(LOCAL_NODE, destination, port, SMALL_PAYLOAD);
            TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&packet));
            // A ham ack is not signed: it carries an ack proof instead (B24). A routing broadcast is
            // signed like any other broadcast.
            const bool hamAck = port == meshtastic_PortNum_ROUTING_APP && destination != NODENUM_BROADCAST;
            TEST_ASSERT_EQUAL_MESSAGE(hamAck ? 0 : XEDDSA_SIGNATURE_SIZE, packet.decoded.xeddsa_signature.size,
                                      hamAck ? "a ham ack must not be signed" : "ham must sign this packet");
            TEST_ASSERT_EQUAL(!hamAck, packet.xeddsa_signed);
            TEST_ASSERT_FALSE(packet.pki_encrypted);
        }
    }
}

// B14: PKI needs only the two keys, so a DM can arrive over a channel we do not carry. Its ack is a
// ROUTING packet, which is PKC-excluded, so it would be channel-encoded and die with NO_CHANNEL -
// and the sender would then retransmit to exhaustion for a message that WAS delivered. Fall back to
// PKC for exactly that case.
void test_B14_ack_with_no_usable_channel_falls_back_to_pkc(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);
    memcpy(config.security.private_key.bytes, localPriv, sizeof(localPriv));
    config.security.private_key.size = sizeof(localPriv);
    crypto->setDHPrivateKey(localPriv);

    // A secondary channel index that does not resolve - otherwise the test proves nothing.
    const ChannelIndex deadChannel = 1;
    TEST_ASSERT_LESS_THAN_MESSAGE(0, channels.getHash(deadChannel), "test needs an unusable channel index");

    meshtastic_MeshPacket ack = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    ack.decoded.request_id = 0xFEED5150;
    ack.channel = deadChannel;

    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_NONE, perhapsEncode(&ack),
                              "ack on an unusable channel must not fail to send");
    TEST_ASSERT_TRUE_MESSAGE(ack.pki_encrypted, "it must have gone out over PKC");
}

// The fallback must not paper over a genuinely unsendable ack: with no key for the destination there
// is nothing to encrypt to, and NO_CHANNEL is still the honest answer.
void test_B15_ack_with_no_channel_and_no_key_still_fails(void)
{
    uint8_t localPub[32], localPriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    memcpy(config.security.private_key.bytes, localPriv, sizeof(localPriv));
    config.security.private_key.size = sizeof(localPriv);
    crypto->setDHPrivateKey(localPriv);
    // REMOTE_NODE deliberately absent from the DB, so we hold no key for it.

    const ChannelIndex deadChannel = 1;
    TEST_ASSERT_LESS_THAN(0, channels.getHash(deadChannel));

    meshtastic_MeshPacket ack = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    ack.decoded.request_id = 0xFEED5150;
    ack.channel = deadChannel;

    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_NO_CHANNEL, perhapsEncode(&ack),
                              "without a destination key the ack is genuinely unsendable");
}

// The fallback is scoped to acks: a non-ROUTING unicast on an unusable channel still fails, so this
// does not quietly turn every channel-less packet into a PKC packet.
void test_B16_non_ack_on_unusable_channel_still_fails(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);
    memcpy(config.security.private_key.bytes, localPriv, sizeof(localPriv));
    config.security.private_key.size = sizeof(localPriv);
    crypto->setDHPrivateKey(localPriv);

    const ChannelIndex deadChannel = 1;
    TEST_ASSERT_LESS_THAN(0, channels.getHash(deadChannel));

    // TRACEROUTE is PKC-excluded like ROUTING, but carries no request_id and is not an ack.
    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TRACEROUTE_APP, SMALL_PAYLOAD);
    p.channel = deadChannel;

    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_NO_CHANNEL, perhapsEncode(&p), "the PKC fallback must apply to acks only");
}

// A ROUTING packet on a channel that DOES resolve keeps taking the channel path, so relays retain
// the readable acks they use for next-hop learning and retransmission cancel.
void test_B17_ack_on_a_usable_channel_stays_on_the_channel(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);
    memcpy(config.security.private_key.bytes, localPriv, sizeof(localPriv));
    config.security.private_key.size = sizeof(localPriv);
    crypto->setDHPrivateKey(localPriv);

    meshtastic_MeshPacket ack = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    ack.decoded.request_id = 0xFEED5150;
    ack.channel = 0; // the primary, which initDefaults() made usable

    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, perhapsEncode(&ack));
    TEST_ASSERT_FALSE_MESSAGE(ack.pki_encrypted, "a sendable ack must stay readable to relays");
}

// B18: Compatible never signs. It is the default, and a signature costs 66 bytes of airtime on
// every broadcast - the overhead a crowded mesh cannot afford - for receivers that by default do
// not require one. A signature here means Compatible started paying that cost again.
void test_B18_compatible_does_not_sign(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
    TEST_ASSERT_EQUAL_MESSAGE(0, p.decoded.xeddsa_signature.size, "Compatible must not sign");
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// B19: an AES-CCM channel is never signed, under any policy: its 12-byte tag already authenticates
// the packet, so a signature would only spend 66 bytes. A18 is the receive-side half: Strict
// accepts these unsigned packets.
void test_B19_aead_channel_broadcast_not_signed(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);
    useAeadPrimaryChannel();

    const meshtastic_Config_SecurityConfig_PacketSignaturePolicy signingPolicies[] = {
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_BALANCED,
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT,
    };
    for (const auto policy : signingPolicies) {
        setPolicy(policy);
        meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
        TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&p));
        TEST_ASSERT_EQUAL_MESSAGE(0, p.decoded.xeddsa_signature.size, "an AES-CCM channel must not be signed");
    }
}

// B21: a unicast NodeInfo - a request or a reply - carries the key the peer will use for PKI, so
// Balanced and Strict sign it like a broadcast. That lets a Strict node learn a new peer's key from
// a reply, which it would otherwise drop, and lets first contact verify the key. Compatible still
// signs nothing (B18). If the Strict assertion fails, Strict nodes can no longer exchange keys on
// request; if the Compatible one fails, Compatible pays for signatures again.
void test_B21_unicast_nodeinfo_signing_follows_policy(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);

    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket strictReply = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_NODEINFO_APP, SMALL_PAYLOAD);
    strictReply.decoded.request_id = 0x5EED0001;
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&strictReply));
    TEST_ASSERT_EQUAL_MESSAGE(XEDDSA_SIGNATURE_SIZE, strictReply.decoded.xeddsa_signature.size,
                              "Strict must sign a NodeInfo reply");
    TEST_ASSERT_TRUE(strictReply.xeddsa_signed);

    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    meshtastic_MeshPacket compatibleReply = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_NODEINFO_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&compatibleReply));
    TEST_ASSERT_EQUAL_MESSAGE(0, compatibleReply.decoded.xeddsa_signature.size, "Compatible must not sign a NodeInfo reply");
}

// B23: a unicast position - a "request position" or the reply to one - is PKI-excluded, so a
// signature is its only authentication. Balanced and Strict sign it, and a Strict receiver accepts
// it; Compatible signs nothing. If the Strict half fails, position requests to or from a Strict node
// stop working; if the Compatible half fails, Compatible pays for signatures again.
void test_B23_unicast_position_signing_follows_policy(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);

    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket strictReply = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    strictReply.decoded.request_id = 0x5EED0003;
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&strictReply));
    TEST_ASSERT_EQUAL_MESSAGE(XEDDSA_SIGNATURE_SIZE, strictReply.decoded.xeddsa_signature.size,
                              "Strict must sign a position reply");
    TEST_ASSERT_TRUE(strictReply.xeddsa_signed);

    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    meshtastic_MeshPacket compatibleReply = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&compatibleReply));
    TEST_ASSERT_EQUAL_MESSAGE(0, compatibleReply.decoded.xeddsa_signature.size, "Compatible must not sign a position reply");
}

// B22: a traceroute is never signed, under any policy and in ham mode, where every other unicast is.
// Each relay rewrites the route, so a signature would be invalid from the second hop on - and a bad
// signature drops the packet in every mode, which would cut every traceroute off after one hop.
void test_B22_traceroute_never_signed(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);

    meshtastic_MeshPacket broadcast =
        makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TRACEROUTE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&broadcast));
    TEST_ASSERT_EQUAL_MESSAGE(0, broadcast.decoded.xeddsa_signature.size, "a traceroute broadcast must not be signed");

    owner.is_licensed = true;
    channels.ensureLicensedOperation();
    meshtastic_MeshPacket hamUnicast = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TRACEROUTE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&hamUnicast));
    TEST_ASSERT_EQUAL_MESSAGE(0, hamUnicast.decoded.xeddsa_signature.size, "a ham traceroute must not be signed");
}

// B24: ham mode authenticates an ack the way regular mode does, with the ack proof, not a signature.
// Pins both halves: the ack goes out unsigned (a 66-byte signature would cost more than the ~10-byte
// proof, and a Strict peer that lacks our key would drop a signature it cannot check, retransmitting
// to exhaustion), and the proof is still attached, because it needs only the two keys, not PKI.
// Guards against ham mode drifting back to signing acks, or losing its delivery receipt.
void test_B24_licensed_ack_carries_proof_not_signature(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);
    memcpy(config.security.private_key.bytes, localPriv, sizeof(localPriv));
    config.security.private_key.size = sizeof(localPriv);
    crypto->setDHPrivateKey(localPriv);
    owner.is_licensed = true;
    channels.ensureLicensedOperation();

    meshtastic_MeshPacket ack = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_ROUTING_APP, 0);
    ack.decoded.request_id = 0xB2400024;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    routing.error_reason = meshtastic_Routing_Error_NONE;
    ack.decoded.payload.size =
        pb_encode_to_bytes(ack.decoded.payload.bytes, sizeof(ack.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
    TEST_ASSERT_GREATER_THAN(0, ack.decoded.payload.size);
    ackProofAttach(&ack);

    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&ack));
    TEST_ASSERT_EQUAL_MESSAGE(0, ack.decoded.xeddsa_signature.size, "a ham ack must not be signed");
    TEST_ASSERT_FALSE(ack.pki_encrypted);

    // The peer verifies the proof under our key, as ReliableRouter does when the ack arrives.
    myNodeInfo.my_node_num = REMOTE_NODE;
    crypto->setDHPrivateKey(remotePriv);
    TEST_ASSERT_EQUAL_MESSAGE((int)AckProofResult::VALID, (int)ackProofVerifyWithKey(&ack, ack.decoded.request_id, localPub),
                              "a ham ack must carry a valid ack proof");
}

// B20: ham mode follows the policy like any other node. B8 pins that a licensed node signs
// broadcasts and unicasts under Balanced; under Compatible it signs neither.
void test_B20_licensed_compatible_does_not_sign(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, pub);
    owner.is_licensed = true;
    channels.ensureLicensedOperation();

    meshtastic_MeshPacket broadcast =
        makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&broadcast));
    TEST_ASSERT_EQUAL(0, broadcast.decoded.xeddsa_signature.size);

    meshtastic_MeshPacket direct = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    TEST_ASSERT_EQUAL(DECODE_SUCCESS, roundTrip(&direct));
    TEST_ASSERT_EQUAL(0, direct.decoded.xeddsa_signature.size);
}

// ===========================================================================
// Group C - routing pipeline and NodeInfo authentication ordering
// ===========================================================================

class NodeInfoTestShim : public NodeInfoModule
{
  public:
    using MeshModule::currentRequest; // allocReply() only suppresses while a request is in flight
    using NodeInfoModule::allocReply;
    using NodeInfoModule::handleReceivedProtobuf;
};

static meshtastic_MeshPacket makeNodeInfoPacket(bool signed_)
{
    meshtastic_MeshPacket mp = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_NODEINFO_APP, SMALL_PAYLOAD);
    mp.xeddsa_signed = signed_;
    return mp;
}

void test_N1_unsigned_nodeinfo_from_signer_dropped(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeNodeInfoPacket(false);
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;

    TEST_ASSERT_TRUE_MESSAGE(shim.handleReceivedProtobuf(mp, &user), "unsigned NodeInfo from signer must be dropped");
}

void test_N2_signed_nodeinfo_from_signer_not_dropped(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeNodeInfoPacket(true);
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;

    TEST_ASSERT_FALSE(shim.handleReceivedProtobuf(mp, &user));
}

void test_N3_unsigned_nodeinfo_from_nonsigner_not_dropped(void)
{
    mockNodeDB->addNode(REMOTE_NODE);

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeNodeInfoPacket(false);
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;

    TEST_ASSERT_FALSE(shim.handleReceivedProtobuf(mp, &user));
}

// N12-N13: N1's refusal of an unsigned NodeInfo broadcast from a known signer applies under
// Balanced and Strict only. Compatible accepts it, because firmware before 2.8 strips signatures
// when relaying; refusing there would freeze every signer's name behind an older relay.
void test_N12_compatible_unsigned_nodeinfo_from_signer_not_dropped(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);
    mockNodeDB->setLongName(REMOTE_NODE, "Genuine");

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeNodeInfoPacket(false);
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;
    strcpy(user.long_name, "Renamed");

    TEST_ASSERT_FALSE_MESSAGE(shim.handleReceivedProtobuf(mp, &user), "Compatible must accept unsigned NodeInfo");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Renamed", mockNodeDB->longName(REMOTE_NODE), "Compatible must apply the update");
}

// N13: an AES-CCM channel overrides the policy: its packets are never signed and its tag
// authenticates them, so even under Balanced an unsigned NodeInfo heard there updates a signer.
// If this fails, a node's name freezes as soon as it talks only on a CCM channel.
void test_N13_unsigned_nodeinfo_from_signer_on_aead_channel_not_dropped(void)
{
    useAeadPrimaryChannel();
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);
    mockNodeDB->setLongName(REMOTE_NODE, "Genuine");

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeNodeInfoPacket(false); // heard on channel index 0, now AES-CCM
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;
    strcpy(user.long_name, "Renamed");

    TEST_ASSERT_FALSE_MESSAGE(shim.handleReceivedProtobuf(mp, &user), "a CCM-authenticated NodeInfo must be accepted");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Renamed", mockNodeDB->longName(REMOTE_NODE), "a CCM-authenticated update must land");
}

static void preparePipelineSigner(NodeNum sender)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(sender);
    mockNodeDB->setPublicKey(sender, pub);
}

static void runPipelineIngress(const meshtastic_MeshPacket &p)
{
    meshtastic_MeshPacket *copy = packetPool.allocCopy(p);
    TEST_ASSERT_NOT_NULL(copy);
    pipelineRouter->enqueueReceivedMessage(copy);
    pipelineRouter->runOnce();
}

// opaqueRelays: a transit packet whose signature failed against our key is still relayed as opaque (C28).
static void assertNoRejectedPipelineEffects(NodeNum sender, uint32_t lastHeardBefore, uint32_t opaqueRelays = 0)
{
    TEST_ASSERT_EQUAL(opaqueRelays, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL(0, pipelineRadio->cancelCalls);
    TEST_ASSERT_EQUAL(0, pipelineRadio->findCalls);
    TEST_ASSERT_EQUAL(0, pipelineRadio->removeCalls);
    TEST_ASSERT_EQUAL(0, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(0, pipelineRouter->rxDupe);
    TEST_ASSERT_EQUAL(0, pipelineRouter->txRelayCanceled);
    TEST_ASSERT_EQUAL(0, pipelineModule->calls);
    TEST_ASSERT_EQUAL(0, pipelineMqtt->queueSize());
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    const meshtastic_NodeInfoLite *node = mockNodeDB->getMeshNode(sender);
    TEST_ASSERT_NOT_NULL(node);
    TEST_ASSERT_EQUAL_UINT32(lastHeardBefore, node->last_heard);
}

void test_C1_invalid_first_copy_does_not_poison_valid_same_id(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    preparePipelineSigner(REMOTE_NODE);
    const PacketId id = 0xC1000001;
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;

    meshtastic_MeshPacket invalid = makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, id, 1, 2, 0, 0x31, false);
    moduleConfig.mqtt.enabled = true;
    runPipelineIngress(invalid);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard, 1);
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&invalid));

    meshtastic_MeshPacket valid = makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, id);
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::ACCEPT), static_cast<int>(passesRoutingAuthGate(&valid)));
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_MeshPacket_encrypted_tag, valid.which_payload_variant,
                              "routing auth gate must preserve encrypted relay/MQTT bytes");
    TEST_ASSERT_FALSE_MESSAGE(pipelineRouter->filter(&valid), "valid same-ID packet was poisoned by rejected first copy");
    TEST_ASSERT_TRUE(pipelineRouter->historyContains(&valid));
}

void test_C2_invalid_ordinary_duplicate_has_no_cancel_or_delivery_effects(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    preparePipelineSigner(REMOTE_NODE);
    const PacketId id = 0xC2000002;
    meshtastic_MeshPacket prior = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    prior.id = id;
    prior.hop_limit = 1;
    prior.hop_start = 2;
    prior.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    pipelineRouter->remember(&prior);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;

    meshtastic_MeshPacket invalid = makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, id, 1, 2, 0, 0x32, false);
    runPipelineIngress(invalid);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard, 1);
    TEST_ASSERT_TRUE(pipelineRouter->historyContains(&prior));
}

void test_C3_invalid_repeated_packet_cannot_ack_or_change_retry_state(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    preparePipelineSigner(LOCAL_NODE);
    const PacketId id = 0xC3000003;
    meshtastic_MeshPacket prior = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    prior.id = id;
    prior.hop_limit = 2;
    prior.hop_start = 2;
    prior.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    pipelineRouter->remember(&prior);
    // "Far future, so no retransmission is due." Must be a representable future time, not
    // UINT32_MAX: doRetransmissions() compares with an unsigned half-range test, under which
    // UINT32_MAX is ~1ms in the *past* and would fire a retransmit and rewrite nextTxMsec.
    const uint32_t notDueTxMsec = Time::getMillis() + 3600000UL;
    pipelineRouter->addPending(prior, notDueTxMsec);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(LOCAL_NODE)->last_heard;

    meshtastic_MeshPacket invalid = makeSignedWirePacket(LOCAL_NODE, NODENUM_BROADCAST, id, 2, 2, 0, 0x34, false);
    runPipelineIngress(invalid);
    assertNoRejectedPipelineEffects(LOCAL_NODE, lastHeard);
    TEST_ASSERT_EQUAL(1, pipelineRouter->pendingCount());
    TEST_ASSERT_EQUAL_UINT32(notDueTxMsec, pipelineRouter->pendingNextTx(LOCAL_NODE, id));
}

void test_C4_invalid_fallback_packet_cannot_relay(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    preparePipelineSigner(REMOTE_NODE);
    const PacketId id = 0xC4000004;
    const uint8_t ourRelay = mockNodeDB->getLastByteOfNodeNum(LOCAL_NODE);
    meshtastic_MeshPacket prior = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    prior.id = id;
    prior.next_hop = 0x22;
    prior.relay_node = ourRelay;
    prior.hop_limit = 1;
    prior.hop_start = 2;
    pipelineRouter->remember(&prior);
    meshtastic_MeshPacket relayed = prior;
    relayed.relay_node = 0x35;
    pipelineRouter->remember(&relayed);
    pipelineRouter->forgetRelayer(ourRelay, id, REMOTE_NODE);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;

    meshtastic_MeshPacket invalid = makeSignedWirePacket(REMOTE_NODE, LOCAL_NODE, id, 1, 2, 0, 0x35, false);
    runPipelineIngress(invalid);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard);
}

void test_C5_invalid_upgrade_cannot_remove_pending_valid_send(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    preparePipelineSigner(REMOTE_NODE);
    const PacketId id = 0xC5000005;
    meshtastic_MeshPacket prior = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    prior.id = id;
    prior.hop_limit = 1;
    prior.hop_start = 2;
    pipelineRouter->remember(&prior);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;

    meshtastic_MeshPacket directInvalid = makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, id, 2, 2, 0, 0x36, false);
    TEST_ASSERT_TRUE(pipelineRouter->handleUpgrade(&directInvalid));
    TEST_ASSERT_EQUAL(0, pipelineRadio->removeCalls);

    meshtastic_MeshPacket invalid = makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, id, 2, 2, 0, 0x36, false);
    runPipelineIngress(invalid);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard, 1);

    // The rejected upgrade did not raise the history watermark or remove the queued valid copy;
    // a later authenticated replacement still performs the intended upgrade.
    meshtastic_MeshPacket valid = makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, id, 2, 2, 0, 0x36, true);
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::ACCEPT), static_cast<int>(passesRoutingAuthGate(&valid)));
    TEST_ASSERT_TRUE(pipelineRouter->filter(&valid));
    TEST_ASSERT_EQUAL(1, pipelineRadio->removeCalls);
}

void test_C6_opaque_unknown_channel_is_relay_only(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket opaque = meshtastic_MeshPacket_init_zero;
    opaque.from = REMOTE_NODE;
    opaque.to = NODENUM_BROADCAST;
    opaque.id = 0xC6000006;
    opaque.channel = 0xFE;
    opaque.hop_limit = 1;
    opaque.hop_start = 2;
    opaque.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    opaque.encrypted.size = 16;
    memset(opaque.encrypted.bytes, 0xA5, opaque.encrypted.size);

    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::OPAQUE_RELAY_ONLY), static_cast<int>(passesRoutingAuthGate(&opaque)));
    moduleConfig.mqtt.enabled = true;
    runPipelineIngress(opaque);
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "opaque broadcast should take only the safety-controlled relay path");
    TEST_ASSERT_EQUAL(0, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(0, pipelineModule->calls);
    TEST_ASSERT_EQUAL(0, pipelineMqtt->queueSize());
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&opaque));
    TEST_ASSERT_NULL(mockNodeDB->getMeshNode(REMOTE_NODE));

    pipelineRadio->reset();
    meshtastic_MeshPacket addressed = opaque;
    addressed.to = LOCAL_NODE;
    addressed.id++;
    runPipelineIngress(addressed);
    TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRadio->sendCalls, "opaque packet addressed to us must not be relayed");
    TEST_ASSERT_EQUAL(0, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(0, pipelineModule->calls);
    TEST_ASSERT_EQUAL(0, pipelineMqtt->queueSize());
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&addressed));

    // CORE_PORTNUMS_ONLY carries an opaque frame: the portnum filter cannot apply to a payload the relay
    // cannot read, and the ROUTER role defaults to this mode (#11843).
    pipelineRadio->reset();
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_CORE_PORTNUMS_ONLY;
    meshtastic_MeshPacket core = opaque;
    core.id += 0x10;
    runPipelineIngress(core);
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "CORE_PORTNUMS_ONLY must relay an opaque frame");
    TEST_ASSERT_EQUAL(0, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(0, pipelineModule->calls);
    TEST_ASSERT_EQUAL(0, pipelineMqtt->queueSize());
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&core));

    const meshtastic_Config_DeviceConfig_RebroadcastMode blockedModes[] = {
        meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY,
        meshtastic_Config_DeviceConfig_RebroadcastMode_NONE,
    };
    for (const auto mode : blockedModes) {
        pipelineRadio->reset();
        config.device.rebroadcast_mode = mode;
        meshtastic_MeshPacket blocked = opaque;
        blocked.id++;
        blocked.id += static_cast<uint32_t>(mode);
        blocked.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MULTICAST_UDP;
        runPipelineIngress(blocked);
        TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRadio->sendCalls, "restricted rebroadcast mode must suppress opaque relay");
        TEST_ASSERT_EQUAL(0, pipelineRouting->ackCalls);
        TEST_ASSERT_EQUAL(0, pipelineModule->calls);
        TEST_ASSERT_EQUAL(0, pipelineMqtt->queueSize());
        TEST_ASSERT_NULL(pipelineService->getForPhone());
        TEST_ASSERT_FALSE(pipelineRouter->historyContains(&blocked));
    }
}

void test_C7_strict_rejects_unsigned_decoded_simradio_ingress(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    mockNodeDB->addNode(REMOTE_NODE);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;
    meshtastic_MeshPacket injected = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    injected.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(injected);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard);
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&injected));
}

void test_C8_trusted_local_decoded_delivery_is_not_filtered(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket *local =
        packetPool.allocCopy(makeDecoded(0, LOCAL_NODE, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD));
    TEST_ASSERT_NOT_NULL(local);
    TEST_ASSERT_EQUAL(ERRNO_SHOULD_RELEASE, pipelineRouter->sendLocal(local, RX_SRC_USER));
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineModule->calls, "trusted phone-origin packet must reach local modules");
    packetPool.release(local);
}

void test_C9_known_channel_malformed_plaintext_has_no_pipeline_effects(void)
{
    meshtastic_MeshPacket malformed = meshtastic_MeshPacket_init_zero;
    malformed.from = REMOTE_NODE;
    malformed.to = NODENUM_BROADCAST;
    malformed.id = 0xC9000009;
    malformed.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    malformed.encrypted.size = 3;
    malformed.encrypted.bytes[0] = 0xFF;
    malformed.encrypted.bytes[1] = 0xFF;
    malformed.encrypted.bytes[2] = 0xFF;
    malformed.channel = channels.setActiveByIndex(0);
    crypto->encryptPacket(malformed.from, malformed.id, malformed.encrypted.size, malformed.encrypted.bytes);

    // Verdict is opaque-relay-eligible now (see test_C17); hop_limit 0 is what keeps this a no-op.
    meshtastic_MeshPacket verdictCopy = malformed;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::OPAQUE_RELAY_ONLY),
                      static_cast<int>(passesRoutingAuthGate(&verdictCopy)));

    mockNodeDB->addNode(REMOTE_NODE);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;
    runPipelineIngress(malformed);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard);
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&malformed));
}

void test_C10_legacy_channel_dm_failure_has_no_pipeline_effects(void)
{
    meshtastic_MeshPacket legacyDm = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    legacyDm = channelEncode(legacyDm);
    mockNodeDB->addNode(REMOTE_NODE);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;
    moduleConfig.mqtt.enabled = true;
    runPipelineIngress(legacyDm);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard);
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&legacyDm));
}

void test_C11_malformed_pki_plaintext_has_no_pipeline_effects(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);

    const uint8_t malformedPlaintext[] = {0xFF, 0xFF, 0xFF};
    meshtastic_NodeInfoLite_public_key_t localKey = {32, {0}};
    memcpy(localKey.bytes, localPub, sizeof(localPub));
    meshtastic_MeshPacket malformed = meshtastic_MeshPacket_init_zero;
    malformed.from = REMOTE_NODE;
    malformed.to = LOCAL_NODE;
    malformed.id = 0xCB00000B;
    malformed.channel = 0;
    malformed.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    crypto->setDHPrivateKey(remotePriv);
    TEST_ASSERT_TRUE(crypto->encryptCurve25519(malformed.to, malformed.from, localKey, malformed.id, sizeof(malformedPlaintext),
                                               malformedPlaintext, malformed.encrypted.bytes));
    malformed.encrypted.size = sizeof(malformedPlaintext) + MESHTASTIC_PKC_OVERHEAD;
    crypto->setDHPrivateKey(localPriv);

    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;
    moduleConfig.mqtt.enabled = true;
    runPipelineIngress(malformed);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard);
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&malformed));
}

void test_C12_exact_authenticated_replay_reuses_verdict_without_collision_bypass(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    preparePipelineSigner(REMOTE_NODE);
    meshtastic_MeshPacket valid = makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, 0xCC00000C);
    // Full ingress replaces this nonzero wire timestamp with the local arrival time. The exact
    // authentication handoff must be consumed before that mutation, avoiding a second evaluation.
    valid.rx_time = 0x12345678;
    runPipelineIngress(valid);
    TEST_ASSERT_EQUAL_MESSAGE(1, routingAuthEvaluationCount(), "full ingress must consume the primed verdict exactly once");
    runPipelineIngress(valid);
    TEST_ASSERT_EQUAL_MESSAGE(2, routingAuthEvaluationCount(), "consumed verdict must not authenticate a later replay");

    // Broadcast, so isToUs() is false like any colliding-hash foreign broadcast (see test_C17);
    // this still guards that the cache is reevaluated per exact bytes, not reused for a same-ID replay.
    meshtastic_MeshPacket collision = valid;
    collision.encrypted.bytes[0] ^= 0x80;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::OPAQUE_RELAY_ONLY),
                      static_cast<int>(passesRoutingAuthGate(&collision)));
    TEST_ASSERT_EQUAL_MESSAGE(3, routingAuthEvaluationCount(), "same packet ID with different bytes must be reevaluated");
}

// A local reliable send that fails before reaching the radio must not outlive the error as a scheduled retransmission.
void test_C13_failed_initial_reliable_send_does_not_retry(void)
{
    meshtastic_MeshPacket initial = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    initial.id = 0xC13C13C1;
    initial.want_ack = true;
    initial.channel = MAX_NUM_CHANNELS; // Out of range, so encoding returns NO_CHANNEL.

    auto *packet = packetPool.allocCopy(initial);
    TEST_ASSERT_NOT_NULL(packet);

    pipelineRouter->send(packet);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls,
                                     "initial encoding failure must be reported to the originating client");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineRouter->pendingCount(),
                                     "failed initial send must not leave a retransmission pending");

    pipelineRadio->failSend = true;
    meshtastic_MeshPacket interfaceFailure = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    interfaceFailure.id = 0xC13C13C2;
    interfaceFailure.want_ack = true;
    packet = packetPool.allocCopy(interfaceFailure);
    TEST_ASSERT_NOT_NULL(packet);

    pipelineService->sendToMesh(packet, RX_SRC_USER);
    meshtastic_QueueStatus *status = pipelineService->getQueueStatusForPhone();
    TEST_ASSERT_NOT_NULL(status);
    TEST_ASSERT_EQUAL(ERRNO_DISABLED, status->res);
    TEST_ASSERT_EQUAL_UINT32(interfaceFailure.id, status->mesh_packet_id);
    pipelineService->releaseQueueStatusToPool(status);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls,
                                     "interface errors are reported to the client through QueueStatus, not a routing NAK");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineRouter->pendingCount(),
                                     "failed interface enqueue must not leave a retransmission pending");
}

// C14 needs a node that has used its whole hourly duty-cycle allowance. Swaps in a separate AirTime
// rather than poking the global's buckets, which are private now.
//
// Deliberately NOT a scoped guard: Unity's TEST_ABORT() is longjmp, which does not run destructors
// of automatic objects, so a guard would leave `airTime` dangling into an abandoned stack frame on
// any assertion failure - and later cases dereference it (NodeInfoModule::allocReply). tearDown()
// restores the global unconditionally instead. The instance is a function-local static so it
// outlives the longjmp.
//
// Note it also parks channel utilisation at ~6000%, because logAirtime() credits that for every
// report type. C14 gates on utilizationTXPercent() alone; do not reuse this for an
// isTxAllowedChannelUtil() path, which would then pass for the wrong reason.
static void useDutyCycleSaturatedAirTime()
{
    static AirTime saturated;
    c14SavedAirTime = airTime;
    airTime = &saturated;
    saturated.logAirtime(TX_LOG, MS_IN_HOUR); // utilizationTXPercent() sums every bucket -> 100%
}

void test_C14_duty_cycle_limited_reliable_send_remains_pending(void)
{
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.override_duty_cycle = false;
    initRegion();
    useDutyCycleSaturatedAirTime();

    meshtastic_MeshPacket initial = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    initial.id = 0xC14C14C1;
    initial.want_ack = true;
    auto *packet = packetPool.allocCopy(initial);
    TEST_ASSERT_NOT_NULL(packet);

    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_DUTY_CYCLE_LIMIT, pipelineRouter->send(packet));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls,
                                     "duty-cycle rejection must still notify the originating client");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouter->pendingCount(),
                                     "duty-cycle rejection must retain the retry for when airtime is available");

    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
}

void test_C15_reliable_unicast_tracks_five_total_attempts(void)
{
    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    p.id = 0x51530001;
    p.want_ack = true;

    TEST_ASSERT_EQUAL(ERRNO_OK, pipelineRouter->send(packetPool.allocCopy(p)));
    TEST_ASSERT_EQUAL_UINT8(5, pipelineRouter->pendingTotalAttempts(LOCAL_NODE, p.id));
}

void test_C16_reliable_broadcast_keeps_three_total_attempts(void)
{
    meshtastic_MeshPacket p = makeDecoded(LOCAL_NODE, NODENUM_BROADCAST, meshtastic_PortNum_ROUTING_APP, SMALL_PAYLOAD);
    p.id = 0x51530002;
    p.want_ack = true;

    TEST_ASSERT_EQUAL(ERRNO_OK, pipelineRouter->send(packetPool.allocCopy(p)));
    TEST_ASSERT_EQUAL_UINT8(3, pipelineRouter->pendingTotalAttempts(LOCAL_NODE, p.id));
}

void test_C17_colliding_channel_hash_foreign_broadcast_is_relay_only(void)
{
    // Foreign channel whose PSK collides with our channel 0's one-byte hash (see test_C9/test_C12
    // for the paired tradeoff): indistinguishable from tampering, so it must relay opaquely.
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);
    meshtastic_MeshPacket foreign = meshtastic_MeshPacket_init_zero;
    foreign.from = REMOTE_NODE;
    foreign.to = NODENUM_BROADCAST;
    foreign.id = 0xC1700017;
    foreign.hop_limit = 1;
    foreign.hop_start = 2;
    foreign.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    const int16_t hash = channels.setActiveByIndex(0);
    TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, hash, "no usable primary channel");
    foreign.channel = (uint8_t)hash; // collides with our channel 0, but the ciphertext below is not ours
    foreign.encrypted.size = 16;
    memset(foreign.encrypted.bytes, 0xA5, foreign.encrypted.size);

    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::OPAQUE_RELAY_ONLY), static_cast<int>(passesRoutingAuthGate(&foreign)));

    // Same undecodable frame claiming to be from us must still be dropped: OPAQUE_RELAY_ONLY would
    // reach perhapsGenerateImplicitAckForOwnOverheard, which acts on header bytes alone.
    meshtastic_MeshPacket spoofed = foreign;
    spoofed.from = LOCAL_NODE;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::REJECT), static_cast<int>(passesRoutingAuthGate(&spoofed)));
}

// C18: MeshPacket.ack_proof_status is set only by our own ack verification. A value that arrives
// with a packet must be gone by the time modules and the phone see it - including after the routing
// auth cache restores its authenticated copy, which is how the clear was first lost.
void test_C18_inbound_ack_proof_status_is_cleared_before_modules_and_phone(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    mockNodeDB->addNode(REMOTE_NODE);
    meshtastic_MeshPacket injected = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    injected.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    injected.hop_start = 2; // a missing hop_start reads as pre-hop firmware and never reaches modules
    injected.hop_limit = 1;
    injected.ack_proof_status = meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_VALID;
    pipelineModule->lastAckProofStatus = meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_VALID;

    runPipelineIngress(injected);

    TEST_ASSERT_EQUAL(1, pipelineModule->calls);
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_ABSENT, pipelineModule->lastAckProofStatus);
    meshtastic_MeshPacket *toPhone = pipelineService->getForPhone();
    TEST_ASSERT_NOT_NULL(toPhone);
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_ABSENT, toPhone->ack_proof_status);
    packetPool.release(toPhone);
}

// C19: the other half of C18. A proven ack from the node we addressed, for a DM still pending, must
// reach the phone reading ACK_PROOF_VALID - the verdict ReliableRouter reaches while sniffing has to
// survive into the copy MeshService::handleFromRadio() queues, or the client never sees a receipt.
void test_C19_proven_ack_reaches_phone_as_valid(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub);

    meshtastic_MeshPacket original = makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    original.id = 0xC1900019;
    pipelineRouter->addPending(original, UINT32_MAX);

    meshtastic_MeshPacket ack = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_ROUTING_APP, 0);
    ack.id = 0xC1900020;
    ack.hop_start = 2;
    ack.hop_limit = 1;
    ack.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    ack.decoded.request_id = original.id;
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    routing.which_variant = meshtastic_Routing_error_reason_tag;
    routing.error_reason = meshtastic_Routing_Error_NONE;
    ack.decoded.payload.size =
        pb_encode_to_bytes(ack.decoded.payload.bytes, sizeof(ack.decoded.payload.bytes), &meshtastic_Routing_msg, &routing);
    TEST_ASSERT_GREATER_THAN(0, ack.decoded.payload.size);
    crypto->setDHPrivateKey(remotePriv);
    TEST_ASSERT_TRUE(ackProofAttachWithKey(&ack, localPub));
    crypto->setDHPrivateKey(localPriv);

    runPipelineIngress(ack);

    meshtastic_MeshPacket *delivered = nullptr;
    while (meshtastic_MeshPacket *queued = pipelineService->getForPhone()) {
        if (!delivered && queued->id == ack.id)
            delivered = queued;
        else
            packetPool.release(queued);
    }
    TEST_ASSERT_NOT_NULL_MESSAGE(delivered, "the ack must reach the phone");
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_AckProofStatus_ACK_PROOF_VALID, delivered->ack_proof_status);
    packetPool.release(delivered);
}

// C20: a PKI DM between two other nodes is opaque to us, so it takes the relay-only path. It must still go
// up to MQTT on the PKI topic, or a DM (and the ACK that answers it) never crosses a broker. The copy heard
// from each relay is published only once.
void test_C20_opaque_pki_dm_is_uplinked_to_mqtt_once(void)
{
    moduleConfig.mqtt.enabled = true;
    moduleConfig.mqtt.encryption_enabled = true;
    strcpy(moduleConfig.mqtt.root, "msh");
    channels.getByIndex(0).settings.uplink_enabled = true;

    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = REMOTE_NODE + 1;
    dm.id = 0xC2000020;
    dm.channel = 0; // PKI packets carry no channel hash
    dm.hop_limit = 2;
    dm.hop_start = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = 40;
    memset(dm.encrypted.bytes, 0x5A, dm.encrypted.size);

    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::OPAQUE_RELAY_ONLY), static_cast<int>(passesRoutingAuthGate(&dm)));
    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "the DM is still relayed over LoRa");
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineMqtt->queueSize(), "the DM must be uplinked to MQTT");
    TEST_ASSERT_EQUAL_STRING("msh/2/e/PKI/!0a0a0a0a", pipelineMqtt->popTopic().c_str());
    TEST_ASSERT_EQUAL(0, pipelineModule->calls);
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&dm));

    meshtastic_MeshPacket relayed = dm;
    relayed.hop_limit = 1;
    runPipelineIngress(relayed);
    TEST_ASSERT_EQUAL_MESSAGE(0, pipelineMqtt->queueSize(), "a relay's copy of the same DM must not be uplinked again");

    // A frame on a channel we lack is not PKI-shaped and stays off MQTT.
    meshtastic_MeshPacket foreign = dm;
    foreign.id++;
    foreign.channel = 0xFE;
    runPipelineIngress(foreign);
    TEST_ASSERT_EQUAL(0, pipelineMqtt->queueSize());

    // Without MQTT encryption there is no plaintext to publish, so nothing goes up.
    moduleConfig.mqtt.encryption_enabled = false;
    meshtastic_MeshPacket plain = dm;
    plain.id += 2;
    runPipelineIngress(plain);
    TEST_ASSERT_EQUAL(0, pipelineMqtt->queueSize());
}

// C21: a NodeInfo reply overheard over LoRa, addressed to a third node, from a node we had never heard.
// NodeInfoModule admits the sender while RoutingModule delivers nothing, so the hear must still be
// recorded; otherwise clients read the node as not heard on the current LoRa settings.
void test_C21_overheard_nodeinfo_reply_marks_sender_heard(void)
{
    static constexpr NodeNum THIRD_NODE = 0x0C0C0C0C;
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    mockNodeDB->refreshCommittedLoraSlot();
    TEST_ASSERT_NULL(mockNodeDB->getMeshNode(REMOTE_NODE));
    NodeInfoTestShim nodeInfo;

    meshtastic_User user = meshtastic_User_init_zero;
    snprintf(user.id, sizeof(user.id), "!%08x", REMOTE_NODE);
    strncpy(user.long_name, "Overheard", sizeof(user.long_name) - 1);
    strncpy(user.short_name, "OVR", sizeof(user.short_name) - 1);
    meshtastic_MeshPacket reply = makeDecoded(REMOTE_NODE, THIRD_NODE, meshtastic_PortNum_NODEINFO_APP, 0);
    reply.decoded.payload.size =
        pb_encode_to_bytes(reply.decoded.payload.bytes, sizeof(reply.decoded.payload.bytes), &meshtastic_User_msg, &user);
    TEST_ASSERT_GREATER_THAN(0, reply.decoded.payload.size);
    reply.id = 0xC2100001;
    reply.hop_limit = 2;
    reply.hop_start = 3;
    reply.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(channelEncode(reply));

    const meshtastic_NodeInfoLite *node = mockNodeDB->getMeshNode(REMOTE_NODE);
    TEST_ASSERT_NOT_NULL_MESSAGE(node, "NodeInfoModule should admit the overheard sender");
    TEST_ASSERT_TRUE_MESSAGE(nodeInfoLiteHasUser(node), "the overheard NodeInfo should land");
    TEST_ASSERT_TRUE_MESSAGE(nodeInfoLiteHeardOnSlot(node, mockNodeDB->committedLoraSlot()),
                             "a sender heard over our radio must read as heard on the current LoRa settings");
}

// C22: a packet the router decodes but then keeps from the modules still records the hear. NeighborInfo with the
// module disabled is skipped in Router::dispatchReceived() before callModules(); if noteRfHear() ran only for packets
// the modules saw, a known node whose only traffic on this slot is such a packet would read as not heard.
void test_C22_skipped_neighborinfo_still_marks_sender_heard(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    mockNodeDB->refreshCommittedLoraSlot();
    mockNodeDB->addNode(REMOTE_NODE);
    TEST_ASSERT_FALSE(nodeInfoLiteHasRfHear(mockNodeDB->getMeshNode(REMOTE_NODE)));
    TEST_ASSERT_FALSE_MESSAGE(moduleConfig.has_neighbor_info, "fixture must leave NeighborInfo disabled");

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_NEIGHBORINFO_APP, SMALL_PAYLOAD);
    p.id = 0xC2200001;
    p.hop_limit = 2;
    p.hop_start = 3;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(channelEncode(p));

    TEST_ASSERT_TRUE_MESSAGE(nodeInfoLiteHeardOnSlot(mockNodeDB->getMeshNode(REMOTE_NODE), mockNodeDB->committedLoraSlot()),
                             "a decoded packet heard over our radio marks its sender heard, modules or not");
}

// C23: the authenticity gate answers before ReliableRouter::sniffReceived(), and it drops every undecodable frame
// it addresses to us. That took the PKI_UNKNOWN_PUBKEY answer off the air: sniffReceived() still gives it, but a
// radio-received frame never reached it. A sender whose key we do not hold then retransmitted blind until it gave
// up, and the two nodes never exchanged keys. A missing key is a handshake step, not tampering, so that frame is
// answered with PKI_UNKNOWN_PUBKEY. A sender whose key we hold but cannot decrypt with gets NO_CHANNEL instead (C27).
// A frame that asked for no ack stays silent (C11).
void test_C23_pki_dm_from_unknown_key_is_answered_with_pki_unknown_pubkey(void)
{
    uint8_t localPub[32], localPriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->setDHPrivateKey(localPriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE); // heard of, but no key yet

    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC2300023;
    dm.channel = 0; // PKI packets carry no channel hash
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = 40;
    memset(dm.encrypted.bytes, 0x5A, dm.encrypted.size);

    meshtastic_MeshPacket verdictCopy = dm;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::NAK_UNKNOWN_PUBKEY),
                      static_cast<int>(passesRoutingAuthGate(&verdictCopy)));

    runPipelineIngress(dm);

    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, pipelineRouting->lastAckNak.error);
    TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE, pipelineRouting->lastAckNak.to);
    TEST_ASSERT_EQUAL_HEX32(dm.id, pipelineRouting->lastAckNak.idFrom);
    // The frame itself is still rejected: not relayed, delivered or remembered.
    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&dm));

    // No ack requested: nobody is waiting for the answer.
    meshtastic_MeshPacket unacked = dm;
    unacked.id++;
    unacked.want_ack = false;
    runPipelineIngress(unacked);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_NULL(pipelineService->getForPhone());

    // RoutingModule::handleReceivedProtobuf() used to screen a frame before sniffReceived() could answer it, and a
    // licensed node does not serve a sender it knows to be unlicensed. The answer comes earlier now; the rule came with it.
    owner.is_licensed = true;
    nodeInfoLiteSetBit(mockNodeDB->getMeshNode(REMOTE_NODE), NODEINFO_BITFIELD_HAS_USER_MASK, true);
    meshtastic_MeshPacket refused = dm;
    refused.id += 2;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::REJECT), static_cast<int>(passesRoutingAuthGate(&refused)));
    runPipelineIngress(refused);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
}

// C24: the other half of the exchange C23 starts. Once the sender's NodeInfo has put its key in our NodeDB, the
// frame it retransmits decrypts, reaches us and is acked. Without this the answer would only explain a failure.
void test_C24_pki_dm_decrypts_once_the_senders_key_is_known(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);

    // A real text message, PKI-encrypted for us with the remote's key: a well-formed frame, only the key is missing here.
    meshtastic_Data text = meshtastic_Data_init_zero;
    text.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    text.payload.size = SMALL_PAYLOAD;
    memset(text.payload.bytes, 0x5A, text.payload.size);
    uint8_t plaintext[MAX_LORA_PAYLOAD_LEN + 1] = {};
    const size_t plaintextSize = pb_encode_to_bytes(plaintext, sizeof(plaintext), &meshtastic_Data_msg, &text);
    TEST_ASSERT_GREATER_THAN(0, plaintextSize);

    meshtastic_NodeInfoLite_public_key_t localKey = {32, {0}};
    memcpy(localKey.bytes, localPub, sizeof(localPub));
    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC2400024;
    dm.channel = 0; // PKI packets carry no channel hash
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    crypto->setDHPrivateKey(remotePriv);
    TEST_ASSERT_TRUE(crypto->encryptCurve25519(dm.to, dm.from, localKey, dm.id, plaintextSize, plaintext, dm.encrypted.bytes));
    dm.encrypted.size = plaintextSize + MESHTASTIC_PKC_OVERHEAD;
    crypto->setDHPrivateKey(localPriv);

    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, pipelineRouting->lastAckNak.error);
    TEST_ASSERT_NULL(pipelineService->getForPhone());

    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, remotePub); // the NodeInfo the answer makes the sender send

    runPipelineIngress(dm); // its retransmission
    TEST_ASSERT_EQUAL_UINT32(2, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, pipelineRouting->lastAckNak.error);
    meshtastic_MeshPacket *delivered = nullptr;
    while (meshtastic_MeshPacket *queued = pipelineService->getForPhone()) {
        if (!delivered && queued->id == dm.id)
            delivered = queued;
        else
            packetPool.release(queued);
    }
    TEST_ASSERT_NOT_NULL_MESSAGE(delivered, "the retransmitted DM must reach the phone");
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_decoded_tag, delivered->which_payload_variant);
    TEST_ASSERT_TRUE(delivered->pki_encrypted);
    TEST_ASSERT_EQUAL_UINT8(meshtastic_PortNum_TEXT_MESSAGE_APP, delivered->decoded.portnum);
    packetPool.release(delivered);
}

// C25: the gate runs ahead of shouldFilterReceived(), so a frame it rejects is never filed in PacketHistory and the
// duplicate filter never sees a second copy of it. Left alone, every copy would draw its own answer - each
// retransmission, each copy from another relay - and each answer puts a NodeInfo on the air. A frame is answered once
// per sender and id: the first copy is, a later copy is not.
void test_C25_a_second_copy_of_an_answered_frame_is_not_answered_again(void)
{
    uint8_t localPub[32], localPriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->setDHPrivateKey(localPriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);

    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC2500025;
    dm.channel = 0; // PKI packets carry no channel hash
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = 40;
    memset(dm.encrypted.bytes, 0x5A, dm.encrypted.size);

    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);

    runPipelineIngress(dm); // the sender's retransmission, or a copy from another relay
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "one answer per sender and id");

    // Another id is another packet, and so is the same id from another sender.
    meshtastic_MeshPacket next = dm;
    next.id++;
    runPipelineIngress(next);
    TEST_ASSERT_EQUAL_UINT32(2, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL_HEX32(next.id, pipelineRouting->lastAckNak.idFrom);
    next.from = REMOTE_NODE + 1;
    runPipelineIngress(next);
    TEST_ASSERT_EQUAL_UINT32(3, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE + 1, pipelineRouting->lastAckNak.to);

    // The record holds the last eight answers (Router::undecodableAnswerCapacity); past that the first id is answered again.
    for (uint32_t i = 0; i < 8; i++) {
        next.id++;
        runPipelineIngress(next);
    }
    TEST_ASSERT_EQUAL_UINT32(11, pipelineRouting->ackCalls);
    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(12, pipelineRouting->ackCalls, "eight answers are remembered, no more");
}

#if WARM_NODE_COUNT > 0
// C26: the decryptor reads the warm tier as well as the hot one, and so does the answer. A sender whose key sits
// only in the warm tier is not told "unknown key": we hold one, and it did not decrypt, so the answer is the stale-key
// NO_CHANNEL of C27. Once no tier holds a key, the same sender is told PKI_UNKNOWN_PUBKEY. If the warm tier were
// missed, a sender whose key we hold would be asked for a NodeInfo that cannot help.
void test_C26_a_sender_whose_key_is_in_the_warm_store_is_answered_no_channel(void)
{
    uint8_t localPub[32], localPriv[32], remotePub[32], remotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(remotePub, remotePriv);
    crypto->setDHPrivateKey(localPriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    TEST_ASSERT_TRUE(mockNodeDB->warmStore.absorb(REMOTE_NODE, 1, remotePub));
    TEST_ASSERT_NULL(mockNodeDB->getMeshNode(REMOTE_NODE)); // known to the warm tier only

    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC2600026;
    dm.channel = 0; // PKI packets carry no channel hash
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = 40;
    memset(dm.encrypted.bytes, 0x5A, dm.encrypted.size);

    meshtastic_MeshPacket verdictCopy = dm;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::NAK_NO_CHANNEL),
                      static_cast<int>(passesRoutingAuthGate(&verdictCopy)));
    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_NO_CHANNEL, pipelineRouting->lastAckNak.error,
                              "a key we hold, even one that does not decrypt, is not a missing key");

    mockNodeDB->warmStore.clear();
    dm.id++; // the answer above is remembered for this sender and id (C25)
    verdictCopy = dm;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::NAK_UNKNOWN_PUBKEY),
                      static_cast<int>(passesRoutingAuthGate(&verdictCopy)));
    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(2, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, pipelineRouting->lastAckNak.error);
}
#endif

// C27: Router::passesRoutingAuthGate() and wantsNoChannelAnswer() in src/mesh/Router.cpp. A node that is factory reset
// or reflashed gets a new key pair, and a peer that still holds its old public key cannot decrypt its PKI DMs. 2.7
// answered such a want_ack DM with NO_CHANNEL, which stopped the sender's retransmissions and told its user the
// message could not be read. Since the gate began dropping undecodable frames ahead of ReliableRouter::sniffReceived()
// (#10967) the sender heard nothing and retransmitted until it gave up (#12633). Without these assertions that
// silence returns. The frame itself must still be rejected, the answer sent once per sender and id, and nothing sent
// for a frame that asked for no ack or to a licensed node, which tries no PKI and so cannot call a key stale.
void test_C27_pki_dm_from_a_stale_key_is_answered_with_no_channel(void)
{
    uint8_t localPub[32], localPriv[32], oldRemotePub[32], oldRemotePriv[32], newRemotePub[32], newRemotePriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->generateKeyPair(oldRemotePub, oldRemotePriv);
    crypto->generateKeyPair(newRemotePub, newRemotePriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, oldRemotePub); // what we heard before the remote regenerated its keys

    // A well-formed text message the remote encrypts for us with its new key.
    meshtastic_Data text = meshtastic_Data_init_zero;
    text.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    text.payload.size = SMALL_PAYLOAD;
    memset(text.payload.bytes, 0x5A, text.payload.size);
    uint8_t plaintext[MAX_LORA_PAYLOAD_LEN + 1] = {};
    const size_t plaintextSize = pb_encode_to_bytes(plaintext, sizeof(plaintext), &meshtastic_Data_msg, &text);
    TEST_ASSERT_GREATER_THAN(0, plaintextSize);

    meshtastic_NodeInfoLite_public_key_t localKey = {32, {0}};
    memcpy(localKey.bytes, localPub, sizeof(localPub));
    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC2700027;
    dm.channel = 0; // PKI packets carry no channel hash
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    crypto->setDHPrivateKey(newRemotePriv);
    TEST_ASSERT_TRUE(crypto->encryptCurve25519(dm.to, dm.from, localKey, dm.id, plaintextSize, plaintext, dm.encrypted.bytes));
    dm.encrypted.size = plaintextSize + MESHTASTIC_PKC_OVERHEAD;
    crypto->setDHPrivateKey(localPriv);

    meshtastic_MeshPacket verdictCopy = dm;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::NAK_NO_CHANNEL),
                      static_cast<int>(passesRoutingAuthGate(&verdictCopy)));

    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NO_CHANNEL, pipelineRouting->lastAckNak.error);
    TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE, pipelineRouting->lastAckNak.to);
    TEST_ASSERT_EQUAL_HEX32(dm.id, pipelineRouting->lastAckNak.idFrom);
    // The frame itself is still rejected: not relayed, delivered or remembered.
    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&dm));

    runPipelineIngress(dm); // the sender's retransmission, or a copy from another relay
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "one answer per sender and id");

    meshtastic_MeshPacket unacked = dm;
    unacked.id += 2;
    unacked.want_ack = false;
    verdictCopy = unacked;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::REJECT), static_cast<int>(passesRoutingAuthGate(&verdictCopy)));
    runPipelineIngress(unacked);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "nobody is waiting for an answer");

    owner.is_licensed = true;
    meshtastic_MeshPacket licensed = dm;
    licensed.id += 4;
    verdictCopy = licensed;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::REJECT), static_cast<int>(passesRoutingAuthGate(&verdictCopy)));
    runPipelineIngress(licensed);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "a licensed node tried no key, so none is stale");
}

// C28-C30: a signature that fails against the key we hold is relayed as opaque traffic, not dropped
// (Router.cpp passesRoutingAuthGate, DECODE_SIGNATURE_MISMATCH). Our key may be one an attacker planted
// after a NodeInfo flood rolled the real one out of NodeDB. Dropping then black-holes that
// node's signed traffic at every poisoned relay, including the signed NodeInfo that carries its true key,
// so nodes beyond the relay never learn it. Relayed opaquely, the original bytes reach nodes holding the
// right key, which verify it themselves; the relay still delivers, remembers and answers nothing.
// Deleting these assertions lets the drop return (C28), lets a forged packet to or from us take the
// opaque path (C29), or widens the relay to failures that do not depend on our key (C30).

// Store a key for `node` that does not match what the engine will sign with.
static void storePlantedKey(NodeNum node)
{
    uint8_t plantedPub[32], plantedPriv[32], realPub[32], realPriv[32];
    crypto->generateKeyPair(plantedPub, plantedPriv);
    crypto->generateKeyPair(realPub, realPriv); // generated last, so the engine signs as the real node
    mockNodeDB->addNode(node);
    mockNodeDB->setPublicKey(node, plantedPub);
}

// A broadcast NodeInfo from `from` advertising `advertised`, signed with the engine's current key, on the wire.
static meshtastic_MeshPacket makeSignedNodeInfoBroadcast(NodeNum from, const uint8_t *advertised, PacketId id)
{
    meshtastic_User user = meshtastic_User_init_zero;
    user.public_key.size = 32;
    memcpy(user.public_key.bytes, advertised, 32);
    meshtastic_MeshPacket p = makeDecoded(from, NODENUM_BROADCAST, meshtastic_PortNum_NODEINFO_APP, 0);
    p.id = id;
    p.hop_limit = 1;
    p.hop_start = 2;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_User_msg, &user);
    signWithCurrentKey(&p);
    return channelEncode(p);
}

static int gateVerdict(const meshtastic_MeshPacket &p)
{
    meshtastic_MeshPacket copy = p;
    return static_cast<int>(passesRoutingAuthGate(&copy));
}

void test_C28_signature_failing_our_key_is_relayed_opaquely(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    storePlantedKey(REMOTE_NODE);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;

    meshtastic_MeshPacket wire = makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, 0xC2800028);
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::SIGNATURE_MISMATCH_RELAY_ONLY), gateVerdict(wire));

    moduleConfig.mqtt.enabled = true;
    runPipelineIngress(wire);
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "the real node's packet must still be relayed");
    // Byte for byte, signature included, so a node holding the right key can verify it.
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, pipelineRadio->lastSent.which_payload_variant);
    TEST_ASSERT_EQUAL(wire.encrypted.size, pipelineRadio->lastSent.encrypted.size);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(wire.encrypted.bytes, pipelineRadio->lastSent.encrypted.bytes, wire.encrypted.size);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard, 1);
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&wire));
    TEST_ASSERT_FALSE_MESSAGE(remoteSignerBit(), "a failed signature must not mark the sender a signer");

    // The rebroadcast mode decides, as for a packet on an unknown channel (C6).
    const meshtastic_Config_DeviceConfig_RebroadcastMode blockedModes[] = {
        meshtastic_Config_DeviceConfig_RebroadcastMode_LOCAL_ONLY,
        meshtastic_Config_DeviceConfig_RebroadcastMode_NONE,
    };
    for (const auto mode : blockedModes) {
        pipelineRadio->reset();
        config.device.rebroadcast_mode = mode;
        meshtastic_MeshPacket blocked =
            makeSignedWirePacket(REMOTE_NODE, NODENUM_BROADCAST, 0xC2810028 + static_cast<uint32_t>(mode));
        runPipelineIngress(blocked);
        TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRadio->sendCalls, "a restricted rebroadcast mode must suppress the relay");
    }
}

void test_C29_signature_failing_our_key_to_or_from_us_is_rejected(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    storePlantedKey(REMOTE_NODE);
    const uint32_t lastHeard = mockNodeDB->getMeshNode(REMOTE_NODE)->last_heard;

    meshtastic_MeshPacket toUs = makeSignedWirePacket(REMOTE_NODE, LOCAL_NODE, 0xC2900029);
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::REJECT), gateVerdict(toUs));
    runPipelineIngress(toUs);
    assertNoRejectedPipelineEffects(REMOTE_NODE, lastHeard);

    // Our own number on a packet we did not sign: a forgery, kept off the implicit-ACK path.
    storePlantedKey(LOCAL_NODE);
    meshtastic_MeshPacket fromUs = makeSignedWirePacket(LOCAL_NODE, NODENUM_BROADCAST, 0xC2910029);
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::REJECT), gateVerdict(fromUs));
}

void test_C30_only_key_dependent_signature_failures_relay_opaquely(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT);

    // A NodeInfo signed by the key we hold but advertising another key (A21's shape).
    uint8_t otherPub[32], otherPriv[32], pub[32], priv[32];
    crypto->generateKeyPair(otherPub, otherPriv);
    crypto->generateKeyPair(pub, priv);
    const NodeNum signer = crc32Buffer(pub, sizeof(pub));
    mockNodeDB->addNode(signer);
    mockNodeDB->setPublicKey(signer, pub);
    TEST_ASSERT_EQUAL_MESSAGE(static_cast<int>(RoutingAuthVerdict::SIGNATURE_MISMATCH_RELAY_ONLY),
                              gateVerdict(makeSignedNodeInfoBroadcast(signer, otherPub, 0xC3000030)),
                              "a NodeInfo claiming a key other than ours must relay opaquely");

    // A first-contact NodeInfo whose key does not hash to the sender (A16's shape): we hold no key.
    TEST_ASSERT_EQUAL_MESSAGE(static_cast<int>(RoutingAuthVerdict::SIGNATURE_MISMATCH_RELAY_ONLY),
                              gateVerdict(makeSignedNodeInfoBroadcast(signer ^ 1, pub, 0xC3010030)),
                              "an invalid first-contact NodeInfo must relay opaquely");

    // Strict's drop of an unsigned packet is our own receive policy, not a verdict on a key.
    meshtastic_MeshPacket unsignedBroadcast =
        makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    unsignedBroadcast.id = 0xC3020030;
    TEST_ASSERT_EQUAL_MESSAGE(static_cast<int>(RoutingAuthVerdict::REJECT), gateVerdict(channelEncode(unsignedBroadcast)),
                              "Strict's unsigned drop must stay a reject");

    // A signature of the wrong size no honest sender emits, whatever key we hold.
    meshtastic_MeshPacket malformed = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    malformed.id = 0xC3030030;
    malformed.decoded.xeddsa_signature.size = 10;
    memset(malformed.decoded.xeddsa_signature.bytes, 0x5C, malformed.decoded.xeddsa_signature.size);
    TEST_ASSERT_EQUAL_MESSAGE(static_cast<int>(RoutingAuthVerdict::REJECT), gateVerdict(channelEncode(malformed)),
                              "a malformed signature must stay a reject");
}

// C31: a signature mismatch decrypted on one of our channels, so it is not a PKI DM whatever channel hash it
// carries. perhapsUplinkOpaquePki() (Router.cpp) takes a hash of 0 to mean PKI and would publish such a packet
// under the PKI topic, skipping the channel's uplink setting and the sender's MQTT consent bit. The mismatch
// verdict keeps it to the LoRa relay. Deleting these assertions lets a packet whose signature we could not
// verify reach the broker through a channel that happens to hash to 0.
void test_C31_signature_mismatch_on_a_zero_hash_channel_is_not_uplinked_as_pki(void)
{
    setPolicy(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE);
    moduleConfig.mqtt.enabled = true;
    moduleConfig.mqtt.encryption_enabled = true;
    strcpy(moduleConfig.mqtt.root, "msh");
    meshtastic_ChannelSettings &primary = channels.getByIndex(0).settings;
    primary.uplink_enabled = true;
    // Name the primary so its hash is 0, the hash a PKI DM carries. A second character of 0 leaves "A" alone,
    // which is then the key's own hash.
    const int16_t keyHash = channels.hashFor(0, "");
    primary.name[0] = 'A';
    primary.name[1] = static_cast<char>(keyHash ^ 'A');
    primary.name[2] = '\0';
    channels.onConfigChanged();
    TEST_ASSERT_EQUAL_MESSAGE(0, channels.getHash(0), "fixture needs a primary channel whose hash is 0");

    storePlantedKey(REMOTE_NODE);
    meshtastic_MeshPacket wire = makeSignedWirePacket(REMOTE_NODE, REMOTE_NODE + 1, 0xC3100031);
    TEST_ASSERT_EQUAL(0, wire.channel);
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::SIGNATURE_MISMATCH_RELAY_ONLY), gateVerdict(wire));

    runPipelineIngress(wire);
    TEST_ASSERT_EQUAL_MESSAGE(1, pipelineRadio->sendCalls, "the mismatch is still relayed over LoRa");
    TEST_ASSERT_EQUAL_MESSAGE(0, pipelineMqtt->queueSize(), "a signature mismatch must not be uplinked as a PKI DM");
}

// C32: the channel half of #12633. A want_ack unicast on a channel hash we do not hold is opaque to us, and
// relayOpaquePacket() refuses a frame addressed to us, so since the gate began deciding ahead of
// ReliableRouter::sniffReceived() (#10967) it was dropped in silence and the sender retransmitted until it gave
// up. 2.7 answered NO_CHANNEL. The answer is restored, once per sender and id (C25), and the frame itself is
// still not relayed, delivered or remembered. A frame that asked for no ack stays silent, and the same frame
// addressed elsewhere stays relay-only (C6).
void test_C32_unknown_channel_dm_is_answered_with_no_channel(void)
{
    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC3200032;
    dm.channel = 0xFE; // a channel hash we do not hold (C6)
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = 16;
    memset(dm.encrypted.bytes, 0xA5, dm.encrypted.size);

    meshtastic_MeshPacket verdictCopy = dm;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::NAK_NO_CHANNEL),
                      static_cast<int>(passesRoutingAuthGate(&verdictCopy)));

    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NO_CHANNEL, pipelineRouting->lastAckNak.error);
    TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE, pipelineRouting->lastAckNak.to);
    TEST_ASSERT_EQUAL_HEX32(dm.id, pipelineRouting->lastAckNak.idFrom);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&dm));

    runPipelineIngress(dm); // the sender's retransmission, or a copy from another relay
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "one answer per sender and id");

    meshtastic_MeshPacket unacked = dm;
    unacked.id += 2;
    unacked.want_ack = false;
    verdictCopy = unacked;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::OPAQUE_RELAY_ONLY),
                      static_cast<int>(passesRoutingAuthGate(&verdictCopy)));
    runPipelineIngress(unacked);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "nobody is waiting for an answer");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineRadio->sendCalls, "opaque packet addressed to us must not be relayed");
}

// C33: the other channel half of #12633. The hash matches a channel we hold but the frame does not decode - a
// foreign PSK colliding with our hash, or a sender on a stale channel key. That is DECODE_FAILURE, not opaque,
// and addressed to us it was rejected in silence since #10967. A want_ack frame is answered NO_CHANNEL once;
// without want_ack it stays silent. The same frame to broadcast stays relay-only (C17), because a colliding
// foreign broadcast is indistinguishable from tampering and may be ours to carry.
void test_C33_undecodable_channel_dm_is_answered_with_no_channel(void)
{
    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC3300033;
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    const int16_t hash = channels.setActiveByIndex(0);
    TEST_ASSERT_GREATER_OR_EQUAL_MESSAGE(0, hash, "no usable primary channel");
    dm.channel = (uint8_t)hash; // collides with our channel 0, but the ciphertext below is not ours (C17)
    dm.encrypted.size = 16;
    memset(dm.encrypted.bytes, 0xA5, dm.encrypted.size);

    meshtastic_MeshPacket verdictCopy = dm;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::NAK_NO_CHANNEL),
                      static_cast<int>(passesRoutingAuthGate(&verdictCopy)));

    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NO_CHANNEL, pipelineRouting->lastAckNak.error);
    TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE, pipelineRouting->lastAckNak.to);
    TEST_ASSERT_EQUAL_HEX32(dm.id, pipelineRouting->lastAckNak.idFrom);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
    TEST_ASSERT_NULL(pipelineService->getForPhone());
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&dm));

    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "one answer per sender and id");

    meshtastic_MeshPacket unacked = dm;
    unacked.id += 2;
    unacked.want_ack = false;
    verdictCopy = unacked;
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::REJECT), static_cast<int>(passesRoutingAuthGate(&verdictCopy)));
    runPipelineIngress(unacked);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "nobody is waiting for an answer");
}

// C34: CodeRabbit on PR #12780. The licensed screening above must not depend on PKI support: in a
// MESHTASTIC_EXCLUDE_PKI build the PKI-shape helper and its check in wantsNoChannelAnswer() were both compiled
// out, so a licensed node answered NO_CHANNEL to a PKI-shaped channel-0 frame from an unknown sender - a frame
// it never tried a key on. The shape check is now compiled in either build. This pins the predicate directly,
// because the native harness builds with PKI support; the excluded build is covered by compiling Router.cpp
// with MESHTASTIC_EXCLUDE_PKI=1. An unlicensed node still answers the same frame (C27's stale-key case, and
// the unknown-key answer is wantsUnknownPublicKeyAnswer()'s, checked first in the gate).
void test_C34_licensed_node_does_not_answer_pki_shaped_frame(void)
{
    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE; // unknown sender: no node, no key, no known license status
    dm.to = LOCAL_NODE;
    dm.id = 0xC3400034;
    dm.channel = 0; // PKI packets carry no channel hash
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = MESHTASTIC_PKC_OVERHEAD + 16; // large enough to be PKI-shaped
    memset(dm.encrypted.bytes, 0xA5, dm.encrypted.size);

    owner.is_licensed = true;
    TEST_ASSERT_FALSE_MESSAGE(wantsNoChannelAnswer(&dm), "a licensed node tried no key, so none is stale");

    owner.is_licensed = false;
    TEST_ASSERT_TRUE_MESSAGE(wantsNoChannelAnswer(&dm), "the same frame is answered when not licensed");
}


// C35: CodeRabbit on PR #12780. nakUndecodable() recorded the (from, id) dedup entry before queueing
// the answer, so an answer that never queued (pool empty, duty cycle, TX queue full) still suppressed
// every later copy - the sender retransmitted into the same silence #12633 is about. The record is now
// written only after sendAckNak() reports the answer queued, so a failed attempt is retried on the
// next copy and still answered only once.
void test_C35_failed_answer_queue_does_not_burn_the_dedup(void)
{
    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC3500035;
    dm.channel = 0xFE; // a channel hash we do not hold (C32)
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = 16;
    memset(dm.encrypted.bytes, 0xA5, dm.encrypted.size);

    pipelineRouting->failAckQueue = true;
    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRouting->ackCalls, "the answer was attempted");

    pipelineRouting->failAckQueue = false;
    runPipelineIngress(dm); // the sender's retransmission must still get its answer
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, pipelineRouting->ackCalls, "a failed queue must not suppress the retry");
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NO_CHANNEL, pipelineRouting->lastAckNak.error);

    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, pipelineRouting->ackCalls, "once queued, one answer per sender and id");
}

// C36: CodeRabbit on PR #12780. The dedup record did not distinguish the error, so a NO_CHANNEL answer
// suppressed a later PKI_UNKNOWN_PUBKEY for the same (from, id) - blocking the signal that makes the
// sender transmit its NodeInfo and recover key exchange - and the other way round. The error is now
// part of the dedup key: each answer goes out once, neither suppresses the other.
void test_C36_no_channel_and_pki_unknown_do_not_suppress_each_other(void)
{
    // Unknown-channel frame (C32's shape) and PKI frame from a sender whose key we do not hold
    // (C23's shape, local key set so the decryptor takes the PKI path), same sender and id,
    // NO_CHANNEL first.
    uint8_t localPub[32], localPriv[32];
    crypto->generateKeyPair(localPub, localPriv);
    crypto->setDHPrivateKey(localPriv);
    mockNodeDB->addNode(LOCAL_NODE);
    mockNodeDB->setPublicKey(LOCAL_NODE, localPub);
    mockNodeDB->addNode(REMOTE_NODE); // heard of, but no key yet

    meshtastic_MeshPacket channelDm = meshtastic_MeshPacket_init_zero;
    channelDm.from = REMOTE_NODE;
    channelDm.to = LOCAL_NODE;
    channelDm.id = 0xC3600036;
    channelDm.channel = 0xFE;
    channelDm.want_ack = true;
    channelDm.hop_start = 3;
    channelDm.hop_limit = 3;
    channelDm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    channelDm.encrypted.size = 16;
    memset(channelDm.encrypted.bytes, 0xA5, channelDm.encrypted.size);

    meshtastic_MeshPacket pkiDm = channelDm;
    pkiDm.channel = 0; // PKI packets carry no channel hash
    pkiDm.encrypted.size = 40;
    memset(pkiDm.encrypted.bytes, 0x5A, pkiDm.encrypted.size);

    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::NAK_NO_CHANNEL), gateVerdict(channelDm));
    TEST_ASSERT_EQUAL(static_cast<int>(RoutingAuthVerdict::NAK_UNKNOWN_PUBKEY), gateVerdict(pkiDm));

    runPipelineIngress(channelDm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NO_CHANNEL, pipelineRouting->lastAckNak.error);

    runPipelineIngress(pkiDm);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, pipelineRouting->ackCalls, "NO_CHANNEL must not suppress PKI_UNKNOWN_PUBKEY");
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, pipelineRouting->lastAckNak.error);

    runPipelineIngress(channelDm);
    runPipelineIngress(pkiDm);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, pipelineRouting->ackCalls, "each answer still only once");

    // Reverse order, fresh id: PKI_UNKNOWN_PUBKEY first must not suppress NO_CHANNEL.
    channelDm.id = 0xC3610036;
    pkiDm.id = channelDm.id;
    runPipelineIngress(pkiDm);
    TEST_ASSERT_EQUAL_UINT32(3, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_PKI_UNKNOWN_PUBKEY, pipelineRouting->lastAckNak.error);

    runPipelineIngress(channelDm);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(4, pipelineRouting->ackCalls, "PKI_UNKNOWN_PUBKEY must not suppress NO_CHANNEL");
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NO_CHANNEL, pipelineRouting->lastAckNak.error);
}

// C37: CodeRabbit on PR #12780. nakUndecodable() asks for the primary channel (index 0), but
// sendLocal() treated index 0 as "no preference" and inferred the destination's stored channel:
// a sender last heard on secondary channel 1 got its NO_CHANNEL answer on channel 1, which it may
// not hold - the exact silence the answer exists to break. The undecodable answer pins its channel
// explicitly and survives sendLocal(); ordinary default-channel messages keep the inference (C38).
void test_C37_no_channel_answer_stays_on_primary_when_sender_known_on_secondary(void)
{
    // A real secondary channel, so inference to it would encode and send rather than fail.
    meshtastic_Channel secondary = meshtastic_Channel_init_default;
    secondary.index = 1;
    secondary.has_settings = true;
    secondary.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(secondary.settings.name, "second", sizeof(secondary.settings.name) - 1);
    secondary.settings.psk.size = 32;
    memset(secondary.settings.psk.bytes, 0xAB, secondary.settings.psk.size);
    channelFile.channels[1] = secondary;
    if (channelFile.channels_count < 2)
        channelFile.channels_count = 2;
    channels.onConfigChanged();
    TEST_ASSERT_EQUAL(0, channels.getPrimaryIndex());
    const int16_t primaryHash = channels.setActiveByIndex(0);
    const int16_t secondaryHash = channels.setActiveByIndex(1);
    TEST_ASSERT_GREATER_OR_EQUAL(0, primaryHash);
    TEST_ASSERT_GREATER_OR_EQUAL(0, secondaryHash);
    TEST_ASSERT_NOT_EQUAL(primaryHash, secondaryHash);

    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->getMeshNode(REMOTE_NODE)->channel = 1; // last heard on the secondary

    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE;
    dm.to = LOCAL_NODE;
    dm.id = 0xC3700037;
    dm.channel = 0xFE; // a channel hash we do not hold (C32)
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = 16;
    memset(dm.encrypted.bytes, 0xA5, dm.encrypted.size);

    pipelineRouting->useRealSendAckNak = true;
    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NO_CHANNEL, pipelineRouting->lastAckNak.error);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRadio->sendCalls, "the answer reached the radio");
    TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE, pipelineRadio->lastSent.to);
    TEST_ASSERT_EQUAL_MESSAGE(primaryHash, pipelineRadio->lastSent.channel,
                              "explicit primary answer must not be inferred onto the sender's stored channel");

    // Ordinary default-channel traffic to the same node still infers its stored channel.
    pipelineRadio->reset();
    meshtastic_MeshPacket *ordinary = packetPool.allocCopy(
        makeDecoded(LOCAL_NODE, REMOTE_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD));
    TEST_ASSERT_NOT_NULL(ordinary);
    TEST_ASSERT_EQUAL(ERRNO_OK, pipelineRouter->sendLocal(ordinary));
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_MESSAGE(secondaryHash, pipelineRadio->lastSent.channel,
                              "default-channel inference is unchanged for ordinary messages");
}

// C38: CodeRabbit on PR #12780. C37's blanket preserve broke ordinary PKI ACKs: a decoded PKI
// request carries channel 0 unresolved, and inference is what selects the sender's stored
// secondary - the only channel it shares. Pinning is now opt-in per caller (undecodable and
// PKI_UNKNOWN/NO_CHANNEL answers on primary); an ordinary ACK still infers.
void test_C38_ordinary_pki_ack_infers_sender_stored_channel(void)
{
    meshtastic_Channel secondary = meshtastic_Channel_init_default;
    secondary.index = 1;
    secondary.has_settings = true;
    secondary.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(secondary.settings.name, "second", sizeof(secondary.settings.name) - 1);
    secondary.settings.psk.size = 32;
    memset(secondary.settings.psk.bytes, 0xAB, secondary.settings.psk.size);
    channelFile.channels[1] = secondary;
    if (channelFile.channels_count < 2)
        channelFile.channels_count = 2;
    channels.onConfigChanged();
    const int16_t primaryHash = channels.setActiveByIndex(0);
    const int16_t secondaryHash = channels.setActiveByIndex(1);
    TEST_ASSERT_NOT_EQUAL(primaryHash, secondaryHash);

    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->getMeshNode(REMOTE_NODE)->channel = 1; // sender shares only the secondary

    // Decoded PKI DM as sniffReceived() sees it: want_ack, channel 0 unresolved.
    meshtastic_MeshPacket dm = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    dm.id = 0xC3800038;
    dm.channel = 0;
    dm.want_ack = true;
    dm.pki_encrypted = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;

    pipelineRouting->useRealSendAckNak = true;
    runPipelineIngress(dm);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(meshtastic_Routing_Error_NONE, pipelineRouting->lastAckNak.error);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRadio->sendCalls, "the ACK reached the radio");
    TEST_ASSERT_EQUAL_MESSAGE(secondaryHash, pipelineRadio->lastSent.channel,
                              "ordinary PKI ACK must infer the sender's stored channel, not pin primary");
}

// C39: CodeRabbit on PR #12780. wantsUnknownPublicKeyAnswer() screened only senders known to be
// unlicensed, so a licensed owner still answered PKI-shaped want_ack frames from unknown/licensed
// senders with PKI_UNKNOWN_PUBKEY - traffic a licensed node must not serve. Same screening as
// wantsNoChannelAnswer() now: licensed + PKI-shaped is never answered.
void test_C39_licensed_node_does_not_answer_unknown_key_pki(void)
{
    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = REMOTE_NODE; // unknown sender: no key held, license status not known
    dm.to = LOCAL_NODE;
    dm.id = 0xC3900039;
    dm.channel = 0;
    dm.want_ack = true;
    dm.hop_start = 3;
    dm.hop_limit = 3;
    dm.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    dm.encrypted.size = MESHTASTIC_PKC_OVERHEAD + 16;
    memset(dm.encrypted.bytes, 0xA5, dm.encrypted.size);

    owner.is_licensed = true;
    TEST_ASSERT_FALSE_MESSAGE(wantsUnknownPublicKeyAnswer(&dm), "a licensed node does not answer PKI-shaped frames");

    owner.is_licensed = false;
    TEST_ASSERT_TRUE_MESSAGE(wantsUnknownPublicKeyAnswer(&dm), "the same frame is answered when not licensed");
}

// C40: CodeRabbit on PR #12780. sendAckNak() reported success on ERRNO_SHOULD_RELEASE, but that
// also covered deliverLocal() dropping a nested loopback (deferred queue full / copy alloc
// failed) - the dedup slot burned for an answer nobody received. The delivery result now
// propagates: queued/sync-delivered is true, dropped is false.
static bool c40Results[5] = {};
static uint8_t c40Pending[5] = {};
void test_C40_dropped_loopback_answer_reports_failure(void)
{
    const uint32_t droppedBefore = pipelineRouter->deferredLocalDropped;
    pipelineModule->hook = []() {
        for (int i = 0; i < 5; i++) { // deferred queue holds 4; the fifth loopback drops
            c40Results[i] =
                pipelineRouting->RoutingModule::sendAckNak(meshtastic_Routing_Error_NONE, LOCAL_NODE, 0xC4000000 + i, 0);
            c40Pending[i] = pipelineRouter->deferredLocalPending();
        }
    };

    meshtastic_MeshPacket dm = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    dm.id = 0xC4000040;
    dm.hop_limit = 2;
    dm.hop_start = 3;
    dm.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(channelEncode(dm)); // module hook runs nested inside dispatch
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32_MESSAGE(1, pipelineModule->calls, "ingress must reach module dispatch");

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, c40Pending[0], "first loopback must defer, not drop or run inline");
    for (int i = 0; i < 4; i++)
        TEST_ASSERT_TRUE_MESSAGE(c40Results[i], "deferred loopback answers count as delivered");
    TEST_ASSERT_FALSE_MESSAGE(c40Results[4], "a dropped loopback must not report success");
    TEST_ASSERT_EQUAL_UINT32(droppedBefore + 1, pipelineRouter->deferredLocalDropped);

    // Top-level self answer still delivers synchronously and reports success.
    TEST_ASSERT_TRUE(pipelineRouting->RoutingModule::sendAckNak(meshtastic_Routing_Error_NONE, LOCAL_NODE, 0xC4000041, 0));
}

// C5: the packet survives (C4) but the identity claim inside it must not land - the pubkey guard
// can't tell a signer from an impersonator replaying its (public) key. Only the write is refused.
void test_N5_unsigned_unicast_nodeinfo_from_signer_does_not_change_name(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);
    mockNodeDB->setLongName(REMOTE_NODE, "Genuine");

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_NODEINFO_APP, SMALL_PAYLOAD);
    mp.xeddsa_signed = false;
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;
    strcpy(user.long_name, "Spoofed");
    strcpy(user.short_name, "SPF");

    TEST_ASSERT_FALSE_MESSAGE(shim.handleReceivedProtobuf(mp, &user), "the packet itself must still be accepted");
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Genuine", mockNodeDB->longName(REMOTE_NODE),
                                     "unsigned unicast NodeInfo from a signer must not rewrite its stored name");
}

// C6: the same exchange signed - the update is authenticated and must land, pinning C5 as a
// targeted refusal rather than a blanket block on unicast NodeInfo from signers.
void test_N6_signed_unicast_nodeinfo_from_signer_changes_name(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);
    mockNodeDB->setLongName(REMOTE_NODE, "Genuine");

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_NODEINFO_APP, SMALL_PAYLOAD);
    mp.xeddsa_signed = true;
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;
    strcpy(user.long_name, "Renamed");
    strcpy(user.short_name, "RNM");

    TEST_ASSERT_FALSE(shim.handleReceivedProtobuf(mp, &user));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Renamed", mockNodeDB->longName(REMOTE_NODE),
                                     "a signed update from a signer must still be learned");
}

// C7: a node that has never signed is unaffected - the ordinary case for most of the mesh.
void test_N7_unsigned_unicast_nodeinfo_from_nonsigner_changes_name(void)
{
    mockNodeDB->addNode(REMOTE_NODE); // signer bit clear
    mockNodeDB->setLongName(REMOTE_NODE, "Genuine");

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_NODEINFO_APP, SMALL_PAYLOAD);
    mp.xeddsa_signed = false;
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;
    strcpy(user.long_name, "Renamed");
    strcpy(user.short_name, "RNM");

    TEST_ASSERT_FALSE(shim.handleReceivedProtobuf(mp, &user));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Renamed", mockNodeDB->longName(REMOTE_NODE),
                                     "non-signer identity learning must be unaffected");
}

// N14: the channel stored for a node (NodeInfoLite::channel) is the one we reply to it on, and
// StoreForwardModule::replayChannelFor() replays a PKI history request's broadcasts from it. Only a
// channel-encrypted NodeInfo proves the sender holds that channel's key. A PKI NodeInfo decodes as
// channel 0 whatever the sender holds, so if it were learned, any key holder could point its stored
// channel at a private primary channel and get that channel's history back from a store-and-forward server.
void test_N14_pki_nodeinfo_keeps_the_stored_channel(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->getMeshNode(REMOTE_NODE)->channel = 2;

    NodeInfoTestShim shim;
    meshtastic_MeshPacket mp = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_NODEINFO_APP, SMALL_PAYLOAD);
    mp.pki_encrypted = true; // decoded as channel 0
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;
    strcpy(user.long_name, "Renamed");

    TEST_ASSERT_FALSE(shim.handleReceivedProtobuf(mp, &user));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("Renamed", mockNodeDB->longName(REMOTE_NODE), "the identity update itself still lands");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(2, mockNodeDB->getMeshNode(REMOTE_NODE)->channel,
                                    "a PKI NodeInfo must not change the stored channel");
    TEST_ASSERT_FALSE_MESSAGE(nodeInfoLiteChannelProven(mockNodeDB->getMeshNode(REMOTE_NODE)),
                              "a PKI NodeInfo proves no channel");

    // Control: the same NodeInfo heard on channel 1 does move it.
    mp.pki_encrypted = false;
    mp.channel = 1;
    TEST_ASSERT_FALSE(shim.handleReceivedProtobuf(mp, &user));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, mockNodeDB->getMeshNode(REMOTE_NODE)->channel,
                                    "a channel-encrypted NodeInfo sets the stored channel");
    TEST_ASSERT_TRUE_MESSAGE(nodeInfoLiteChannelProven(mockNodeDB->getMeshNode(REMOTE_NODE)),
                             "and proves it, so a store-and-forward server may replay that channel to it");
}

// ---------------------------------------------------------------------------
// N8-N11: the 12h reply-suppression window.
//
// The stamp is uptime SECONDS, not milliseconds: entries live for as long as the node stays in the
// DB, so a 32-bit millisecond stamp aliased back into the window once uptime passed 49.7 days and
// suppressed a legitimate reply for up to 12h. Driven through Time::setTestMillis() rather than by
// waiting.
// ---------------------------------------------------------------------------

static constexpr uint32_t kSuppressSecs = 12 * 60 * 60;

// Deliver a NodeInfo request from `sender` and report whether we would reply to it.
static bool wouldReplyToNodeInfoRequest(NodeInfoTestShim &shim, NodeNum sender)
{
    meshtastic_MeshPacket mp = makeDecoded(sender, NODENUM_BROADCAST, meshtastic_PortNum_NODEINFO_APP, SMALL_PAYLOAD);
    mp.decoded.want_response = true;
    meshtastic_User user = meshtastic_User_init_zero;
    user.is_licensed = owner.is_licensed;

    shim.handleReceivedProtobuf(mp, &user);

    NodeInfoTestShim::currentRequest = &mp;
    meshtastic_MeshPacket *reply = shim.allocReply();
    NodeInfoTestShim::currentRequest = nullptr;

    if (reply) {
        packetPool.release(reply);
        return true;
    }
    return false;
}

// Step the injected clock the way the main loop does - advance, then publish the wrap carry.
static void advanceUptime(uint32_t deltaMs)
{
    Time::advanceTestMillis(deltaMs);
    Time::serviceMonotonic();
}

void test_N8_second_request_inside_the_window_is_suppressed(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    Time::setTestMillis(60 * 1000);
    Time::serviceMonotonic();

    NodeInfoTestShim shim;
    TEST_ASSERT_TRUE_MESSAGE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE), "first request must be answered");

    advanceUptime(60 * 60 * 1000); // 1h later, well inside the 12h window
    TEST_ASSERT_FALSE_MESSAGE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE), "repeat request inside 12h must be suppressed");
}

void test_N9_request_after_the_window_is_answered(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    Time::setTestMillis(60 * 1000);
    Time::serviceMonotonic();

    NodeInfoTestShim shim;
    TEST_ASSERT_TRUE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE));

    advanceUptime((kSuppressSecs + 60) * 1000); // 12h + a minute
    TEST_ASSERT_TRUE_MESSAGE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE), "request after 12h must be answered");
}

// The regression. A stamp is only aliased by a counter that wraps underneath it, so the failure
// needs a *full* 2^32 ms of uptime to elapse, not merely a crossing of the boundary: with 32-bit
// millisecond stamps `now - stamp` then computes as 0 and the sender looks like it was answered
// this instant. Uptime seconds do not wrap for 136 years, so the entry reads as ~49.7 days old.
void test_N10_stale_stamp_does_not_alias_after_a_full_wrap(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    Time::setTestMillis(0x80000000u); // ~24.8 days of uptime
    Time::serviceMonotonic();

    NodeInfoTestShim shim;
    TEST_ASSERT_TRUE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE));

    // A whole millis() cycle, in two serviced halves - one publish per window is the contract.
    advanceUptime(0x80000000u);
    advanceUptime(0x80000000u);

    TEST_ASSERT_TRUE_MESSAGE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE),
                             "a stamp one full wrap old must read as ~49.7 days, not as this instant");
}

// Suppression must still behave normally either side of the boundary: still suppressing inside the
// window, and answering again once 12h have passed, with the stamp and the reading on opposite
// sides of the wrap.
void test_N11_window_still_applies_across_the_wrap(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    Time::setTestMillis(0xFFFF0000u); // just short of the wrap
    Time::serviceMonotonic();

    NodeInfoTestShim shim;
    TEST_ASSERT_TRUE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE));

    advanceUptime(0x20000u); // ~131s later, and now past the wrap
    TEST_ASSERT_FALSE_MESSAGE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE),
                              "the window must still bite when the stamp sits the other side of the wrap");

    advanceUptime((kSuppressSecs + 60) * 1000);
    TEST_ASSERT_TRUE_MESSAGE(wouldReplyToNodeInfoRequest(shim, REMOTE_NODE),
                             "and must still release once 12h have passed across the wrap");
}

void test_L1_licensed_nodeinfo_publishes_public_key(void)
{
    owner.is_licensed = true;
    owner.public_key.size = 32;
    memset(owner.public_key.bytes, 0x5A, owner.public_key.size);

    NodeInfoTestShim shim;
    meshtastic_MeshPacket *reply = shim.allocReply();
    TEST_ASSERT_NOT_NULL(reply);
    meshtastic_User published = meshtastic_User_init_zero;
    TEST_ASSERT_TRUE(
        pb_decode_from_bytes(reply->decoded.payload.bytes, reply->decoded.payload.size, &meshtastic_User_msg, &published));
    TEST_ASSERT_TRUE(published.is_licensed);
    TEST_ASSERT_EQUAL(32, published.public_key.size);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(owner.public_key.bytes, published.public_key.bytes, 32);
    packetPool.release(reply);
}

void test_L2_licensed_identity_key_is_generated_and_preserved(void)
{
    owner.is_licensed = true;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.security = meshtastic_Config_SecurityConfig_init_zero;

    TEST_ASSERT_TRUE(mockNodeDB->generateCryptoKeyPair());
    uint8_t privateKey[32], publicKey[32];
    memcpy(privateKey, config.security.private_key.bytes, sizeof(privateKey));
    memcpy(publicKey, config.security.public_key.bytes, sizeof(publicKey));
    const NodeNum migratedNodeNum = myNodeInfo.my_node_num;
    TEST_ASSERT_NOT_EQUAL(LOCAL_NODE, migratedNodeNum);
    TEST_ASSERT_TRUE(mockNodeDB->licensedIdentityMigrationPending);

    MockMeshService mockService;
    service = &mockService;
    TEST_ASSERT_TRUE(mockNodeDB->notifyPendingLicensedIdentityMigration());
    TEST_ASSERT_EQUAL(1, mockService.notificationCount);
    TEST_ASSERT_FALSE(mockNodeDB->licensedIdentityMigrationPending);
    TEST_ASSERT_FALSE(mockNodeDB->notifyPendingLicensedIdentityMigration());
    TEST_ASSERT_EQUAL(1, mockService.notificationCount);
    service = pipelineService;

    config.security.public_key.size = 0;
    owner.public_key.size = 0;
    TEST_ASSERT_TRUE(mockNodeDB->generateCryptoKeyPair());
    TEST_ASSERT_EQUAL(migratedNodeNum, myNodeInfo.my_node_num);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(privateKey, config.security.private_key.bytes, sizeof(privateKey));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(publicKey, config.security.public_key.bytes, sizeof(publicKey));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(publicKey, owner.public_key.bytes, sizeof(publicKey));
}

void test_L3_factory_config_reset_preserves_valid_identity_private_key(void)
{
    uint8_t publicKey[32], privateKey[32];
    crypto->generateKeyPair(publicKey, privateKey);
    config.has_security = true;
    config.security.private_key.size = 32;
    memcpy(config.security.private_key.bytes, privateKey, sizeof(privateKey));

    mockNodeDB->installDefaultsPreservingIdentity();
    TEST_ASSERT_EQUAL(32, config.security.private_key.size);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(privateKey, config.security.private_key.bytes, sizeof(privateKey));
    TEST_ASSERT_EQUAL(0, config.security.public_key.size);

    owner.is_licensed = true;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    TEST_ASSERT_TRUE(mockNodeDB->generateCryptoKeyPair());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(privateKey, config.security.private_key.bytes, sizeof(privateKey));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(publicKey, config.security.public_key.bytes, sizeof(publicKey));
}

void test_L4_licensed_low_entropy_identity_is_regenerated(void)
{
    static const uint8_t compromisedPublicKey[32] = {
        0xac, 0xaf, 0x8c, 0x1c, 0x3c, 0x1c, 0x37, 0xac, 0x4f, 0x03, 0xa1, 0xe9, 0xfc, 0x37, 0x23, 0x29,
        0xc8, 0xa3, 0x5d, 0x7f, 0x05, 0x26, 0xeb, 0x00, 0xbd, 0x26, 0xb8, 0x2e, 0xb1, 0x94, 0x7d, 0x24,
    };
    owner.is_licensed = true;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0xA5, 32);
    config.security.public_key.size = 32;
    memcpy(config.security.public_key.bytes, compromisedPublicKey, sizeof(compromisedPublicKey));
    TEST_ASSERT_TRUE(mockNodeDB->checkLowEntropyPublicKey(config.security.public_key));

    uint8_t oldPrivateKey[32];
    memcpy(oldPrivateKey, config.security.private_key.bytes, sizeof(oldPrivateKey));
    TEST_ASSERT_TRUE(mockNodeDB->generateCryptoKeyPair());
    TEST_ASSERT_TRUE(mockNodeDB->keyIsLowEntropy);
    TEST_ASSERT_FALSE(mockNodeDB->checkLowEntropyPublicKey(config.security.public_key));
    TEST_ASSERT_FALSE(memcmp(oldPrivateKey, config.security.private_key.bytes, sizeof(oldPrivateKey)) == 0);
}

// ===========================================================================
// Group E - decoded-ingress policy (checkXeddsaReceivePolicy)
// ===========================================================================
// Already-decoded packets never reach perhapsDecode's crypto path (it early-returns), so
// plaintext-MQTT downlink applies this policy function directly at ingress (MQTT.cpp). These
// tests drive it the same way, with decoded packets.
// End-to-end MQTT wiring is covered in test_mqtt.

// E1: unsigned broadcast from a known signer -> accepted unmarked under Balanced, exactly as on the
// RF path (A4). Only Strict drops for a missing signature; the signer's identity is guarded by
// NodeDB::refusesUnsignedIdentity instead.
void test_E1_decoded_unsigned_broadcast_from_signer_accepted(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// E2: unsigned broadcast from a non-signer -> accepted.
void test_E2_decoded_unsigned_broadcast_from_nonsigner_accepted(void)
{
    mockNodeDB->addNode(REMOTE_NODE); // signer bit clear

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// E3: valid signature with a known key -> accepted, marked verified, signer bit learned.
void test_E3_decoded_valid_signature_verified_and_learns_signer(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);

    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));
    TEST_ASSERT_TRUE(p.xeddsa_signed);
    TEST_ASSERT_TRUE_MESSAGE(remoteSignerBit(), "verified signature must set the signer bit");
}

// E4: corrupted signature with a known key -> dropped.
void test_E4_decoded_bad_signature_dropped(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);
    p.decoded.xeddsa_signature.bytes[0] ^= 0xFF;

    TEST_ASSERT_FALSE(checkXeddsaReceivePolicy(&p));
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// E6: Balanced accepts unsigned unicast from a signer for legacy compatibility.
void test_E6_decoded_unsigned_unicast_from_signer_accepted(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_PRIVATE_APP, SMALL_PAYLOAD);

    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));
}

// E8: a crafted partial (non-0, non-64) signature is malformed - honest senders emit only 0 or 64
// bytes - and is dropped in every mode, like a bad signature. Accepting it as "unsigned" would let a
// forger keep junk in the field that clients and later relays might misread as a signature.
void test_E8_decoded_partial_signature_from_signer_dropped(void)
{
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setSignerBit(REMOTE_NODE, true);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, 146);
    p.decoded.xeddsa_signature.size = XEDDSA_SIGNATURE_SIZE - 1;
    memset(p.decoded.xeddsa_signature.bytes, 0xCD, p.decoded.xeddsa_signature.size);

    TEST_ASSERT_FALSE_MESSAGE(checkXeddsaReceivePolicy(&p), "partial signature from a signer must be dropped");
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// E9: the malformed-size reject is unconditional - a partial signature is dropped even from a
// node we've never seen sign (an honest sender never emits a 1..63-byte signature field).
void test_E9_decoded_partial_signature_from_nonsigner_dropped(void)
{
    mockNodeDB->addNode(REMOTE_NODE); // signer bit clear

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    p.decoded.xeddsa_signature.size = 10;
    memset(p.decoded.xeddsa_signature.bytes, 0x5A, p.decoded.xeddsa_signature.size);

    TEST_ASSERT_FALSE_MESSAGE(checkXeddsaReceivePolicy(&p), "partial signature must be dropped as malformed");
}

// E14: the reason this change exists. A signed broadcast reply (a tapback: the client sets reply_id
// on an outgoing text, firmware signs the broadcast) has its reply_id in the Data envelope, outside
// the signed payload. Channel crypto is AES-CTR with no MAC, so before this binding a listener
// holding the PSK could re-point a signed tapback at a different message and it would still verify.
void test_E14_decoded_signed_reply_retargeted_reply_id_dropped(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    p.decoded.reply_id = 0x5555AAAA;
    signWithCurrentKey(&p);

    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));
    TEST_ASSERT_TRUE(p.xeddsa_signed);

    p.decoded.reply_id ^= 1; // re-point the tapback at a different message
    TEST_ASSERT_FALSE_MESSAGE(checkXeddsaReceivePolicy(&p), "a retargeted reply must fail verification");
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// E15: the same for request_id. Nothing broadcast carries one today, so this is forward cover for
// any future signed packet that does - and for licensed mode, where unicasts are signed.
void test_E15_decoded_signed_response_retargeted_request_id_dropped(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    p.decoded.request_id = 0xAAAA5555;
    signWithCurrentKey(&p);

    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));
    p.decoded.request_id ^= 1;
    TEST_ASSERT_FALSE_MESSAGE(checkXeddsaReceivePolicy(&p), "a retargeted response must fail verification");
}

// E17: the other half of the reaction attack. A reaction is a TEXT_MESSAGE carrying the emoji in
// the payload, reply_id naming the message reacted to, and the emoji flag telling the client to
// render it as a reaction. Binding reply_id alone would still let a PSK holder flip that flag and
// turn a signed reply into a signed reaction - or the reverse - on a message the sender never saw.
void test_E17_decoded_signed_reaction_emoji_flag_flip_dropped(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    p.decoded.reply_id = 0x5555AAAA;
    p.decoded.emoji = 1;
    signWithCurrentKey(&p);

    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));
    TEST_ASSERT_TRUE(p.xeddsa_signed);

    p.decoded.emoji = 0; // render the reaction as a plain reply instead
    TEST_ASSERT_FALSE_MESSAGE(checkXeddsaReceivePolicy(&p), "flipping the emoji flag must fail verification");
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

// E18: bitfield bit 0 is OK_TO_MQTT, the sender's consent to being uploaded to a public broker, and
// MQTT.cpp reads it to decide. Unsigned, a PSK holder could set it on a message the sender marked
// private and no gateway would know the difference. Stripping the optional field is covered too,
// since presence is signed separately from the value.
void test_E18_decoded_signed_broadcast_bitfield_tamper_dropped(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    p.decoded.has_bitfield = true;
    p.decoded.bitfield = 0; // sender withheld MQTT consent
    signWithCurrentKey(&p);

    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));

    meshtastic_MeshPacket granted = p;
    granted.decoded.bitfield |= BITFIELD_OK_TO_MQTT_MASK;
    TEST_ASSERT_FALSE_MESSAGE(checkXeddsaReceivePolicy(&granted), "granting MQTT consent in flight must fail verification");

    meshtastic_MeshPacket stripped = p;
    stripped.decoded.has_bitfield = false;
    stripped.decoded.bitfield = 0;
    TEST_ASSERT_FALSE_MESSAGE(checkXeddsaReceivePolicy(&stripped), "stripping the bitfield must fail verification");
}

// E19: `to` lives in the cleartext header and relays never rewrite it, but it was outside the
// signature. A signed broadcast could be re-addressed as a direct message and still verify,
// delivering a public statement as an apparent private one from the same signer.
void test_E19_decoded_signed_broadcast_readdressed_as_dm_dropped(void)
{
    uint8_t pub[32], priv[32];
    crypto->generateKeyPair(pub, priv);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, pub);

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    signWithCurrentKey(&p);
    TEST_ASSERT_TRUE(checkXeddsaReceivePolicy(&p));

    p.to = LOCAL_NODE; // re-addressed from the channel to us
    TEST_ASSERT_FALSE_MESSAGE(checkXeddsaReceivePolicy(&p), "a re-addressed broadcast must fail verification");
    TEST_ASSERT_FALSE(p.xeddsa_signed);
}

void setup()
{
    initializeTestEnvironment();
    AirTime *savedAirTime = airTime;
    meshtastic::NodeStatus *savedNodeStatus = nodeStatus;
    AirTime testAirTime;
    meshtastic::NodeStatus testNodeStatus;
    airTime = &testAirTime;
    nodeStatus = &testNodeStatus;

    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
    pipelineRouter = new AuthPipelineRouter();
    auto pipelineRadioOwner = std::make_unique<AuthPipelineRadio>();
    pipelineRadio = pipelineRadioOwner.get();
    pipelineRouter->addInterface(std::move(pipelineRadioOwner));
    router = pipelineRouter;
    routingModule = pipelineRouting = new AuthPipelineRoutingModule();
    pipelineModule = new AuthPipelineModule();
    service = pipelineService = new MeshService();
    mqtt = pipelineMqtt = new AuthPipelineMqtt();

    UNITY_BEGIN();

    printf("\n=== Group A: receive-side accept/reject ===\n");
    RUN_TEST(test_A1_valid_signature_accepted_and_learns_signer);
    RUN_TEST(test_A2_bad_signature_dropped);
    RUN_TEST(test_A3_signed_no_pubkey_accepted_unverified);
    RUN_TEST(test_A4_balanced_accepts_unsigned_broadcast_from_signer);
    RUN_TEST(test_A5_unsigned_broadcast_from_nonsigner_accepted);
    RUN_TEST(test_A6_unsigned_unicast_from_signer_accepted);
    RUN_TEST(test_A10_compatible_accepts_unsigned_broadcast_from_signer);
    RUN_TEST(test_A11_strict_rejects_unsigned_all_portnums_destinations_and_sizes);
    RUN_TEST(test_A12_strict_rejects_signed_packet_without_key);
    RUN_TEST(test_A13_strict_accepts_locally_authenticated_pki_packet);
    RUN_TEST(test_A13b_strict_rejects_spoofed_pki_flag_on_encrypted_ingress);
    RUN_TEST(test_A14_strict_bootstraps_identity_bound_signed_nodeinfo);
    RUN_TEST(test_A15_strict_rejects_nodeinfo_key_without_identity_binding);
    RUN_TEST(test_A16_compatible_rejects_invalid_first_contact_nodeinfo);
#if WARM_NODE_COUNT > 0
    RUN_TEST(test_A17_strict_verifies_signer_from_warm_key_store);
#endif
    RUN_TEST(test_A18_strict_accepts_unsigned_on_aead_channel);
    RUN_TEST(test_A19_strict_accepts_unverifiable_signature_on_aead_channel);
    RUN_TEST(test_A20_bad_signature_dropped_on_aead_channel);
    RUN_TEST(test_A21_signed_nodeinfo_advertising_another_key_dropped);
    RUN_TEST(test_A22_signed_nodeinfo_with_unbound_stored_key_dropped);
    RUN_TEST(test_A23_consistent_signed_nodeinfo_reply_accepted);
    RUN_TEST(test_A24_strict_accepts_unsigned_ack);
    RUN_TEST(test_A25_strict_accepts_unsigned_traceroute);
    RUN_TEST(test_A26_traceroute_signature_ignored);
    RUN_TEST(test_A27_strict_accepts_unsigned_key_verification);

    printf("\n=== Group B: send-side signing policy ===\n");
    RUN_TEST(test_B1_local_broadcast_is_signed);
    RUN_TEST(test_B2_local_unicast_not_signed);
    RUN_TEST(test_B3_local_oversized_broadcast_not_signed);
    RUN_TEST(test_B4_all_broadcast_sizes_deliverable_no_deadband);
    RUN_TEST(test_B5_preset_signature_on_local_packet_cleared);
    RUN_TEST(test_B6_rich_shape_sweep_no_deadband);
    RUN_TEST(test_B7_infrastructure_port_signing_matrix);
    RUN_TEST(test_B8_licensed_broadcast_and_unicast_are_signed);
    RUN_TEST(test_B9_licensed_unicast_never_uses_pki_encryption);
    RUN_TEST(test_B10_licensed_oversized_unicast_remains_unsigned);
    RUN_TEST(test_B11_normal_unicast_still_uses_pki);
    RUN_TEST(test_B12_licensed_receiver_does_not_decrypt_pki);
    RUN_TEST(test_B13_licensed_port_and_destination_signing_matrix);
    RUN_TEST(test_B14_ack_with_no_usable_channel_falls_back_to_pkc);
    RUN_TEST(test_B15_ack_with_no_channel_and_no_key_still_fails);
    RUN_TEST(test_B16_non_ack_on_unusable_channel_still_fails);
    RUN_TEST(test_B17_ack_on_a_usable_channel_stays_on_the_channel);
    RUN_TEST(test_B18_compatible_does_not_sign);
    RUN_TEST(test_B19_aead_channel_broadcast_not_signed);
    RUN_TEST(test_B20_licensed_compatible_does_not_sign);
    RUN_TEST(test_B21_unicast_nodeinfo_signing_follows_policy);
    RUN_TEST(test_B22_traceroute_never_signed);
    RUN_TEST(test_B23_unicast_position_signing_follows_policy);
    RUN_TEST(test_B24_licensed_ack_carries_proof_not_signature);

    printf("\n=== Group C: routing pipeline authentication ordering ===\n");
    RUN_TEST(test_C1_invalid_first_copy_does_not_poison_valid_same_id);
    RUN_TEST(test_C2_invalid_ordinary_duplicate_has_no_cancel_or_delivery_effects);
    RUN_TEST(test_C3_invalid_repeated_packet_cannot_ack_or_change_retry_state);
    RUN_TEST(test_C4_invalid_fallback_packet_cannot_relay);
    RUN_TEST(test_C5_invalid_upgrade_cannot_remove_pending_valid_send);
    RUN_TEST(test_C6_opaque_unknown_channel_is_relay_only);
    RUN_TEST(test_C7_strict_rejects_unsigned_decoded_simradio_ingress);
    RUN_TEST(test_C8_trusted_local_decoded_delivery_is_not_filtered);
    RUN_TEST(test_C9_known_channel_malformed_plaintext_has_no_pipeline_effects);
    RUN_TEST(test_C10_legacy_channel_dm_failure_has_no_pipeline_effects);
    RUN_TEST(test_C11_malformed_pki_plaintext_has_no_pipeline_effects);
    RUN_TEST(test_C12_exact_authenticated_replay_reuses_verdict_without_collision_bypass);
    RUN_TEST(test_C13_failed_initial_reliable_send_does_not_retry);
    RUN_TEST(test_C14_duty_cycle_limited_reliable_send_remains_pending);
    RUN_TEST(test_C15_reliable_unicast_tracks_five_total_attempts);
    RUN_TEST(test_C16_reliable_broadcast_keeps_three_total_attempts);
    RUN_TEST(test_C17_colliding_channel_hash_foreign_broadcast_is_relay_only);
    RUN_TEST(test_C18_inbound_ack_proof_status_is_cleared_before_modules_and_phone);
    RUN_TEST(test_C19_proven_ack_reaches_phone_as_valid);
    RUN_TEST(test_C20_opaque_pki_dm_is_uplinked_to_mqtt_once);
    RUN_TEST(test_C21_overheard_nodeinfo_reply_marks_sender_heard);
    RUN_TEST(test_C22_skipped_neighborinfo_still_marks_sender_heard);
    RUN_TEST(test_C23_pki_dm_from_unknown_key_is_answered_with_pki_unknown_pubkey);
    RUN_TEST(test_C24_pki_dm_decrypts_once_the_senders_key_is_known);
    RUN_TEST(test_C25_a_second_copy_of_an_answered_frame_is_not_answered_again);
#if WARM_NODE_COUNT > 0
    RUN_TEST(test_C26_a_sender_whose_key_is_in_the_warm_store_is_answered_no_channel);
#endif
    RUN_TEST(test_C27_pki_dm_from_a_stale_key_is_answered_with_no_channel);
    RUN_TEST(test_C28_signature_failing_our_key_is_relayed_opaquely);
    RUN_TEST(test_C29_signature_failing_our_key_to_or_from_us_is_rejected);
    RUN_TEST(test_C30_only_key_dependent_signature_failures_relay_opaquely);
    RUN_TEST(test_C31_signature_mismatch_on_a_zero_hash_channel_is_not_uplinked_as_pki);
    RUN_TEST(test_C32_unknown_channel_dm_is_answered_with_no_channel);
    RUN_TEST(test_C33_undecodable_channel_dm_is_answered_with_no_channel);
    RUN_TEST(test_C34_licensed_node_does_not_answer_pki_shaped_frame);
    RUN_TEST(test_C35_failed_answer_queue_does_not_burn_the_dedup);
    RUN_TEST(test_C36_no_channel_and_pki_unknown_do_not_suppress_each_other);
    RUN_TEST(test_C37_no_channel_answer_stays_on_primary_when_sender_known_on_secondary);
    RUN_TEST(test_C38_ordinary_pki_ack_infers_sender_stored_channel);
    RUN_TEST(test_C39_licensed_node_does_not_answer_unknown_key_pki);
    RUN_TEST(test_C40_dropped_loopback_answer_reports_failure);
    printf("\n=== Group N: NodeInfoModule authentication ===\n");
    RUN_TEST(test_N1_unsigned_nodeinfo_from_signer_dropped);
    RUN_TEST(test_N2_signed_nodeinfo_from_signer_not_dropped);
    RUN_TEST(test_N3_unsigned_nodeinfo_from_nonsigner_not_dropped);
    RUN_TEST(test_N12_compatible_unsigned_nodeinfo_from_signer_not_dropped);
    RUN_TEST(test_N13_unsigned_nodeinfo_from_signer_on_aead_channel_not_dropped);
    RUN_TEST(test_N5_unsigned_unicast_nodeinfo_from_signer_does_not_change_name);
    RUN_TEST(test_N6_signed_unicast_nodeinfo_from_signer_changes_name);
    RUN_TEST(test_N7_unsigned_unicast_nodeinfo_from_nonsigner_changes_name);
    RUN_TEST(test_N14_pki_nodeinfo_keeps_the_stored_channel);
    RUN_TEST(test_N8_second_request_inside_the_window_is_suppressed);
    RUN_TEST(test_N9_request_after_the_window_is_answered);
    RUN_TEST(test_N10_stale_stamp_does_not_alias_after_a_full_wrap);
    RUN_TEST(test_N11_window_still_applies_across_the_wrap);

    printf("\n=== Group L: licensed identity and plaintext signing ===\n");
    RUN_TEST(test_L1_licensed_nodeinfo_publishes_public_key);
    RUN_TEST(test_L2_licensed_identity_key_is_generated_and_preserved);
    RUN_TEST(test_L3_factory_config_reset_preserves_valid_identity_private_key);
    RUN_TEST(test_L4_licensed_low_entropy_identity_is_regenerated);

    printf("\n=== Group E: decoded-ingress policy ===\n");
    RUN_TEST(test_E1_decoded_unsigned_broadcast_from_signer_accepted);
    RUN_TEST(test_E2_decoded_unsigned_broadcast_from_nonsigner_accepted);
    RUN_TEST(test_E3_decoded_valid_signature_verified_and_learns_signer);
    RUN_TEST(test_E4_decoded_bad_signature_dropped);
    RUN_TEST(test_E6_decoded_unsigned_unicast_from_signer_accepted);
    RUN_TEST(test_E8_decoded_partial_signature_from_signer_dropped);
    RUN_TEST(test_E9_decoded_partial_signature_from_nonsigner_dropped);
    RUN_TEST(test_E14_decoded_signed_reply_retargeted_reply_id_dropped);
    RUN_TEST(test_E15_decoded_signed_response_retargeted_request_id_dropped);
    RUN_TEST(test_E17_decoded_signed_reaction_emoji_flag_flip_dropped);
    RUN_TEST(test_E18_decoded_signed_broadcast_bitfield_tamper_dropped);
    RUN_TEST(test_E19_decoded_signed_broadcast_readdressed_as_dm_dropped);

    const int result = UNITY_END();
    airTime = savedAirTime;
    nodeStatus = savedNodeStatus;
    exit(result);
}

void loop() {}

#else // XEdDSA or PKI excluded

void setUp(void) {}
void tearDown(void) {}
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}
void loop() {}

#endif
