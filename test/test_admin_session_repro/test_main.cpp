// Deterministic reproduction of the admin session-key behavior discussed on PR #10669
// (ndoo's "Admin message without session_key!" report), plus the remote-vs-local redaction of
// secret material in admin GET responses, plus the request/response pairing that decides which
// admin responses are accepted at all (a request without a pinned key binds its response to the
// channel the request went out on, or a slot with the same hash and key), plus the PKC marking of replies to PKC admin requests,
// plus the origin check on local (from == 0) admin.
//
// Drives the REAL incoming-admin path (AdminModule::handleReceivedProtobuf) with a remote
// (from != 0) PKC-authorized set_owner, exercising the exact checkPassKey/setPassKey gate.
// A local (from == 0) admin bypasses that gate, so the bug only reproduces from != 0.
//
// Because from == 0 skips the admin_key and session checks, AdminModule accepts it only when
// MeshModule::callModules() is dispatching that exact packet with currentRequestSource
// RX_SRC_USER or RX_SRC_LOCAL. Ingress (RadioLibInterface, MQTT, UDP) already drops from == 0;
// this gate keeps a forged one from becoming unauthenticated remote admin if a path ever misses
// that drop (the external from == 0 report). Relaxing it to a bare `mp.from == 0` check brings
// back that report's scenario: any setter, up to factory_reset, accepted without credentials.
//
// The ack AdminModule::handleReceivedProtobuf() answers a remote PKC setter with is a ROUTING
// packet, which perhapsEncode() (src/mesh/Router.cpp) never sends over PKC. Flagged pki_encrypted
// like the admin replies that carry data, it fails to encode with PKI_FAILED and is dropped: the
// requester then hears an ack only by retransmitting the request, and never for a commit that
// retunes the radio before the retransmission lands. Of the replies to a remote request, only the
// save's gates a deferred retune (MeshService::awaitAckBeforeRadioConfig).

#include "MeshTypes.h" // include BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#if !(MESHTASTIC_EXCLUDE_PKI)

#include "UptimeClock.h"
#include "mesh/Channels.h"
#include "mesh/NodeDB.h"
#include "mesh/Router.h" // perhapsEncode(); router global: allocErrorResponse() allocates the ack through it
#include "mesh/mesh-pb-constants.h"
#include "modules/AdminModule.h"
#include "support/AdminModuleTestShim.h"
#include "support/MockMeshService.h"
#include <cstring>

static constexpr NodeNum LOCAL_NODE = 0x0A0A0A0A;
static constexpr NodeNum ADMIN_NODE = 0x0B0B0B0B;   // authorized admin, sends remote admin to us
static constexpr NodeNum QUERIED_NODE = 0x0C0C0C0C; // a remote we send admin requests to
static constexpr NodeNum STRANGER_NODE = 0x0D0D0D0D;
static const uint8_t ADMIN_KEY[32] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb,
                                      0xcc, 0xdd, 0xee, 0xff, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                      0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x20};

// MeshService assigns every outgoing packet an id before noteOutgoingAdminRequest sees it, and
// setReplyTo echoes it back as decoded.request_id, so the pairing is keyed on it.
static constexpr uint32_t REQUEST_ID = 0x5EED0001;
static const uint8_t QUERIED_KEY[32] = {0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCa, 0xCb,
                                        0xCc, 0xCd, 0xCe, 0xCf, 0xD0, 0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6,
                                        0xD7, 0xD8, 0xD9, 0xDa, 0xDb, 0xDc, 0xDd, 0xDe, 0xDf, 0xE0};

// NodeDB with injectable nodes, so a destination can have a stored public key to pin.
class MockNodeDB : public NodeDB
{
  public:
    void clearTestNodes()
    {
        testNodes.clear();
        meshNodes = &testNodes;
        numMeshNodes = 0;
    }

    // channel: the channel the node was last heard on, which a DM to it with channel 0 goes out on
    void addNodeWithKey(NodeNum num, const uint8_t *key, uint8_t channel = 0)
    {
        meshtastic_NodeInfoLite n = meshtastic_NodeInfoLite_init_zero;
        n.num = num;
        n.channel = channel;
        if (key) {
            n.public_key.size = 32;
            memcpy(n.public_key.bytes, key, 32);
        }
        testNodes.push_back(n);
        meshNodes = &testNodes;
        numMeshNodes = testNodes.size();
    }

    std::vector<meshtastic_NodeInfoLite> testNodes;
};

static MockMeshService *mockService = nullptr;
static AdminModuleTestShim *admin = nullptr;
static MockNodeDB *mockNodeDB = nullptr;
static Router *savedRouter = nullptr;

// The ack is built through the router; nothing here sends it.
class ReplyAllocRouter : public Router
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
};
static ReplyAllocRouter *replyAllocRouter = nullptr;

// A remote, PKC-authorized set_owner. `session` (if non-empty) is the session_passkey the client presents.
static meshtastic_MeshPacket makeRemoteSetOwner(const char *newLongName, const uint8_t *session, size_t sessionLen,
                                                meshtastic_AdminMessage &out)
{
    out = meshtastic_AdminMessage_init_zero;
    out.which_payload_variant = meshtastic_AdminMessage_set_owner_tag;
    strncpy(out.set_owner.long_name, newLongName, sizeof(out.set_owner.long_name) - 1);
    if (session) {
        out.session_passkey.size = sessionLen;
        memcpy(out.session_passkey.bytes, session, sessionLen);
    }

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = ADMIN_NODE; // REMOTE: this is what makes the session gate apply
    mp.channel = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.pki_encrypted = true; // arrived over PKC
    mp.public_key.size = 32;
    memcpy(mp.public_key.bytes, ADMIN_KEY, 32); // matches config.security.admin_key[0] -> authorized
    return mp;
}

// A get_module_config_response carrying a remote_hardware pin list, as a remote would answer.
// This is the class of message that short-circuited auth: no session passkey, sender need not
// hold an admin key. handleGetModuleConfigResponse() stamps mp.from into the pin table.
static meshtastic_MeshPacket makeModuleConfigResponse(NodeNum from, meshtastic_AdminMessage &out)
{
    out = meshtastic_AdminMessage_init_zero;
    out.which_payload_variant = meshtastic_AdminMessage_get_module_config_response_tag;
    out.get_module_config_response.which_payload_variant = meshtastic_ModuleConfig_remote_hardware_tag;
    out.get_module_config_response.payload_variant.remote_hardware.enabled = true;
    out.get_module_config_response.payload_variant.remote_hardware.available_pins_count = 1;
    out.get_module_config_response.payload_variant.remote_hardware.available_pins[0].gpio_pin = 17;

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = from;
    mp.to = LOCAL_NODE;
    mp.channel = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.request_id = REQUEST_ID; // setReplyTo echoes the request's packet id
    return mp;
}

// One known pin entry, so a response that reaches handleGetModuleConfigResponse rewrites its owner.
static void seedRemoteHardwarePin(NodeNum owner)
{
    devicestate.node_remote_hardware_pins_count = 1;
    devicestate.node_remote_hardware_pins[0] = meshtastic_NodeRemoteHardwarePin_init_zero;
    devicestate.node_remote_hardware_pins[0].node_num = owner;
    devicestate.node_remote_hardware_pins[0].has_pin = true;
    devicestate.node_remote_hardware_pins[0].pin.gpio_pin = 4;
}

// The outgoing request `req` a local client would send to `to`, as MeshService sees it (from == 0,
// ADMIN_APP, payload still plaintext).
static meshtastic_MeshPacket makeOutgoingRequest(NodeNum to, const meshtastic_AdminMessage &req)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = 0;
    p.to = to;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_ADMIN_APP;
    p.id = REQUEST_ID;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_AdminMessage_msg, &req);
    return p;
}

static meshtastic_MeshPacket makeOutgoingModuleConfigRequest(
    NodeNum to, meshtastic_AdminMessage_ModuleConfigType type = meshtastic_AdminMessage_ModuleConfigType_REMOTEHARDWARE_CONFIG)
{
    meshtastic_AdminMessage req = meshtastic_AdminMessage_init_zero;
    req.which_payload_variant = meshtastic_AdminMessage_get_module_config_request_tag;
    req.get_module_config_request = type;
    return makeOutgoingRequest(to, req);
}

void setUp(void)
{
    mockService = new MockMeshService();
    service = mockService;
    admin = new AdminModuleTestShim();
    admin->deferSaves(); // no disk/reboot side effects when a setter is accepted

    if (!mockNodeDB)
        mockNodeDB = new MockNodeDB();
    mockNodeDB->clearTestNodes();
    nodeDB = mockNodeDB;
    myNodeInfo.my_node_num = LOCAL_NODE;
    savedRouter = router;

    config = meshtastic_LocalConfig_init_zero;
    // A real device always holds a private key; without one perhapsEncode never picks PKC.
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0xA5, 32);
    // Authorize ADMIN_NODE's key as an admin key so the PKC path accepts it and we reach the session gate.
    config.security.admin_key[0].size = 32;
    memcpy(config.security.admin_key[0].bytes, ADMIN_KEY, 32);

    owner = meshtastic_User_init_zero;
    strncpy(owner.long_name, "Original", sizeof(owner.long_name) - 1);

    channelFile = meshtastic_ChannelFile_init_zero; // initDefaults() keeps any secondary a test configured
    channels.initDefaults();
    channels.onConfigChanged();
}

void tearDown(void)
{
    // AdminModule passes remote admin to the client queue; free what no client drained
    while (meshtastic_MeshPacket *queued = mockService->getForPhone())
        packetPool.release(queued);
    service = nullptr;
    delete mockService;
    mockService = nullptr;
    delete admin;
    admin = nullptr;
    router = savedRouter;
    delete replyAllocRouter;
    replyAllocRouter = nullptr;
}

// ndoo's report: a setter from a remote node with NO valid session is rejected, and the node's
// expected session key is all-zero because it has minted none since boot.
void test_remote_setter_without_session_is_rejected(void)
{
    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeRemoteSetOwner("Hijacked", nullptr, 0, m);

    admin->handleReceivedProtobuf(mp, &m);
    admin->drainReply();

    // Rejected at the session gate -> owner unchanged (this is ndoo's "Admin message without session_key!").
    TEST_ASSERT_EQUAL_STRING("Original", owner.long_name);
}

// The node's session key is minted only by setPassKey (which runs when it answers an admin GET),
// so before any GET the expected key is all-zero and any presented key mismatches.
void test_expected_session_key_is_zero_before_any_get(void)
{
    uint8_t zero[8] = {0};
    meshtastic_AdminMessage probe = meshtastic_AdminMessage_init_zero;
    probe.session_passkey.size = 8;
    memcpy(probe.session_passkey.bytes, zero, 8); // even all-zeros must not authorize a state change
    // The expected key is still its all-zero initial value, so only the unissued-session guard can refuse this.
    TEST_ASSERT_FALSE(admin->checkPassKey(&probe));
    // A fresh module has minted no session; a stale/guessed key does not match.
    // (checkPassKey also requires size==8 AND session_time freshness.)
    uint8_t stale[8] = {0x29, 0x04, 0xb4, 0x78, 0xd8, 0x68, 0xa7, 0xff}; // ndoo's presented key
    meshtastic_AdminMessage staleMsg = meshtastic_AdminMessage_init_zero;
    staleMsg.session_passkey.size = 8;
    memcpy(staleMsg.session_passkey.bytes, stale, 8);
    TEST_ASSERT_FALSE(admin->checkPassKey(&staleMsg)); // Expected: 00..00 vs Incoming: 29 04 b4 78.. -> reject
}

// The fix path: once the node answers a GET (setPassKey mints/returns the key), the session gate
// accepts a setter carrying that key. Asserting the gate (checkPassKey) directly is the mechanism;
// driving the full handleSetOwner would need the NodeInfoModule scaffolding, out of scope here.
void test_session_gate_accepts_key_from_a_get_response(void)
{
    // Simulate the node answering an admin GET: setPassKey mints the session and writes it into the response.
    meshtastic_AdminMessage getResponse = meshtastic_AdminMessage_init_zero;
    admin->setPassKey(&getResponse);
    TEST_ASSERT_EQUAL(8, getResponse.session_passkey.size); // node handed the client a session key

    // A setter carrying that exact key passes the gate (would be accepted).
    meshtastic_AdminMessage good = meshtastic_AdminMessage_init_zero;
    good.session_passkey = getResponse.session_passkey;
    TEST_ASSERT_TRUE(admin->checkPassKey(&good));

    // A setter carrying a stale/guessed key still fails (no session replay).
    meshtastic_AdminMessage bad = meshtastic_AdminMessage_init_zero;
    bad.session_passkey.size = 8;
    uint8_t stale[8] = {0x29, 0x04, 0xb4, 0x78, 0xd8, 0x68, 0xa7, 0xff};
    memcpy(bad.session_passkey.bytes, stale, 8);
    TEST_ASSERT_FALSE(admin->checkPassKey(&bad));
}

// A reliable admin request from ADMIN_NODE over PKC, as handleReceivedProtobuf() sees it.
static meshtastic_MeshPacket makeRemotePkcAdmin(uint32_t id)
{
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = ADMIN_NODE;
    mp.to = LOCAL_NODE;
    mp.id = id;
    mp.channel = 0;
    mp.want_ack = true;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_ADMIN_APP;
    mp.decoded.want_response = true;
    mp.pki_encrypted = true; // arrived over PKC
    mp.public_key.size = 32;
    memcpy(mp.public_key.bytes, ADMIN_KEY, 32);
    return mp;
}

// An unchanged display config: a SEGMENT_CONFIG save that neither reboots nor rejects.
static meshtastic_AdminMessage makeDisplaySet(const meshtastic_AdminMessage &session)
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_set_config_tag;
    m.set_config.which_payload_variant = meshtastic_Config_display_tag;
    m.set_config.payload_variant.display = config.display;
    m.session_passkey = session.session_passkey;
    return m;
}

void test_remote_pkc_setter_ack_is_encodable(void)
{
    replyAllocRouter = new ReplyAllocRouter();
    router = replyAllocRouter;
    meshtastic_AdminMessage getResponse = meshtastic_AdminMessage_init_zero;
    admin->setPassKey(&getResponse); // the session a client fetches with a read before writing

    meshtastic_AdminMessage m = makeDisplaySet(getResponse);
    meshtastic_MeshPacket mp = makeRemotePkcAdmin(REQUEST_ID);
    admin->handleReceivedProtobuf(mp, &m);

    meshtastic_MeshPacket *ack = admin->reply();
    TEST_ASSERT_NOT_NULL_MESSAGE(ack, "a want_response setter must be answered");
    TEST_ASSERT_EQUAL(meshtastic_PortNum_ROUTING_APP, ack->decoded.portnum);
    TEST_ASSERT_EQUAL_HEX32(REQUEST_ID, ack->decoded.request_id);
    meshtastic_Routing routing = meshtastic_Routing_init_zero;
    TEST_ASSERT_TRUE(
        pb_decode_from_bytes(ack->decoded.payload.bytes, ack->decoded.payload.size, &meshtastic_Routing_msg, &routing));
    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_NONE, routing.error_reason, "the setter was rejected, not acked");

    TEST_ASSERT_EQUAL_MESSAGE(meshtastic_Routing_Error_NONE, perhapsEncode(ack), "the ack can't be encoded, so it is dropped");
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, ack->which_payload_variant);
    admin->drainReply();
}

// AdminModule::handleReceivedProtobuf() hands MeshService the reply whose ack gates a deferred radio
// retune (awaitAckBeforeRadioConfig). Only the reply to the save that deferred it may: if a later read's
// reply replaced it, that read's ack would release the retune while the save's reply is still being
// retried, and the retries would go out on settings the requester isn't on.
void test_deferred_retune_awaits_only_the_saves_reply(void)
{
    replyAllocRouter = new ReplyAllocRouter();
    router = replyAllocRouter;
    admin->saveNow();
    meshtastic_AdminMessage session = meshtastic_AdminMessage_init_zero;
    admin->setPassKey(&session);

    meshtastic_AdminMessage set = makeDisplaySet(session);
    meshtastic_MeshPacket setPacket = makeRemotePkcAdmin(REQUEST_ID);
    admin->handleReceivedProtobuf(setPacket, &set);
    TEST_ASSERT_NOT_NULL(admin->reply());
    const PacketId saveReply = admin->reply()->id;
    admin->drainReply();
    TEST_ASSERT_TRUE_MESSAGE(service->isRadioConfigDeferred(), "a SEGMENT_CONFIG save must defer the retune");
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(saveReply, service->awaitedReplyForTest(), "the save's reply must gate the retune");

    meshtastic_AdminMessage get = meshtastic_AdminMessage_init_zero;
    get.which_payload_variant = meshtastic_AdminMessage_get_owner_request_tag;
    get.get_owner_request = true;
    meshtastic_MeshPacket getPacket = makeRemotePkcAdmin(REQUEST_ID + 1);
    admin->handleReceivedProtobuf(getPacket, &get);
    TEST_ASSERT_NOT_NULL(admin->reply());
    admin->drainReply();
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(saveReply, service->awaitedReplyForTest(), "a read's reply replaced the save's");
}

// AdminModule::checkPassKey() ages the session passkey on the 64-bit uptime clock. On the 32-bit
// millis() clock the age of a key repeats every 2^32 ms (~49.7 days), so a node that stayed up and
// issued no newer key took a setter recorded with the old key as fresh again for another five
// minutes: an admin command captured once could be replayed a counter cycle later.
//
// Regression guarded: going back to a 32-bit stamp or a Throttle::isWithinTimespanMs() age check
// fails the last assertion. The middle one pins that the key does expire after 300 s.
void test_expired_session_key_stays_expired_after_a_clock_wrap(void)
{
    Time::resetMonotonicForTests();
    Time::setTestMillis(1000);
    Time::serviceMonotonic();

    meshtastic_AdminMessage getResponse = meshtastic_AdminMessage_init_zero;
    admin->setPassKey(&getResponse);
    meshtastic_AdminMessage setter = meshtastic_AdminMessage_init_zero;
    setter.session_passkey = getResponse.session_passkey;
    const bool fresh = admin->checkPassKey(&setter);

    Time::advanceTestMillis(300 * 1000 + 1);
    Time::serviceMonotonic();
    const bool expired = admin->checkPassKey(&setter);

    Time::advanceTestMillis(UINT32_MAX - 300 * 1000); // with the step above, exactly 2^32 ms since issue
    Time::serviceMonotonic();
    const bool afterWrap = admin->checkPassKey(&setter);

    Time::useRealClock();
    Time::resetMonotonicForTests();
    TEST_ASSERT_TRUE(fresh);
    TEST_ASSERT_FALSE_MESSAGE(expired, "the key must expire 300 s after issue");
    TEST_ASSERT_FALSE_MESSAGE(afterWrap, "an expired key read as fresh once millis() wrapped");
}

// Decode the SecurityConfig out of the get_config response a handler queued in myReply.
static bool decodeSecurityFromReply(meshtastic_MeshPacket *reply, meshtastic_Config_SecurityConfig &out)
{
    meshtastic_AdminMessage am = meshtastic_AdminMessage_init_zero;
    if (!reply || reply->which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return false;
    if (!pb_decode_from_bytes(reply->decoded.payload.bytes, reply->decoded.payload.size, &meshtastic_AdminMessage_msg, &am))
        return false;
    if (am.which_payload_variant != meshtastic_AdminMessage_get_config_response_tag ||
        am.get_config_response.which_payload_variant != meshtastic_Config_security_tag)
        return false;
    out = am.get_config_response.payload_variant.security;
    return true;
}

static meshtastic_MeshPacket makeGetConfigRequest(NodeNum from)
{
    meshtastic_MeshPacket req = meshtastic_MeshPacket_init_zero;
    req.from = from;
    req.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    req.decoded.want_response = true;
    return req;
}

// The device identity private key must never leave over the air: a SECURITY_CONFIG response to a
// remote request (from != 0, even an authorized admin) carries an empty private_key.
void test_remote_security_config_omits_private_key(void)
{
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0xAB, 32);

    meshtastic_MeshPacket req = makeGetConfigRequest(ADMIN_NODE);
    admin->handleGetConfig(req, meshtastic_AdminMessage_ConfigType_SECURITY_CONFIG);

    meshtastic_Config_SecurityConfig sec;
    TEST_ASSERT_TRUE(decodeSecurityFromReply(admin->reply(), sec));
    TEST_ASSERT_EQUAL_MESSAGE(0, sec.private_key.size, "remote security config must not carry the private key");
    admin->drainReply();
}

// Control: the local backup path (from == 0, BLE/USB/TCP) still receives the private key, so the
// redaction above is remote-specific rather than a blanket wipe.
void test_local_security_config_keeps_private_key(void)
{
    config.security.private_key.size = 32;
    memset(config.security.private_key.bytes, 0xAB, 32);

    meshtastic_MeshPacket req = makeGetConfigRequest(0);
    admin->handleGetConfig(req, meshtastic_AdminMessage_ConfigType_SECURITY_CONFIG);

    meshtastic_Config_SecurityConfig sec;
    TEST_ASSERT_TRUE(decodeSecurityFromReply(admin->reply(), sec));
    TEST_ASSERT_EQUAL_MESSAGE(32, sec.private_key.size, "local backup must still receive the private key");
    TEST_ASSERT_EACH_EQUAL_HEX8(0xAB, sec.private_key.bytes, 32);
    admin->drainReply();
}

// A local client reads the effective policy after a set. Builds without packet-signature support coerce it to Compatible.
void test_local_security_config_applies_packet_signature_policy(void)
{
    meshtastic_Config set = meshtastic_Config_init_zero;
    set.which_payload_variant = meshtastic_Config_security_tag;
    set.payload_variant.security = config.security;
    set.payload_variant.security.packet_signature_policy =
        meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT;
    admin->handleSetConfig(set, false);

    meshtastic_MeshPacket req = makeGetConfigRequest(0);
    admin->handleGetConfig(req, meshtastic_AdminMessage_ConfigType_SECURITY_CONFIG);

    meshtastic_Config_SecurityConfig sec;
    TEST_ASSERT_TRUE(decodeSecurityFromReply(admin->reply(), sec));
#if MESHTASTIC_EXCLUDE_PKI || MESHTASTIC_EXCLUDE_XEDDSA
    TEST_ASSERT_EQUAL(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_COMPATIBLE,
                      sec.packet_signature_policy);
#else
    TEST_ASSERT_EQUAL(meshtastic_Config_SecurityConfig_PacketSignaturePolicy_PACKET_SIGNATURE_POLICY_STRICT,
                      sec.packet_signature_policy);
#endif
    admin->drainReply();
}

// Decode the NetworkConfig / MqttConfig out of the response a handler queued in myReply.
static bool decodeNetworkFromReply(meshtastic_MeshPacket *reply, meshtastic_Config_NetworkConfig &out)
{
    meshtastic_AdminMessage am = meshtastic_AdminMessage_init_zero;
    if (!reply || reply->which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return false;
    if (!pb_decode_from_bytes(reply->decoded.payload.bytes, reply->decoded.payload.size, &meshtastic_AdminMessage_msg, &am))
        return false;
    if (am.which_payload_variant != meshtastic_AdminMessage_get_config_response_tag ||
        am.get_config_response.which_payload_variant != meshtastic_Config_network_tag)
        return false;
    out = am.get_config_response.payload_variant.network;
    return true;
}

static bool decodeMqttFromReply(meshtastic_MeshPacket *reply, meshtastic_ModuleConfig_MQTTConfig &out)
{
    meshtastic_AdminMessage am = meshtastic_AdminMessage_init_zero;
    if (!reply || reply->which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return false;
    if (!pb_decode_from_bytes(reply->decoded.payload.bytes, reply->decoded.payload.size, &meshtastic_AdminMessage_msg, &am))
        return false;
    if (am.which_payload_variant != meshtastic_AdminMessage_get_module_config_response_tag ||
        am.get_module_config_response.which_payload_variant != meshtastic_ModuleConfig_mqtt_tag)
        return false;
    out = am.get_module_config_response.payload_variant.mqtt;
    return true;
}

// A remote requester gets the sentinel; the set path swaps the stored value back.
void test_remote_network_config_omits_wifi_psk(void)
{
    strcpy(config.network.wifi_psk, "hunter2hunter2");

    meshtastic_MeshPacket req = makeGetConfigRequest(ADMIN_NODE);
    admin->handleGetConfig(req, meshtastic_AdminMessage_ConfigType_NETWORK_CONFIG);

    meshtastic_Config_NetworkConfig net;
    TEST_ASSERT_TRUE(decodeNetworkFromReply(admin->reply(), net));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("sekrit", net.wifi_psk, "remote network config must not carry the real psk");
    admin->drainReply();
}

// Control: the local path still receives the stored psk.
void test_local_network_config_keeps_wifi_psk(void)
{
    strcpy(config.network.wifi_psk, "hunter2hunter2");

    meshtastic_MeshPacket req = makeGetConfigRequest(0);
    admin->handleGetConfig(req, meshtastic_AdminMessage_ConfigType_NETWORK_CONFIG);

    meshtastic_Config_NetworkConfig net;
    TEST_ASSERT_TRUE(decodeNetworkFromReply(admin->reply(), net));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("hunter2hunter2", net.wifi_psk, "local client must still receive the psk");
    admin->drainReply();
}

void test_remote_mqtt_config_omits_password(void)
{
    strcpy(moduleConfig.mqtt.password, "brokerpass");

    meshtastic_MeshPacket req = makeGetConfigRequest(ADMIN_NODE);
    admin->handleGetModuleConfig(req, meshtastic_AdminMessage_ModuleConfigType_MQTT_CONFIG);

    meshtastic_ModuleConfig_MQTTConfig mqtt;
    TEST_ASSERT_TRUE(decodeMqttFromReply(admin->reply(), mqtt));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("sekrit", mqtt.password, "remote mqtt config must not carry the broker password");
    admin->drainReply();
}

void test_local_mqtt_config_keeps_password(void)
{
    strcpy(moduleConfig.mqtt.password, "brokerpass");

    meshtastic_MeshPacket req = makeGetConfigRequest(0);
    admin->handleGetModuleConfig(req, meshtastic_AdminMessage_ModuleConfigType_MQTT_CONFIG);

    meshtastic_ModuleConfig_MQTTConfig mqtt;
    TEST_ASSERT_TRUE(decodeMqttFromReply(admin->reply(), mqtt));
    TEST_ASSERT_EQUAL_STRING_MESSAGE("brokerpass", mqtt.password, "local client must still receive the password");
    admin->drainReply();
}

// A client that GETs and writes the config straight back must not wipe the stored value.
void test_set_config_sentinel_psk_preserves_stored_value(void)
{
    strcpy(config.network.wifi_psk, "hunter2hunter2");

    meshtastic_Config c = meshtastic_Config_init_zero;
    c.which_payload_variant = meshtastic_Config_network_tag;
    c.payload_variant.network = config.network;
    strcpy(c.payload_variant.network.wifi_psk, "sekrit");

    admin->deferSaves();
    admin->handleSetConfig(c, true);

    TEST_ASSERT_EQUAL_STRING_MESSAGE("hunter2hunter2", config.network.wifi_psk,
                                     "a read-modify-write round trip must not wipe the psk");
    admin->drainReply();
}

// An admin response carries no session passkey and its sender is not an admin-key holder, so a
// request we sent is the only thing vouching for it. A get_module_config_response from a node we
// never queried is not.
static constexpr pb_size_t MODULE_CONFIG_RESPONSE = meshtastic_AdminMessage_get_module_config_response_tag;
static constexpr pb_size_t REMOTE_HW_TAG = meshtastic_ModuleConfig_remote_hardware_tag; // makeModuleConfigResponse subtype

void test_unsolicited_response_is_not_solicited(void)
{
    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);

    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a response nobody asked for must not be accepted");
}

// Control: once the client has sent that node a request, its response is accepted. Without this,
// the test above would also pass if responseIsSolicited() simply always said no.
void test_response_after_our_request_is_solicited(void)
{
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(STRANGER_NODE));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);

    TEST_ASSERT_TRUE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                             "the answer to our own request must be accepted");
}

// A request to one remote does not vouch for a different remote's response.
void test_request_to_one_node_does_not_admit_another(void)
{
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(QUERIED_NODE));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m); // answered by someone else

    TEST_ASSERT_FALSE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG));
}

// A response only answers its own request type: a get_owner_request does not admit a
// get_module_config_response from the same node.
void test_response_variant_must_match_request(void)
{
    meshtastic_AdminMessage owner_req = meshtastic_AdminMessage_init_zero;
    owner_req.which_payload_variant = meshtastic_AdminMessage_get_owner_request_tag;
    admin->noteOutgoingAdminRequest(makeOutgoingRequest(STRANGER_NODE, owner_req));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m); // wrong type for the request

    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a get_owner request must not admit a get_module_config response");
    // ...but the response it actually asked for is still accepted from the same slot.
    TEST_ASSERT_TRUE(admin->responseIsSolicited(mp, meshtastic_AdminMessage_get_owner_response_tag, 0));
}

// Regression: each request keeps its own pinned key. A later unpinned request to the same node
// must not relax the PKC pin of an earlier one (the old shared-slot model cleared it).
void test_pinned_request_keeps_its_key_after_an_unpinned_request(void)
{
    // QUERIED has a stored key, so a request to it will be PKC-encrypted and pins that key.
    // STRANGER has none, so a request to it cannot be pinned.
    mockNodeDB->addNodeWithKey(QUERIED_NODE, QUERIED_KEY);
    mockNodeDB->addNodeWithKey(STRANGER_NODE, nullptr);

    meshtastic_AdminMessage cfg = meshtastic_AdminMessage_init_zero;
    cfg.which_payload_variant = meshtastic_AdminMessage_get_config_request_tag; // DEVICE_CONFIG (0)
    admin->noteOutgoingAdminRequest(makeOutgoingRequest(QUERIED_NODE, cfg));

    meshtastic_AdminMessage own = meshtastic_AdminMessage_init_zero;
    own.which_payload_variant = meshtastic_AdminMessage_get_owner_request_tag;
    admin->noteOutgoingAdminRequest(makeOutgoingRequest(STRANGER_NODE, own));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket resp = makeModuleConfigResponse(QUERIED_NODE, m); // pki off by default

    TEST_ASSERT_FALSE_MESSAGE(
        admin->responseIsSolicited(resp, meshtastic_AdminMessage_get_config_response_tag, meshtastic_Config_device_tag),
        "an unpinned request must not relax an earlier request's key pin");

    resp.pki_encrypted = true;
    resp.public_key.size = 32;
    memcpy(resp.public_key.bytes, QUERIED_KEY, 32);
    TEST_ASSERT_TRUE(
        admin->responseIsSolicited(resp, meshtastic_AdminMessage_get_config_response_tag, meshtastic_Config_device_tag));
}

// The pin is taken from the destination's stored NodeDB key - the key perhapsEncode will encrypt
// to. Reading the outgoing packet's public_key instead pinned nothing: nothing populates that
// field before encryption, so every real request was unpinned and `from` alone admitted responses.
void test_request_to_keyed_node_pins_the_stored_key(void)
{
    mockNodeDB->addNodeWithKey(QUERIED_NODE, QUERIED_KEY);
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(QUERIED_NODE));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket plain = makeModuleConfigResponse(QUERIED_NODE, m);
    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(plain, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a plaintext response must not answer a PKC-pinned request");

    meshtastic_MeshPacket wrongKey = makeModuleConfigResponse(QUERIED_NODE, m);
    wrongKey.pki_encrypted = true;
    wrongKey.public_key.size = 32;
    memset(wrongKey.public_key.bytes, 0x77, 32);
    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(wrongKey, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a response under a different key must not be accepted");

    meshtastic_MeshPacket good = makeModuleConfigResponse(QUERIED_NODE, m);
    good.pki_encrypted = true;
    good.public_key.size = 32;
    memcpy(good.public_key.bytes, QUERIED_KEY, 32);
    TEST_ASSERT_TRUE_MESSAGE(admin->responseIsSolicited(good, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                             "the pinned key must still admit the genuine response");
}

// Ham mode never uses PKC, so pinning a key there would reject the legitimate plaintext response.
void test_ham_mode_request_is_not_pinned(void)
{
    owner.is_licensed = true;
    mockNodeDB->addNodeWithKey(QUERIED_NODE, QUERIED_KEY);
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(QUERIED_NODE));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(QUERIED_NODE, m);
    TEST_ASSERT_TRUE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                             "a request that could not have gone out over PKC must not be pinned");
}

// The response must echo our request's packet id, so an injector cannot answer a request it did
// not see just by naming the right node and variant.
void test_response_with_wrong_request_id_is_rejected(void)
{
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(STRANGER_NODE));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    mp.decoded.request_id = REQUEST_ID ^ 0xFFFF; // answers some other request

    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a response that does not echo our request id must be rejected");

    mp.decoded.request_id = REQUEST_ID;
    TEST_ASSERT_TRUE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                             "the matching request id must still be accepted");
}

// A request we could not bind to an id must not be answerable by a response that simply omits
// request_id, which decodes to 0.
void test_request_without_an_id_admits_nothing(void)
{
    meshtastic_MeshPacket req = makeOutgoingModuleConfigRequest(STRANGER_NODE);
    req.id = 0;
    admin->noteOutgoingAdminRequest(req);

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    mp.decoded.request_id = 0;

    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a zero request id must not act as a matching token");
}

// A remote_hardware response must answer a request for that exact subtype, not just any module
// config - else an MQTT-config request could authorize a pin-table update.
void test_module_config_subtype_must_match(void)
{
    admin->noteOutgoingAdminRequest(
        makeOutgoingModuleConfigRequest(STRANGER_NODE, meshtastic_AdminMessage_ModuleConfigType_MQTT_CONFIG));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m); // remote_hardware subtype
    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a non-remote-hardware request must not admit a remote_hardware response");

    // Control: a request for the matching subtype does admit it.
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(STRANGER_NODE));
    TEST_ASSERT_TRUE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG));
}

// A request without a pinned key went out under a channel key, so its response must come back under that
// same channel key. Matching on the cleartext header fields alone (from, the request's packet id) let
// anyone who heard the request answer it on any channel the requester can decode, the public default
// channel included, and have the answer shown as the remote node's real configuration.
// Regression guarded: the channel check dropped, a PKC-encrypted response accepted for a request that
// was not sent over PKC, and the binding taken from the packet's channel field rather than the channel
// the request actually left on (a DM with channel 0 goes out on the destination's learned channel).
void test_unpinned_response_must_use_the_request_channel(void)
{
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(STRANGER_NODE)); // no key: unpinned, channel 0

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    mp.channel = 1;
    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a response on another channel must not answer an unpinned request");

    mp.channel = 0;
    TEST_ASSERT_TRUE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                             "the response on the request's own channel must still be accepted");
}

void test_unpinned_response_over_pkc_is_rejected(void)
{
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(STRANGER_NODE));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    mp.pki_encrypted = true; // decodes as channel 0, the request's channel
    mp.public_key.size = 32;
    memset(mp.public_key.bytes, 0x77, 32);
    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a PKC response must not answer a request that went out under a channel key");

    mp.pki_encrypted = false;
    mp.public_key.size = 0;
    TEST_ASSERT_TRUE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG));
}

void test_unpinned_request_binds_the_destination_learned_channel(void)
{
    mockNodeDB->addNodeWithKey(STRANGER_NODE, nullptr, 2);                           // no key, last heard on channel 2
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(STRANGER_NODE)); // channel 0: goes out on 2

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    mp.channel = 0;
    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "the request left on channel 2, so channel 0 must not answer it");

    mp.channel = 2;
    TEST_ASSERT_TRUE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG));
}

static void setSecondaryChannel(ChannelIndex index, const char *name, const uint8_t (&psk)[16])
{
    meshtastic_Channel c = meshtastic_Channel_init_zero;
    c.index = index;
    c.role = meshtastic_Channel_Role_SECONDARY;
    c.has_settings = true;
    strncpy(c.settings.name, name, sizeof(c.settings.name) - 1);
    c.settings.psk.size = sizeof(psk);
    memcpy(c.settings.psk.bytes, psk, sizeof(psk));
    channels.setChannel(c);
}

// Two enabled slots with the same name and key decode the same frames, and perhapsDecode attributes a
// frame to the lowest of them, so the genuine response to a request sent on slot 2 arrives as slot 1.
// Requiring the exact index dropped it. The binding is to the key, so an equivalent slot must answer,
// but a slot that only shares the 1-byte hash must not: anyone can pick a key that collides with it.
// Regression guarded: the exact-index comparison back (the slot-1 response rejected), or a hash-only
// comparison (the slot-3 response, same hash and different key, accepted).
void test_unpinned_response_on_an_equivalent_channel_slot_is_accepted(void)
{
    const uint8_t key[16] = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87, 0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};
    uint8_t collidingKey[16];
    memcpy(collidingKey, key, sizeof(key));
    collidingKey[0] = key[1]; // two bytes swapped: the same XOR hash, a different key
    collidingKey[1] = key[0];
    setSecondaryChannel(1, "ops", key);
    setSecondaryChannel(2, "ops", key);
    setSecondaryChannel(3, "ops", collidingKey);
    channels.onConfigChanged();
    TEST_ASSERT_EQUAL_INT16(channels.getHash(1), channels.getHash(2));
    TEST_ASSERT_EQUAL_INT16_MESSAGE(channels.getHash(1), channels.getHash(3), "slot 3 must collide on the hash alone");

    meshtastic_MeshPacket request = makeOutgoingModuleConfigRequest(STRANGER_NODE);
    request.channel = 2; // sent explicitly on slot 2
    admin->noteOutgoingAdminRequest(request);

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    mp.channel = 3;
    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a slot sharing only the hash must not answer the request");
    mp.channel = 0;
    TEST_ASSERT_FALSE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG));

    mp.channel = 1;
    TEST_ASSERT_TRUE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                             "a slot with the same key and hash decodes the same reply and must answer it");
}

// The reply to an authorized remote admin request that arrived over PKC must be marked pki_encrypted.
// Unmarked, it is an ordinary DM: perhapsEncode may send it under a channel key, on the channel the
// requester was last heard on, and anyone holding that key reads the reply (here the security config).
// Both handleGetConfig() and handleReceivedProtobuf() mark it; this fails only if both stop.
void test_pkc_admin_request_reply_is_marked_pki(void)
{
    mockNodeDB->addNodeWithKey(ADMIN_NODE, ADMIN_KEY, 1); // the admin was last heard on a secondary channel

    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_get_config_request_tag;
    m.get_config_request = meshtastic_AdminMessage_ConfigType_SECURITY_CONFIG;
    meshtastic_MeshPacket mp = makeGetConfigRequest(ADMIN_NODE);
    mp.to = LOCAL_NODE;
    mp.id = REQUEST_ID;
    mp.decoded.portnum = meshtastic_PortNum_ADMIN_APP;
    mp.pki_encrypted = true;
    mp.public_key.size = 32;
    memcpy(mp.public_key.bytes, ADMIN_KEY, 32); // an authorized admin key
    admin->handleReceivedProtobuf(mp, &m, RX_SRC_RADIO);

    meshtastic_MeshPacket *reply = admin->reply();
    TEST_ASSERT_NOT_NULL_MESSAGE(reply, "an authorized get_config request must be answered");
    TEST_ASSERT_EQUAL(meshtastic_PortNum_ADMIN_APP, reply->decoded.portnum);
    TEST_ASSERT_TRUE_MESSAGE(reply->pki_encrypted, "the reply to a PKC admin request must be marked pki_encrypted");
    admin->drainReply();
}

// A matched request is consumed, so a node cannot replay a state-mutating response within the window.
void test_response_is_consumed_no_replay(void)
{
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(STRANGER_NODE));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    TEST_ASSERT_TRUE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG));
    TEST_ASSERT_FALSE_MESSAGE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG),
                              "a second copy of an already-answered response must be rejected");
}

// Only requests arm the gate: sending a setter to a node must not make it a trusted responder.
void test_outgoing_setter_does_not_admit_responses(void)
{
    meshtastic_AdminMessage setter = meshtastic_AdminMessage_init_zero;
    setter.which_payload_variant = meshtastic_AdminMessage_set_owner_tag;
    admin->noteOutgoingAdminRequest(makeOutgoingRequest(STRANGER_NODE, setter));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);

    TEST_ASSERT_FALSE(admin->responseIsSolicited(mp, MODULE_CONFIG_RESPONSE, REMOTE_HW_TAG));
}

// End to end through the real handler: an unsolicited get_module_config_response must not reach
// handleGetModuleConfigResponse, so the remote_hardware pin table keeps its owner.
void test_unsolicited_response_does_not_poison_pins(void)
{
    seedRemoteHardwarePin(QUERIED_NODE);

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    admin->handleReceivedProtobuf(mp, &m);
    admin->drainReply();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(QUERIED_NODE, devicestate.node_remote_hardware_pins[0].node_num,
                                     "unsolicited response must not rewrite the pin owner");
}

// Control: once we have requested it, the same response is handled and updates the pin table. This
// proves the assertion above is the auth gate firing, not the handler being dead. (It also exercises
// the dispatch tag fixed in this change - without it, the handler never runs for either node.)
void test_solicited_response_updates_pins(void)
{
    seedRemoteHardwarePin(QUERIED_NODE);
    admin->noteOutgoingAdminRequest(makeOutgoingModuleConfigRequest(STRANGER_NODE));

    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeModuleConfigResponse(STRANGER_NODE, m);
    admin->handleReceivedProtobuf(mp, &m);
    admin->drainReply();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(STRANGER_NODE, devicestate.node_remote_hardware_pins[0].node_num,
                                     "a response we asked for must reach the handler");
}

// ---- from == 0 is trusted only when callModules() reports a local origin ----

// The packet shape from the external from == 0 report: addressed to us, no PKI, no session passkey,
// payload encoded so it can also go through MeshModule::callModules(). It carries a set_config
// (network.wifi_ssid) rather than the report's set_owner: the gate runs before the switch, so any
// setter proves it, and set_owner's reloadOwner() needs a NodeInfoModule this fixture lacks.
static meshtastic_MeshPacket makeFrom0SetSsid(const char *ssid, meshtastic_AdminMessage &out)
{
    out = meshtastic_AdminMessage_init_zero;
    out.which_payload_variant = meshtastic_AdminMessage_set_config_tag;
    out.set_config.which_payload_variant = meshtastic_Config_network_tag;
    out.set_config.payload_variant.network = config.network;
    strncpy(out.set_config.payload_variant.network.wifi_ssid, ssid, sizeof(out.set_config.payload_variant.network.wifi_ssid) - 1);

    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = 0;
    mp.to = LOCAL_NODE;
    mp.id = 0x0F0F0001;
    mp.channel = 0;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_ADMIN_APP;
    mp.decoded.payload.size =
        pb_encode_to_bytes(mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes), &meshtastic_AdminMessage_msg, &out);
    return mp;
}

// Control: a phone/serial client (RX_SRC_USER) keeps full local admin. Without this, the
// rejections below could pass because the setter never applies in this fixture at all.
void test_from0_admin_from_phone_client_is_applied(void)
{
    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeFrom0SetSsid("Phone", m);
    admin->handleReceivedProtobuf(mp, &m, RX_SRC_USER);
    admin->drainReply();

    TEST_ASSERT_EQUAL_STRING("Phone", config.network.wifi_ssid);
}

// The reported attack: the same packet tagged as radio ingress must not take the local-client
// branch, which would skip both the admin_key check and the session passkey.
void test_from0_admin_from_radio_is_dropped(void)
{
    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeFrom0SetSsid("Hijacked", m);
    admin->handleReceivedProtobuf(mp, &m, RX_SRC_RADIO);

    TEST_ASSERT_EQUAL_STRING("", config.network.wifi_ssid);
    TEST_ASSERT_NULL_MESSAGE(admin->reply(), "a forged local packet is dropped silently, not answered");
}

// Fail closed: a caller that reaches the handler without going through callModules() has no
// source to vouch for it, so from == 0 alone must not be enough.
void test_from0_admin_without_dispatch_context_is_dropped(void)
{
    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeFrom0SetSsid("Hijacked", m);
    admin->handleWithDispatchContext(nullptr, RX_SRC_USER, mp, &m);
    admin->drainReply();

    TEST_ASSERT_EQUAL_STRING("", config.network.wifi_ssid);
}

// The source belongs to the packet callModules() is dispatching. A local source recorded for some
// other packet must not vouch for this one.
void test_from0_admin_with_another_packets_context_is_dropped(void)
{
    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeFrom0SetSsid("Hijacked", m);
    meshtastic_MeshPacket other = mp;
    admin->handleWithDispatchContext(&other, RX_SRC_USER, mp, &m);
    admin->drainReply();

    TEST_ASSERT_EQUAL_STRING("", config.network.wifi_ssid);
}

// End to end through the real dispatcher, as the report's "callModules(mp, RX_SRC_RADIO)" variant:
// callModules() must hand AdminModule the source it was given.
void test_from0_admin_via_callModules_from_radio_is_dropped(void)
{
    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeFrom0SetSsid("Hijacked", m);
    MeshModule::callModules(mp, RX_SRC_RADIO);

    TEST_ASSERT_EQUAL_STRING("", config.network.wifi_ssid);
}

// Control for the above: the same dispatch from a phone client still applies the setter.
void test_from0_admin_via_callModules_from_phone_client_is_applied(void)
{
    meshtastic_AdminMessage m;
    meshtastic_MeshPacket mp = makeFrom0SetSsid("Phone", m);
    MeshModule::callModules(mp, RX_SRC_USER);

    TEST_ASSERT_EQUAL_STRING("Phone", config.network.wifi_ssid);
}

#endif // !(MESHTASTIC_EXCLUDE_PKI)

void setup()
{
    delay(10);
    initializeTestEnvironment();
    UNITY_BEGIN();
#if !(MESHTASTIC_EXCLUDE_PKI)
    RUN_TEST(test_remote_setter_without_session_is_rejected);
    RUN_TEST(test_expected_session_key_is_zero_before_any_get);
    RUN_TEST(test_session_gate_accepts_key_from_a_get_response);
    RUN_TEST(test_remote_pkc_setter_ack_is_encodable);
    RUN_TEST(test_deferred_retune_awaits_only_the_saves_reply);
    RUN_TEST(test_expired_session_key_stays_expired_after_a_clock_wrap);
    RUN_TEST(test_remote_security_config_omits_private_key);
    RUN_TEST(test_local_security_config_keeps_private_key);
    RUN_TEST(test_local_security_config_applies_packet_signature_policy);
    RUN_TEST(test_remote_network_config_omits_wifi_psk);
    RUN_TEST(test_local_network_config_keeps_wifi_psk);
    RUN_TEST(test_remote_mqtt_config_omits_password);
    RUN_TEST(test_local_mqtt_config_keeps_password);
    RUN_TEST(test_set_config_sentinel_psk_preserves_stored_value);
    RUN_TEST(test_unsolicited_response_is_not_solicited);
    RUN_TEST(test_response_after_our_request_is_solicited);
    RUN_TEST(test_request_to_one_node_does_not_admit_another);
    RUN_TEST(test_response_variant_must_match_request);
    RUN_TEST(test_pinned_request_keeps_its_key_after_an_unpinned_request);
    RUN_TEST(test_request_to_keyed_node_pins_the_stored_key);
    RUN_TEST(test_ham_mode_request_is_not_pinned);
    RUN_TEST(test_response_with_wrong_request_id_is_rejected);
    RUN_TEST(test_request_without_an_id_admits_nothing);
    RUN_TEST(test_module_config_subtype_must_match);
    RUN_TEST(test_unpinned_response_must_use_the_request_channel);
    RUN_TEST(test_unpinned_response_over_pkc_is_rejected);
    RUN_TEST(test_unpinned_request_binds_the_destination_learned_channel);
    RUN_TEST(test_unpinned_response_on_an_equivalent_channel_slot_is_accepted);
    RUN_TEST(test_pkc_admin_request_reply_is_marked_pki);
    RUN_TEST(test_response_is_consumed_no_replay);
    RUN_TEST(test_outgoing_setter_does_not_admit_responses);
    RUN_TEST(test_unsolicited_response_does_not_poison_pins);
    RUN_TEST(test_solicited_response_updates_pins);
    RUN_TEST(test_from0_admin_from_phone_client_is_applied);
    RUN_TEST(test_from0_admin_from_radio_is_dropped);
    RUN_TEST(test_from0_admin_without_dispatch_context_is_dropped);
    RUN_TEST(test_from0_admin_with_another_packets_context_is_dropped);
    RUN_TEST(test_from0_admin_via_callModules_from_radio_is_dropped);
    RUN_TEST(test_from0_admin_via_callModules_from_phone_client_is_applied);
#endif
    exit(UNITY_END());
}

void loop() {}
