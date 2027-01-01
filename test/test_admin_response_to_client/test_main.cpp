// Which received ADMIN_APP packets reach the connected client: RoutingModule::handleReceivedProtobuf() and
// AdminModule::handleReceivedProtobuf() (src/modules), driven end to end from radio ingress through the
// auth pipeline harness to the phone queue.
//
// Why: the clients treat a get_*_response as the named node's real configuration, and an operator who
// then saves writes it back to that node. AdminModule already ignores an admin response that does not
// answer a request we sent (responseIsSolicited()), but RoutingModule used to hand every decoded packet
// for us to the client regardless, so anyone holding a channel key, the public default one included,
// could place an arbitrary configuration (admin keys, channel keys) in the client as another node's.
// RoutingModule now leaves remote admin to AdminModule, which passes a response on only once it has
// accepted it, and a remote request as before.
//
// Regression guarded: RoutingModule forwarding remote admin again (an unsolicited response, unicast or
// broadcast, reaches the client), AdminModule not forwarding a solicited response (remote admin from
// the client stops working), a config response of another type than requested reaching the client, a remote admin request no
// longer reaching the client, and admin to or from a node known to be unlicensed reaching a licensed client, which RoutingModule
// withholds for every port. AdminModule registers after RoutingModule here, the reverse of setupModules(), so these also hold
// whichever of the two sees the packet first.

#include "MeshTypes.h" // BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA) && !MESHTASTIC_EXCLUDE_ADMIN

#include "support/AdminModuleTestShim.h"
#include "support/AuthPipelineHarness.h"

// One id per case: the router's PacketHistory outlives a test, so a reused (from, id) is dropped as a dupe.
static constexpr PacketId UNSOLICITED_DM_ID = 0x5E2A0001;
static constexpr PacketId UNSOLICITED_BROADCAST_ID = 0x5E2A0002;
static constexpr PacketId SOLICITED_ID = 0x5E2A0003;
static constexpr PacketId OUR_REQUEST_ID = 0x0A0A2004;
static constexpr PacketId REMOTE_REQUEST_ID = 0x5E2A0005;
static constexpr PacketId UNLICENSED_REQUEST_ID = 0x5E2A0006;
static constexpr PacketId UNLICENSED_RESPONSE_ID = 0x5E2A0007;
static constexpr PacketId OUR_UNLICENSED_REQUEST_ID = 0x0A0A2008;
static constexpr PacketId WRONG_TYPE_ID = 0x5E2A0009;
static constexpr PacketId OUR_TYPED_REQUEST_ID = 0x0A0A200A;
static constexpr PacketId RIGHT_TYPE_ID = 0x5E2A000B;

static AdminModuleTestShim *admin = nullptr;

void setUp(void)
{
    pipelineHarnessSetUp();
}

void tearDown(void)
{
    pipelineHarnessTearDown();
}

// A channel-encrypted ADMIN_APP frame from REMOTE_NODE carrying `msg`, as it arrives off LoRa.
static meshtastic_MeshPacket makeAdminFrame(NodeNum to, PacketId id, const meshtastic_AdminMessage &msg, PacketId requestId = 0)
{
    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, to, meshtastic_PortNum_ADMIN_APP, 0);
    p.id = id;
    p.hop_start = 3;
    p.hop_limit = 3;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.decoded.has_bitfield = true;
    p.decoded.request_id = requestId;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_AdminMessage_msg, &msg);
    TEST_ASSERT_GREATER_THAN(0, p.decoded.payload.size);
    return channelEncode(p);
}

static meshtastic_AdminMessage makeConfigResponse()
{
    meshtastic_AdminMessage m = meshtastic_AdminMessage_init_zero;
    m.which_payload_variant = meshtastic_AdminMessage_get_config_response_tag;
    m.get_config_response.which_payload_variant = meshtastic_Config_security_tag;
    m.get_config_response.payload_variant.security.admin_key_count = 1;
    m.get_config_response.payload_variant.security.admin_key[0].size = 32;
    memset(m.get_config_response.payload_variant.security.admin_key[0].bytes, 0xA1, 32);
    return m;
}

// The client's get_config request to REMOTE_NODE, noted as MeshService::handleToRadio does on its way out.
static void noteOurConfigRequest(PacketId id)
{
    meshtastic_AdminMessage req = meshtastic_AdminMessage_init_zero;
    req.which_payload_variant = meshtastic_AdminMessage_get_config_request_tag;
    req.get_config_request = meshtastic_AdminMessage_ConfigType_SECURITY_CONFIG;
    meshtastic_MeshPacket out = meshtastic_MeshPacket_init_zero;
    out.to = REMOTE_NODE;
    out.id = id;
    out.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    out.decoded.portnum = meshtastic_PortNum_ADMIN_APP;
    out.decoded.payload.size =
        pb_encode_to_bytes(out.decoded.payload.bytes, sizeof(out.decoded.payload.bytes), &meshtastic_AdminMessage_msg, &req);
    admin->noteOutgoingAdminRequest(out);
}

// Drain the phone queue and count the ADMIN_APP frames from REMOTE_NODE carrying `id`.
static int adminFramesOnPhone(PacketId id)
{
    int found = 0;
    while (meshtastic_MeshPacket *queued = pipelineService->getForPhone()) {
        if (queued->from == REMOTE_NODE && queued->id == id &&
            queued->which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
            queued->decoded.portnum == meshtastic_PortNum_ADMIN_APP)
            found++;
        packetPool.release(queued);
    }
    return found;
}

void test_unsolicited_admin_response_does_not_reach_client(void)
{
    runPipelineIngress(makeAdminFrame(LOCAL_NODE, UNSOLICITED_DM_ID, makeConfigResponse()));
    TEST_ASSERT_EQUAL_MESSAGE(0, adminFramesOnPhone(UNSOLICITED_DM_ID),
                              "an admin response we never asked for must not reach the client");
}

void test_unsolicited_broadcast_admin_response_does_not_reach_client(void)
{
    runPipelineIngress(makeAdminFrame(NODENUM_BROADCAST, UNSOLICITED_BROADCAST_ID, makeConfigResponse()));
    TEST_ASSERT_EQUAL(0, adminFramesOnPhone(UNSOLICITED_BROADCAST_ID));
}

// Control: the response to a request the client sent through us still arrives, once, or remote admin
// from the client would stop working (and the tests above would pass if nothing were ever delivered).
void test_solicited_admin_response_reaches_client(void)
{
    noteOurConfigRequest(OUR_REQUEST_ID);

    runPipelineIngress(makeAdminFrame(LOCAL_NODE, SOLICITED_ID, makeConfigResponse(), OUR_REQUEST_ID));
    TEST_ASSERT_EQUAL_MESSAGE(1, adminFramesOnPhone(SOLICITED_ID), "the answer to our own request must reach the client once");
}

// The client takes a get_config_response as the section it asked for. One of another type, even with our
// request's id, must not reach it, nor use up the request: the right answer that follows still arrives.
void test_config_response_of_another_type_does_not_reach_client(void)
{
    noteOurConfigRequest(OUR_TYPED_REQUEST_ID); // SECURITY_CONFIG
    meshtastic_AdminMessage lora = meshtastic_AdminMessage_init_zero;
    lora.which_payload_variant = meshtastic_AdminMessage_get_config_response_tag;
    lora.get_config_response.which_payload_variant = meshtastic_Config_lora_tag;

    runPipelineIngress(makeAdminFrame(LOCAL_NODE, WRONG_TYPE_ID, lora, OUR_TYPED_REQUEST_ID));
    TEST_ASSERT_EQUAL_MESSAGE(0, adminFramesOnPhone(WRONG_TYPE_ID), "a LoRa config answering a security config request");
    runPipelineIngress(makeAdminFrame(LOCAL_NODE, RIGHT_TYPE_ID, makeConfigResponse(), OUR_TYPED_REQUEST_ID));
    TEST_ASSERT_EQUAL_MESSAGE(1, adminFramesOnPhone(RIGHT_TYPE_ID), "the matching response after it");
}

// A remote admin request still reaches the client, as it did before admin delivery moved to AdminModule.
void test_remote_admin_request_still_reaches_client(void)
{
    meshtastic_AdminMessage req = meshtastic_AdminMessage_init_zero;
    req.which_payload_variant = meshtastic_AdminMessage_get_owner_request_tag;
    req.get_owner_request = true;
    runPipelineIngress(makeAdminFrame(LOCAL_NODE, REMOTE_REQUEST_ID, req));
    TEST_ASSERT_EQUAL(1, adminFramesOnPhone(REMOTE_REQUEST_ID));
}

// In licensed (ham) mode RoutingModule passes nothing to or from a node known to be unlicensed to the
// client (RoutingModule::isUnlicensedTraffic()). Remote admin now reaches the client through AdminModule
// instead, so it must apply the same rule, to a request and to a response we asked for alike, or moving
// delivery there quietly dropped the filter for admin traffic.
void test_licensed_client_gets_no_admin_from_an_unlicensed_node(void)
{
    markOurselvesLicensed();
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->markLicenseStatus(REMOTE_NODE, false);

    meshtastic_AdminMessage req = meshtastic_AdminMessage_init_zero;
    req.which_payload_variant = meshtastic_AdminMessage_get_owner_request_tag;
    req.get_owner_request = true;
    runPipelineIngress(makeAdminFrame(LOCAL_NODE, UNLICENSED_REQUEST_ID, req));
    TEST_ASSERT_EQUAL_MESSAGE(0, adminFramesOnPhone(UNLICENSED_REQUEST_ID), "a request from an unlicensed node");

    noteOurConfigRequest(OUR_UNLICENSED_REQUEST_ID);
    runPipelineIngress(makeAdminFrame(LOCAL_NODE, UNLICENSED_RESPONSE_ID, makeConfigResponse(), OUR_UNLICENSED_REQUEST_ID));
    TEST_ASSERT_EQUAL_MESSAGE(0, adminFramesOnPhone(UNLICENSED_RESPONSE_ID), "a solicited response from an unlicensed node");
}

void setup()
{
    pipelineHarnessCreate();
    adminModule = admin = new AdminModuleTestShim(); // registers after RoutingModule
    UNITY_BEGIN();
    RUN_TEST(test_unsolicited_admin_response_does_not_reach_client);
    RUN_TEST(test_unsolicited_broadcast_admin_response_does_not_reach_client);
    RUN_TEST(test_solicited_admin_response_reaches_client);
    RUN_TEST(test_config_response_of_another_type_does_not_reach_client);
    RUN_TEST(test_remote_admin_request_still_reaches_client);
    RUN_TEST(test_licensed_client_gets_no_admin_from_an_unlicensed_node);
    const int result = UNITY_END();
    pipelineHarnessDestroy();
    exit(result);
}

void loop() {}

#else // PKI, XEdDSA or admin excluded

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
