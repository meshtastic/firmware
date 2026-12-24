// LoRaConfig.transparent_mode: the node is a dumb LoRa modem for a client that runs the mesh itself.
//
// Under test:
//   - Router::perhapsHandleReceived() in src/mesh/Router.cpp, which hands every LoRa frame to
//     MeshService::handleTransparentFromRadio() before any filter, decrypt, history, module or relay step.
//   - MeshService::handleToRadio() / handleTransparentToRadio() in src/mesh/MeshService.cpp and
//     Router::sendTransparent(), which put a client's encrypted frame on the radio with its header as given.
//   - The transparent_mode gates in Router::sendLocal() and Router::send(), which keep anything generated
//     on-device off the air.
//   - The early return in PhoneAPI::handleToRadioPacket() (src/mesh/PhoneAPI.cpp) that keeps a client
//     frame clear of the decoded-payload policy there.
//
// Why: the client owns encryption, routing, dedup and retries. A frame the firmware decrypts, drops as a
// dupe, relays, ACKs or rewrites (from, id, relay_node, next_hop, hop fields) corrupts the client's mesh
// state, and a frame the node itself originates lands on a channel the client never configured.
// MeshPacket with an `encrypted` payload carries the 16-byte radio header field for field, so that is the
// frame format in both directions.
//
// Regressions guarded:
//   - Drop the RX early return and a decodable frame reaches the client decoded, is relayed, enters
//     PacketHistory, and a repeated or own-number frame is filtered out.
//   - Route client frames through Router::send() and from/relay_node/next_hop are overwritten with ours, a
//     want_ack frame starts firmware retransmissions, and the frame enters PacketHistory.
//   - Drop the PhoneAPI early return and a client retry that reuses an id is dropped as "seen recently",
//     and a frame whose ciphertext length equals a rate-limited portnum (decoded.portnum aliases
//     encrypted.size in the union) is rate limited.
//   - Drop the sendLocal()/send() gates and the node's own NodeInfo/telemetry/position go out on the air.
//   - Apply the duty-cycle check to client frames and the firmware second-guesses the client, which owns
//     airtime rules in this mode: frames are refused once the node's own hourly TX budget reads as spent.

#include "MeshTypes.h" // BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA)

#include "mesh/StreamAPI.h"
#include "mesh/TransparentPaths.h"
#include "support/AuthPipelineHarness.h"

// Ids for the mode-off control only: the router and its PacketHistory outlive a test, so a frame the
// control processed would read as "in history" in the transparent cases.
static constexpr PacketId CONTROL_ID = 0x7A000101;
static constexpr PacketId RX_ID = 0x7A000001;
static constexpr PacketId TX_ID = 0x7A000002;
static constexpr PacketId TX_ID_2 = 0x7A000003;
static constexpr uint8_t FOREIGN_CHANNEL_HASH = 0x42;

class TestStreamAPI : public StreamAPI
{
  public:
    TestStreamAPI() : StreamAPI(nullptr) {}
    bool checkIsConnected() override { return true; }
};

static TestStreamAPI *streamAPI = nullptr;

void setUp(void)
{
    pipelineHarnessSetUp();
    config.lora.transparent_mode = true;
    streamAPI = new TestStreamAPI();
}

void tearDown(void)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    transparentPaths.clientGone(streamAPI);
    if (service)
        service->loop();
    radioPathService.reset();
#endif
    delete streamAPI;
    streamAPI = nullptr;
    pipelineHarnessTearDown();
}

// A frame encrypted on our own primary channel: the normal pipeline would decode, relay and dispatch it.
static meshtastic_MeshPacket makeDecodableLoraFrame(NodeNum from, NodeNum to, PacketId id)
{
    meshtastic_MeshPacket p = makeDecoded(from, to, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    p.id = id;
    p.hop_limit = 2;
    p.hop_start = 3;
    p.want_ack = !isBroadcast(to);
    p.relay_node = 0x33;
    p.next_hop = 0x44;
    p.rx_snr = 6.5f;
    p.rx_rssi = -80;
    p.has_rx_rssi = true;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    return channelEncode(p);
}

// A client-built frame: every header field set to something the normal send path would rewrite.
static meshtastic_MeshPacket makeClientFrame(PacketId id, pb_size_t payloadLen)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = REMOTE_NODE;
    p.to = ADMIN_NODE;
    p.id = id;
    p.channel = FOREIGN_CHANNEL_HASH;
    p.hop_limit = 2;
    p.hop_start = 5;
    p.want_ack = true;
    p.via_mqtt = true;
    p.next_hop = 0x0D;
    p.relay_node = 0x0B;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.encrypted.size = payloadLen;
    for (pb_size_t i = 0; i < payloadLen; i++)
        p.encrypted.bytes[i] = (uint8_t)(0xC0 ^ i);
    return p;
}

static void assertSameFrame(const meshtastic_MeshPacket &expected, const meshtastic_MeshPacket &actual)
{
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_encrypted_tag, actual.which_payload_variant);
    TEST_ASSERT_EQUAL_HEX32(expected.from, actual.from);
    TEST_ASSERT_EQUAL_HEX32(expected.to, actual.to);
    TEST_ASSERT_EQUAL_HEX32(expected.id, actual.id);
    TEST_ASSERT_EQUAL_HEX8(expected.channel, actual.channel);
    TEST_ASSERT_EQUAL_UINT8(expected.hop_limit, actual.hop_limit);
    TEST_ASSERT_EQUAL_UINT8(expected.hop_start, actual.hop_start);
    TEST_ASSERT_EQUAL(expected.want_ack, actual.want_ack);
    TEST_ASSERT_EQUAL(expected.via_mqtt, actual.via_mqtt);
    TEST_ASSERT_EQUAL_HEX8(expected.next_hop, actual.next_hop);
    TEST_ASSERT_EQUAL_HEX8(expected.relay_node, actual.relay_node);
    TEST_ASSERT_EQUAL_UINT32(expected.encrypted.size, actual.encrypted.size);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected.encrypted.bytes, actual.encrypted.bytes, expected.encrypted.size);
}

/// Pop the next QueueStatus for the client; assert it reports `id` and return its result code.
static int32_t takeQueueStatus(PacketId id)
{
    meshtastic_QueueStatus *qs = pipelineService->getQueueStatusForPhone();
    TEST_ASSERT_NOT_NULL_MESSAGE(qs, "every client frame must be answered with a QueueStatus");
    TEST_ASSERT_EQUAL_HEX32(id, qs->mesh_packet_id);
    const int32_t res = qs->res;
    pipelineService->releaseQueueStatusToPool(qs);
    return res;
}

static bool sendToRadioViaApi(const meshtastic_MeshPacket &p)
{
    meshtastic_ToRadio message = meshtastic_ToRadio_init_zero;
    message.which_payload_variant = meshtastic_ToRadio_packet_tag;
    message.packet = p;
    uint8_t encoded[meshtastic_ToRadio_size] = {};
    const size_t encodedSize = pb_encode_to_bytes(encoded, sizeof(encoded), &meshtastic_ToRadio_msg, &message);
    TEST_ASSERT_GREATER_THAN(0, encodedSize);
    return streamAPI->handleToRadio(encoded, encodedSize);
}

// Control: with the mode off, a frame to us is decoded and dispatched, and a channel broadcast is relayed.
// Without this the transparent cases could pass because the fixture never processes anything.
void test_mode_off_frames_are_processed_normally(void)
{
    config.lora.transparent_mode = false;
    runPipelineIngress(makeDecodableLoraFrame(REMOTE_NODE, LOCAL_NODE, CONTROL_ID));
    runPipelineIngress(makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, CONTROL_ID + 1));

    TEST_ASSERT_EQUAL_UINT32(1, pipelineModule->calls);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRadio->sendCalls);
    meshtastic_MeshPacket *delivered = pipelineService->getForPhone();
    TEST_ASSERT_NOT_NULL(delivered);
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_decoded_tag, delivered->which_payload_variant);
    packetPool.release(delivered);
}

// The frame reaches the client byte for byte, still encrypted, with the received channel hash and route
// bytes, and the node does nothing else with it: no module, no relay, no ACK, no history.
void test_rx_frames_reach_client_raw_and_nothing_else(void)
{
    const meshtastic_MeshPacket toUs = makeDecodableLoraFrame(REMOTE_NODE, LOCAL_NODE, RX_ID);
    const meshtastic_MeshPacket broadcast = makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, RX_ID + 1);
    runPipelineIngress(toUs);
    runPipelineIngress(broadcast);

    meshtastic_MeshPacket *delivered = pipelineService->getForPhone();
    TEST_ASSERT_NOT_NULL(delivered);
    assertSameFrame(toUs, *delivered);
    TEST_ASSERT_EQUAL_FLOAT(toUs.rx_snr, delivered->rx_snr);
    TEST_ASSERT_EQUAL_INT32(toUs.rx_rssi, delivered->rx_rssi);
    packetPool.release(delivered);
    delivered = pipelineService->getForPhone();
    TEST_ASSERT_NOT_NULL(delivered);
    assertSameFrame(broadcast, *delivered);
    packetPool.release(delivered);
    TEST_ASSERT_NULL(pipelineService->getForPhone());

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineModule->calls, "modules must not see the frame");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineRadio->sendCalls, "the node must not relay");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineRouting->ackCalls, "the node must not ACK a want_ack frame to it");
    TEST_ASSERT_FALSE_MESSAGE(pipelineRouter->historyContains(&toUs), "the frame must not enter PacketHistory");
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(&broadcast));
}

// Frames the normal pipeline filters (a repeat, one carrying our own node number) still reach the client:
// telling a retry from a duplicate is the client's call.
void test_rx_repeated_and_own_number_frames_still_reach_client(void)
{
    const meshtastic_MeshPacket frame = makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, RX_ID);
    runPipelineIngress(frame);
    runPipelineIngress(frame);
    runPipelineIngress(makeChannelBroadcastFrom(LOCAL_NODE, NODENUM_BROADCAST, RX_ID + 1));

    TEST_ASSERT_EQUAL(3, drainPhoneQueue());
    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
}

// MQTT/UDP ingress is not something the radio heard; in this mode it has nowhere to go.
void test_rx_non_lora_ingress_is_dropped(void)
{
    meshtastic_MeshPacket frame = makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, RX_ID);
    frame.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    runPipelineIngress(frame);

    TEST_ASSERT_EQUAL(0, drainPhoneQueue());
    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
}

// A client frame goes out with every header field as given. The local scheduling hints a client could
// use to hold the TX queue are cleared; a want_ack frame starts no firmware retransmission.
void test_tx_client_frame_goes_out_verbatim(void)
{
    meshtastic_MeshPacket frame = makeClientFrame(TX_ID, 32);
    frame.tx_after = 0xFFFFFFF0;
    frame.rx_snr = 9.0f;
    pipelineService->handleToRadio(frame);

    TEST_ASSERT_EQUAL_UINT32(1, pipelineRadio->sendCalls);
    const meshtastic_MeshPacket *sent = pipelineRadio->lastSent();
    assertSameFrame(makeClientFrame(TX_ID, 32), *sent);
    TEST_ASSERT_EQUAL_UINT32(0, sent->tx_after);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, sent->rx_snr);
    TEST_ASSERT_EQUAL_INT32(ERRNO_OK, takeQueueStatus(TX_ID));
    TEST_ASSERT_EQUAL_MESSAGE(0, pipelineRouter->pendingCount(), "retries belong to the client");
    TEST_ASSERT_FALSE(pipelineRouter->historyContains(sent));
    TEST_ASSERT_EQUAL_MESSAGE(0, drainPhoneQueue(), "nothing is looped back to the client");
}

// Through the PhoneAPI: a retry with the same id, and frames whose 3-byte ciphertext reads as
// POSITION_APP through the union (10 s rate limit), all go out.
void test_tx_api_frames_skip_dedup_and_portnum_rate_limits(void)
{
    const meshtastic_MeshPacket first = makeClientFrame(TX_ID, (pb_size_t)meshtastic_PortNum_POSITION_APP);
    const meshtastic_MeshPacket second = makeClientFrame(TX_ID_2, (pb_size_t)meshtastic_PortNum_POSITION_APP);

    TEST_ASSERT_TRUE(sendToRadioViaApi(first));
    TEST_ASSERT_TRUE(sendToRadioViaApi(first));
    TEST_ASSERT_TRUE(sendToRadioViaApi(second));

    TEST_ASSERT_EQUAL_UINT32(3, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(2, pipelineRadio->sentCountFor(REMOTE_NODE, TX_ID));
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRadio->sentCountFor(REMOTE_NODE, TX_ID_2));
}

// A header with no sender cannot go out (receivers drop it; the radio encoder asserts on it), nor can a
// payload past the radio's capacity or a hop field wider than its 3 header bits (the encoder would rewrite
// it). Each is refused with a result the client can act on rather than sent altered.
void test_tx_unsendable_client_frames_are_refused(void)
{
    meshtastic_MeshPacket noSender = makeClientFrame(TX_ID, 16);
    noSender.from = 0;
    pipelineService->handleToRadio(noSender);
    TEST_ASSERT_EQUAL_INT32(meshtastic_Routing_Error_BAD_REQUEST, takeQueueStatus(TX_ID));

    meshtastic_MeshPacket tooBig = makeClientFrame(TX_ID_2, (pb_size_t)(MAX_RADIO_PAYLOAD_LEN + 1));
    pipelineService->handleToRadio(tooBig);
    TEST_ASSERT_EQUAL_INT32(meshtastic_Routing_Error_TOO_LARGE, takeQueueStatus(TX_ID_2));

    meshtastic_MeshPacket hopOverflow = makeClientFrame(TX_ID + 2, 16);
    hopOverflow.hop_limit = HOP_MAX + 1;
    pipelineService->handleToRadio(hopOverflow);
    TEST_ASSERT_EQUAL_INT32(meshtastic_Routing_Error_BAD_REQUEST, takeQueueStatus(TX_ID + 2));

    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
}

// The node encrypts nothing in this mode, so a decoded packet for the mesh is refused rather than sent in
// the clear or on a channel the client did not pick; it is not looped back either.
void test_tx_decoded_packet_for_mesh_is_refused(void)
{
    meshtastic_MeshPacket text = makeDecoded(0, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    text.id = TX_ID;
    pipelineService->handleToRadio(text);

    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_INT32(ERRNO_DISABLED, takeQueueStatus(TX_ID));
    TEST_ASSERT_EQUAL(0, drainPhoneQueue());
    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
}

// A decoded packet addressed to this node is still handled locally: it is how the client sets the
// LoRaConfig (and everything else) over admin.
void test_tx_decoded_packet_to_this_node_is_still_handled(void)
{
    meshtastic_MeshPacket toUs = makeDecoded(0, LOCAL_NODE, meshtastic_PortNum_POSITION_APP, SMALL_PAYLOAD);
    toUs.id = TX_ID;
    pipelineService->handleToRadio(toUs);

    TEST_ASSERT_EQUAL_UINT32(1, pipelineModule->calls);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
}

// What the node generates on its own (module broadcasts through sendLocal(), direct Router::send() callers
// such as the beacon) stays off the air, a local broadcast is not looped back to modules or the client, and
// the client is not sent QueueStatus noise for ids it never sent.
void test_on_device_traffic_never_reaches_radio(void)
{
    meshtastic_MeshPacket *broadcast = pipelineRouter->allocForSending();
    TEST_ASSERT_NOT_NULL(broadcast);
    broadcast->decoded.portnum = meshtastic_PortNum_POSITION_APP;
    TEST_ASSERT_EQUAL_INT32(ERRNO_DISABLED, pipelineRouter->sendLocal(broadcast, RX_SRC_LOCAL));

    meshtastic_MeshPacket *direct = pipelineRouter->allocForSending();
    TEST_ASSERT_NOT_NULL(direct);
    TEST_ASSERT_EQUAL_INT32(ERRNO_DISABLED, pipelineRouter->send(direct));

    // A module send through the service: the client never sent this id, so it gets no QueueStatus for it.
    meshtastic_MeshPacket *moduleSend = pipelineRouter->allocForSending();
    TEST_ASSERT_NOT_NULL(moduleSend);
    TEST_ASSERT_EQUAL_INT32(ERRNO_DISABLED, pipelineService->sendToMesh(moduleSend, RX_SRC_LOCAL));
    TEST_ASSERT_NULL(pipelineService->getQueueStatusForPhone());

    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
    TEST_ASSERT_EQUAL(0, drainPhoneQueue());
}

// EU_866 allows 2.5% TX per hour; log an hour's worth of 10% so the node's own budget reads as spent.
// Control: an on-device send with the mode off is refused for duty cycle, proving the budget is spent.
// Then a client frame in transparent mode still goes out. Runs last: the logged airtime outlives the test
// (tearDown puts the region back to US, which has no duty-cycle limit).
void test_tx_client_frame_ignores_duty_cycle(void)
{
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    initRegion();
    airTime->logAirtime(TX_LOG, 360000);

    config.lora.transparent_mode = false;
    meshtastic_MeshPacket *own = pipelineRouter->allocForSending();
    TEST_ASSERT_NOT_NULL(own);
    TEST_ASSERT_EQUAL_INT32(meshtastic_Routing_Error_DUTY_CYCLE_LIMIT, pipelineRouter->send(own));
    TEST_ASSERT_EQUAL_UINT32(0, pipelineRadio->sendCalls);

    config.lora.transparent_mode = true;
    meshtastic_MeshPacket frame = makeClientFrame(TX_ID, 32);
    pipelineService->handleToRadio(frame);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRadio->sendCalls);
    TEST_ASSERT_EQUAL_INT32(ERRNO_OK, takeQueueStatus(TX_ID));
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)

// ---------------------------------------------------------------------------
// Several paths: TransparentPaths (src/mesh/TransparentPaths.cpp), the device's end of TransparentRequest
// ---------------------------------------------------------------------------

static constexpr uint32_t GENERATION = 0x51000001;
static constexpr uint8_t SIDE_ID = 5; // the client's number for its second path; ours is 1

static void startOnOnePath()
{
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    initRegion();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
}

/// Path 0 as this node's LoRa config has it.
static meshtastic_TransparentPath homePath()
{
    RadioPath home;
    TEST_ASSERT_TRUE(radioPathService.resolve(radioPathService.refFor(0), home));
    return toTransparentPath(home, 0, true);
}

static void requestViaApi(const meshtastic_TransparentRequest &request)
{
    meshtastic_ToRadio message = meshtastic_ToRadio_init_zero;
    message.which_payload_variant = meshtastic_ToRadio_transparent_request_tag;
    message.transparent_request = request;
    uint8_t encoded[meshtastic_ToRadio_size] = {};
    const size_t size = pb_encode_to_bytes(encoded, sizeof(encoded), &meshtastic_ToRadio_msg, &message);
    TEST_ASSERT_GREATER_THAN(0, size);
    streamAPI->handleToRadio(encoded, size);
}

static meshtastic_TransparentRequest setPathsRequest(uint32_t generation, uint8_t sideSf = 9, bool sideReceives = true)
{
    meshtastic_TransparentRequest r = meshtastic_TransparentRequest_init_zero;
    r.which_payload_variant = meshtastic_TransparentRequest_set_paths_tag;
    r.set_paths.generation = generation;
    r.set_paths.paths_count = 2;
    r.set_paths.paths[0] = homePath();
    r.set_paths.paths[1] = homePath();
    r.set_paths.paths[1].id = SIDE_ID;
    r.set_paths.paths[1].spread_factor = sideSf;
    r.set_paths.paths[1].receive = sideReceives;
    return r;
}

static meshtastic_TransparentResponse takeResponse(pb_size_t expected)
{
    meshtastic_TransparentResponse r = meshtastic_TransparentResponse_init_zero;
    TEST_ASSERT_TRUE_MESSAGE(transparentPaths.takeResponse(streamAPI, r), "the client gets an answer");
    TEST_ASSERT_EQUAL_UINT32(expected, r.which_payload_variant);
    return r;
}

static meshtastic_TransparentPlacement place(const meshtastic_TransparentRequest &request)
{
    requestViaApi(request);
    pipelineService->loop(); // the radio is reprogrammed from the main loop
    return takeResponse(meshtastic_TransparentResponse_placement_tag).placement;
}

static void useSeveralPaths()
{
    startOnOnePath();
    TEST_ASSERT_TRUE(place(setPathsRequest(GENERATION)).accepted);
}

static void transmitViaApi(uint32_t token, uint32_t pathId, PacketId id, uint32_t generation = GENERATION)
{
    meshtastic_TransparentRequest r = meshtastic_TransparentRequest_init_zero;
    r.which_payload_variant = meshtastic_TransparentRequest_transmit_tag;
    r.transmit.generation = generation;
    r.transmit.path_id = pathId;
    r.transmit.token = token;
    r.transmit.has_packet = true;
    r.transmit.packet = makeClientFrame(id, 32);
    requestViaApi(r);
}

static void assertResult(uint32_t token, meshtastic_TransparentTransmitResult_Status status)
{
    const auto r = takeResponse(meshtastic_TransparentResponse_transmit_result_tag).transmit_result;
    TEST_ASSERT_EQUAL_HEX32(token, r.token);
    TEST_ASSERT_EQUAL(status, r.status);
}

/// What the driver does with a frame it took from its queue: end the attempt, then free it.
static void radioFinishes(PacketId id, uint8_t row, TxOutcome outcome)
{
    meshtastic_MeshPacket *p = packetPool.allocCopy(makeClientFrame(id, 32));
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_TRUE(radioPathService.bindPacket(p, radioPathService.refFor(row)));
    pipelineRadio->releaseFromTxQueue(REMOTE_NODE, id, nullptr);
    RadioPathHooks::finishTx(*pipelineRadio, *p, outcome);
    if (outcome == TxOutcome::Deferred)
        packetPool.release(p); // the driver would put it back in its queue
}

// The whole exchange a client sees, through its encoded API: the request reaches the main loop, and the answer comes out
// of getFromRadio() saying which paths this one-detector radio listens on and how many it could take.
void test_paths_are_placed_and_reported_through_the_client_api(void)
{
    startOnOnePath();
    mockNodeDB->addNode(LOCAL_NODE); // the config dump reports this node
    meshtastic_ToRadio hello = meshtastic_ToRadio_init_zero;
    hello.which_payload_variant = meshtastic_ToRadio_want_config_id_tag;
    hello.want_config_id = SPECIAL_NONCE_ONLY_CONFIG;
    uint8_t buf[MAX_TO_FROM_RADIO_SIZE];
    streamAPI->handleToRadio(buf, pb_encode_to_bytes(buf, sizeof(buf), &meshtastic_ToRadio_msg, &hello));
    meshtastic_FromRadio fr;
    auto next = [&]() {
        fr = meshtastic_FromRadio_init_zero;
        const size_t n = streamAPI->getFromRadio(buf);
        TEST_ASSERT_TRUE(pb_decode_from_bytes(buf, n, &meshtastic_FromRadio_msg, &fr));
        return n;
    };
    for (int i = 0; i < 200 && fr.which_payload_variant != meshtastic_FromRadio_config_complete_id_tag; i++)
        next();
    TEST_ASSERT_EQUAL(meshtastic_FromRadio_config_complete_id_tag, fr.which_payload_variant);

    requestViaApi(setPathsRequest(GENERATION));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.publishedPathCount(), "a client's task never reprograms the radio");
    pipelineService->loop();
    for (int i = 0; i < 20 && fr.which_payload_variant != meshtastic_FromRadio_transparent_response_tag; i++)
        next();
    TEST_ASSERT_EQUAL(meshtastic_FromRadio_transparent_response_tag, fr.which_payload_variant);
    const meshtastic_TransparentPlacement &placed = fr.transparent_response.placement;
    TEST_ASSERT_TRUE(placed.accepted);
    TEST_ASSERT_EQUAL_HEX32(GENERATION, placed.generation);
    TEST_ASSERT_EQUAL_UINT8(MAX_RADIO_PATHS, placed.max_paths);
    TEST_ASSERT_EQUAL_UINT8(1, placed.max_listening);
    TEST_ASSERT_EQUAL_UINT32(2, placed.paths_count);
    TEST_ASSERT_EQUAL(meshtastic_TransparentPlacement_Status_LISTENING, placed.paths[0].status);
    TEST_ASSERT_EQUAL_UINT8(SIDE_ID, placed.paths[1].id);
    TEST_ASSERT_EQUAL(meshtastic_TransparentPlacement_Status_NO_FREE_DETECTOR, placed.paths[1].status);
    TEST_ASSERT_EQUAL_UINT8(2, radioPathService.publishedPathCount());
}

// Any path at fault refuses the whole request, says which one it was, and leaves the radio on one path.
void test_bad_paths_are_refused_and_named(void)
{
    startOnOnePath();
    struct {
        const char *why;
        void (*spoil)(meshtastic_TransparentRequest_SetPaths &);
        uint8_t atFault;
    } const cases[] = {
        {"spreading factor", [](meshtastic_TransparentRequest_SetPaths &r) { r.paths[1].spread_factor = 13; }, 1},
        {"outside the region", [](meshtastic_TransparentRequest_SetPaths &r) { r.paths[1].frequency = 433000000; }, 1},
        {"unknown bandwidth", [](meshtastic_TransparentRequest_SetPaths &r) { r.paths[1].bandwidth = 333000; }, 1},
        {"region unset",
         [](meshtastic_TransparentRequest_SetPaths &r) { r.paths[1].region = meshtastic_Config_LoRaConfig_RegionCode_UNSET; }, 1},
        {"2.4 GHz on a sub-GHz radio",
         [](meshtastic_TransparentRequest_SetPaths &r) {
             r.paths[1].region = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;
             r.paths[1].frequency = 2420000000;
         },
         1},
        {"same number twice", [](meshtastic_TransparentRequest_SetPaths &r) { r.paths[1].id = 0; }, 1},
        {"path 0 not the LoRa config's", [](meshtastic_TransparentRequest_SetPaths &r) { r.paths[0].spread_factor = 7; }, 0},
    };
    for (const auto &c : cases) {
        meshtastic_TransparentRequest r = setPathsRequest(GENERATION);
        c.spoil(r.set_paths);
        const meshtastic_TransparentPlacement placed = place(r);
        TEST_ASSERT_FALSE_MESSAGE(placed.accepted, c.why);
        TEST_ASSERT_EQUAL_MESSAGE(meshtastic_TransparentPlacement_Status_INVALID, placed.paths[c.atFault].status, c.why);
        TEST_ASSERT_NOT_EQUAL_MESSAGE(meshtastic_TransparentPlacement_Status_INVALID, placed.paths[!c.atFault].status, c.why);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.publishedPathCount(), c.why);
    }
    config.lora.transparent_mode = false;
    TEST_ASSERT_FALSE_MESSAGE(place(setPathsRequest(GENERATION)).accepted, "a normal node keeps its own radio");
}

// Each frame goes out bound to the path it names, and ends in exactly one result.
void test_each_frame_gets_one_result(void)
{
    useSeveralPaths();
    struct {
        TxOutcome outcome;
        meshtastic_TransparentTransmitResult_Status status;
        bool onAir;
    } const ends[] = {{TxOutcome::Sent, meshtastic_TransparentTransmitResult_Status_SENT, true},
                      {TxOutcome::Aborted, meshtastic_TransparentTransmitResult_Status_UNCERTAIN, true},
                      {TxOutcome::Dropped, meshtastic_TransparentTransmitResult_Status_NOT_SENT, false}};
    PacketId id = TX_ID + 0x100;
    for (const auto &end : ends) {
        pipelineRadio->holdInTxQueueOnPath(REMOTE_NODE, id, radioPathService.refFor(1));
        transmitViaApi(id, SIDE_ID, id);
        assertSameFrame(makeClientFrame(id, 32), *pipelineRadio->lastSent());
        pipelineService->loop();
        TEST_ASSERT_FALSE_MESSAGE(transparentPaths.hasResponse(streamAPI), "no result while it waits in the queue");
        radioFinishes(id, 1, TxOutcome::Deferred);
        TEST_ASSERT_FALSE_MESSAGE(transparentPaths.hasResponse(streamAPI), "a busy channel is not a result");
        radioFinishes(id, 1, end.outcome);
        const auto r = takeResponse(meshtastic_TransparentResponse_transmit_result_tag).transmit_result;
        TEST_ASSERT_EQUAL_HEX32(id, r.token);
        TEST_ASSERT_EQUAL(end.status, r.status);
        TEST_ASSERT_EQUAL_MESSAGE(end.onAir, r.airtime_ms != 0, "airtime only for a frame that was on the air");
        pipelineService->loop();
        TEST_ASSERT_FALSE_MESSAGE(transparentPaths.hasResponse(streamAPI), "and only one result");
        id++;
    }
}

// A frame the queue drops never reaches the end of an attempt; the client must hear of it all the same.
void test_a_frame_lost_from_the_queue_is_reported(void)
{
    useSeveralPaths();
    pipelineRadio->holdInTxQueueOnPath(REMOTE_NODE, TX_ID, radioPathService.refFor(1));
    transmitViaApi(1, SIDE_ID, TX_ID);
    pipelineRadio->releaseFromTxQueue(REMOTE_NODE, TX_ID, nullptr);
    pipelineService->loop();
    assertResult(1, meshtastic_TransparentTransmitResult_Status_NOT_SENT);
}

// Frames that name paths the device does not have must not go out on another one.
void test_frames_for_other_paths_are_refused(void)
{
    useSeveralPaths();
    transmitViaApi(1, 3, TX_ID);
    assertResult(1, meshtastic_TransparentTransmitResult_Status_REFUSED);
    transmitViaApi(2, SIDE_ID, TX_ID, GENERATION + 1);
    assertResult(2, meshtastic_TransparentTransmitResult_Status_REFUSED);
    pipelineRadio->failSend = true;
    transmitViaApi(3, SIDE_ID, TX_ID);
    assertResult(3, meshtastic_TransparentTransmitResult_Status_REFUSED);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, pipelineRadio->sendCalls, "only the last one got as far as the radio");
}

// A received frame carries the client's number for its path, or none if the radio could not tell. It waits for the
// client without holding the paths in use, or the next change of paths could never be made.
void test_received_frames_name_the_clients_path(void)
{
    useSeveralPaths();
    radioPathService.noteReceivePlacedPaths((const PathRef[]){radioPathService.refFor(0), radioPathService.refFor(1)}, 2);
    for (const bool known : {true, false}) {
        const meshtastic_MeshPacket frame = makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, RX_ID + known);
        meshtastic_MeshPacket *copy = packetPool.allocCopy(frame);
        RxContext rx;
        rx.airtimeMs = 123;
        rx.path = known ? radioPathService.refFor(1) : PathRef{};
        rx.flags = RX_CONTEXT_PHYSICAL | (known ? RX_CONTEXT_VALID : 0);
        TEST_ASSERT_TRUE(known ? radioPathService.bindRxContext(copy, rx) : radioPathService.bindUnknownRxCapture(copy, rx));
        pipelineRouter->enqueueReceivedMessage(copy);
        pipelineRouter->runOnce();
        TEST_ASSERT_FALSE_MESSAGE(radioPathService.isPinned(), "a waiting frame must not hold the paths");
        const auto heard = takeResponse(meshtastic_TransparentResponse_receive_tag).receive;
        TEST_ASSERT_EQUAL_HEX32(GENERATION, heard.generation);
        TEST_ASSERT_EQUAL(known, heard.has_path_id);
        if (known) {
            TEST_ASSERT_EQUAL_UINT8(SIDE_ID, heard.path_id);
            TEST_ASSERT_EQUAL_UINT32(123, heard.airtime_ms);
        }
        assertSameFrame(frame, heard.packet);
    }
    TEST_ASSERT_EQUAL_MESSAGE(0, drainPhoneQueue(), "and does not come a second time as FromRadio.packet");
}

// The paths belong to the client's connection, to transparent mode, and to the LoRa config that path 0 came from.
void test_paths_end_with_the_client_the_mode_or_the_lora_config(void)
{
    for (int how = 0; how < 3; how++) {
        config.lora.transparent_mode = true;
        useSeveralPaths();
        TEST_ASSERT_EQUAL_UINT8(2, radioPathService.publishedPathCount());
        if (how == 0)
            transparentPaths.clientGone(streamAPI);
        else if (how == 1)
            config.lora.transparent_mode = false;
        else {
            config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
            TEST_ASSERT_TRUE(nodeDB->applyCommittedRadioConfig());
        }
        pipelineService->loop();
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.publishedPathCount(), "back to one path");
        transmitViaApi(1, SIDE_ID, TX_ID);
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, pipelineRadio->sendCalls, "and nothing goes out on the old ones");
        meshtastic_TransparentResponse ignored;
        while (transparentPaths.takeResponse(streamAPI, ignored))
            ;
    }
}
#endif

void setup()
{
    pipelineHarnessCreate();
    UNITY_BEGIN();
    RUN_TEST(test_mode_off_frames_are_processed_normally);
    RUN_TEST(test_rx_frames_reach_client_raw_and_nothing_else);
    RUN_TEST(test_rx_repeated_and_own_number_frames_still_reach_client);
    RUN_TEST(test_rx_non_lora_ingress_is_dropped);
    RUN_TEST(test_tx_client_frame_goes_out_verbatim);
    RUN_TEST(test_tx_api_frames_skip_dedup_and_portnum_rate_limits);
    RUN_TEST(test_tx_unsendable_client_frames_are_refused);
    RUN_TEST(test_tx_decoded_packet_for_mesh_is_refused);
    RUN_TEST(test_tx_decoded_packet_to_this_node_is_still_handled);
    RUN_TEST(test_on_device_traffic_never_reaches_radio);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    RUN_TEST(test_paths_are_placed_and_reported_through_the_client_api);
    RUN_TEST(test_bad_paths_are_refused_and_named);
    RUN_TEST(test_each_frame_gets_one_result);
    RUN_TEST(test_a_frame_lost_from_the_queue_is_reported);
    RUN_TEST(test_frames_for_other_paths_are_refused);
    RUN_TEST(test_received_frames_name_the_clients_path);
    RUN_TEST(test_paths_end_with_the_client_the_mode_or_the_lora_config);
#endif
    RUN_TEST(test_tx_client_frame_ignores_duty_cycle); // last: leaves TX airtime logged
    const int result = UNITY_END();
    pipelineHarnessDestroy();
    exit(result);
}

void loop() {}

#else // XEdDSA or PKI excluded: the ingress harness needs both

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
