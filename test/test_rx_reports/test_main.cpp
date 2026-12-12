// Receive reports: what the radio hears, streamed to a client connection that subscribed.
//
// Under test:
//   - RxReportStream in src/mesh/RxReports.{h,cpp}: per-client subscriptions, the shared report and
//     traceroute rings with a cursor per client, the LoRa coding-rate/airtime notes, and the
//     RxReport fields built from each copy.
//   - The tap at the top of Router::perhapsHandleReceived() (src/mesh/Router.cpp), which hands every copy,
//     repeats included, to the stream ahead of the ignore lists and duplicate filtering.
//   - PhoneAPI (src/mesh/PhoneAPI.cpp): ToRadio.rx_report_subscription, the drain into FromRadio.rx_report
//     and FromRadio.packet, available(), and the release at close().
//
// Why: a client mapping the mesh needs every copy the radio hears, and duplicate filtering drops all but
// the first before modules or the phone see them. Overheard traceroutes (to another node) carry the route
// as it stood on air, which the client cannot get any other way. Both are per connection: a client that
// never asked must see no change, and a subscription must not outlive its connection.
//
// Regressions guarded:
//   - Drop the Router tap, or move it below duplicate filtering, and repeats are never reported.
//   - Compute `repeat` after the history update (or with it) and the first copy reads as a repeat.
//   - Lose the decode-state mapping and an unknown-channel frame reads as decoded (or the reverse).
//   - Forget to release at close() and a closed connection's subscription leaks into the next client.
//   - Accept a subscription before want_config and a client that never handshakes holds a slot forever.
//   - Drop the per-client cursor clamp and a slow client reads stale slots after the ring wraps.
//   - Start a new subscriber at 0 instead of the ring head and it replays another client's backlog.
//   - Deliver a traceroute addressed to us through the stream and the client gets it twice.
//   - Attach a coding-rate note to the wrong packet, or keep one past NOTE_MAX_AGE_MS.

#include "MeshTypes.h" // BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA)

#include "mesh/RxReports.h"
#include "mesh/StreamAPI.h"
#include "support/AuthPipelineHarness.h"

// PacketHistory outlives each case, so every case uses its own id range.
static constexpr PacketId REPEAT_ID = 0x5B000100;
static constexpr PacketId UNKNOWN_ID = 0x5B000200;
static constexpr PacketId IGNORED_ID = 0x5B000300;
static constexpr PacketId CLOSE_ID = 0x5B000400;
static constexpr PacketId EARLY_ID = 0x5B000500;
static constexpr PacketId REPLACE_ID = 0x5B000600;
static constexpr PacketId TRACE_ID = 0x5B000700;
static constexpr PacketId NOTE_ID = 0x5B000800;
static constexpr PacketId OFF_ID = 0x5B000900;
static constexpr NodeNum OTHER_NODE = 0x0E0E0E0E;

class TestStreamAPI : public StreamAPI
{
  public:
    TestStreamAPI() : StreamAPI(nullptr) {}
    bool checkIsConnected() override { return true; }
};

static TestStreamAPI *api = nullptr;

void setUp(void)
{
    pipelineHarnessSetUp();
    api = new TestStreamAPI();
}

void tearDown(void)
{
    delete api; // closes the connection, which must release its subscription
    api = nullptr;
    pipelineHarnessTearDown();
}

static void sendToRadio(const meshtastic_ToRadio &message)
{
    uint8_t encoded[meshtastic_ToRadio_size] = {};
    const size_t encodedSize = pb_encode_to_bytes(encoded, sizeof(encoded), &meshtastic_ToRadio_msg, &message);
    TEST_ASSERT_GREATER_THAN(0, encodedSize);
    api->handleToRadio(encoded, encodedSize);
}

static void subscribe(bool reports, bool traceroutes)
{
    meshtastic_ToRadio message = meshtastic_ToRadio_init_zero;
    message.which_payload_variant = meshtastic_ToRadio_rx_report_subscription_tag;
    message.rx_report_subscription.rx_reports = reports;
    message.rx_report_subscription.overheard_traceroutes = traceroutes;
    sendToRadio(message);
}

static bool readOne(meshtastic_FromRadio &out)
{
    uint8_t buf[meshtastic_FromRadio_size];
    const size_t len = api->getFromRadio(buf);
    if (len == 0)
        return false;
    out = meshtastic_FromRadio_init_zero;
    TEST_ASSERT_TRUE_MESSAGE(pb_decode_from_bytes(buf, len, &meshtastic_FromRadio_msg, &out), "undecodable FromRadio");
    return true;
}

/// Handshake to STATE_SEND_PACKETS and read out everything queued.
static void connect()
{
    if (!nodeDB->getMeshNode(LOCAL_NODE))
        mockNodeDB->addNode(LOCAL_NODE); // the config dump sends our own record
    meshtastic_ToRadio message = meshtastic_ToRadio_init_zero;
    message.which_payload_variant = meshtastic_ToRadio_want_config_id_tag;
    message.want_config_id = 4242;
    sendToRadio(message);
    meshtastic_FromRadio msg;
    for (unsigned i = 0; i < 600; i++) {
        TEST_ASSERT_TRUE_MESSAGE(readOne(msg), "config dump stalled");
        if (msg.which_payload_variant == meshtastic_FromRadio_config_complete_id_tag)
            break;
    }
    TEST_ASSERT_EQUAL(meshtastic_FromRadio_config_complete_id_tag, msg.which_payload_variant);
    while (api->available() && readOne(msg)) {
    }
}

struct Drained {
    std::vector<meshtastic_RxReport> reports;
    std::vector<meshtastic_MeshPacket> traceroutes; // decoded TRACEROUTE_APP packets, from any source
};

static Drained drain()
{
    Drained d;
    meshtastic_FromRadio msg;
    for (unsigned i = 0; i < 400 && api->available(); i++) {
        if (!readOne(msg))
            continue;
        if (msg.which_payload_variant == meshtastic_FromRadio_rx_report_tag)
            d.reports.push_back(msg.rx_report);
        else if (msg.which_payload_variant == meshtastic_FromRadio_packet_tag &&
                 msg.packet.which_payload_variant == meshtastic_MeshPacket_decoded_tag &&
                 msg.packet.decoded.portnum == meshtastic_PortNum_TRACEROUTE_APP)
            d.traceroutes.push_back(msg.packet);
    }
    return d;
}

static meshtastic_MeshPacket makeTraceroute(NodeNum to, PacketId id)
{
    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, to, meshtastic_PortNum_TRACEROUTE_APP, 0);
    meshtastic_RouteDiscovery route = meshtastic_RouteDiscovery_init_zero;
    route.route_count = 1;
    route.route[0] = 0x11111111;
    route.snr_towards_count = 2;
    route.snr_towards[0] = 24;
    route.snr_towards[1] = -8;
    p.decoded.payload.size =
        pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_RouteDiscovery_msg, &route);
    p.decoded.want_response = true;
    p.id = id;
    p.hop_start = 3;
    p.hop_limit = 2;
    p.relay_node = 0x11;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    return channelEncode(p);
}

// --- Through the router and PhoneAPI ---

// A first copy and its relayed repeat each produce one report, in order, with the header fields of that
// copy. The repeat is dropped as a dupe before modules, so only the tap can have seen it.
void test_rxReports_firstCopyAndRepeat_eachReported(void)
{
    connect();
    subscribe(true, false);
    meshtastic_MeshPacket first = makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, REPEAT_ID);
    first.rx_snr = 7.25f;
    first.rx_rssi = -91;
    first.has_rx_rssi = true;
    first.relay_node = 0x0B;
    meshtastic_MeshPacket second = makeRelayedCopy(first);
    second.rx_snr = -3.5f;
    second.rx_rssi = -110;
    runPipelineIngress(first);
    runPipelineIngress(second);

    const Drained d = drain();
    TEST_ASSERT_EQUAL_size_t(2, d.reports.size());
    const meshtastic_RxReport &a = d.reports[0], &b = d.reports[1];
    TEST_ASSERT_FALSE_MESSAGE(a.repeat, "the first copy is not a repeat");
    TEST_ASSERT_TRUE_MESSAGE(b.repeat, "the relayed copy is a repeat");
    TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE, a.from);
    TEST_ASSERT_EQUAL_HEX32(NODENUM_BROADCAST, a.to);
    TEST_ASSERT_EQUAL_HEX32(REPEAT_ID, a.id);
    TEST_ASSERT_EQUAL_HEX32(REPEAT_ID, b.id);
    TEST_ASSERT_EQUAL_FLOAT(7.25f, a.rx_snr);
    TEST_ASSERT_EQUAL_INT32(-91, a.rx_rssi);
    TEST_ASSERT_EQUAL_FLOAT(-3.5f, b.rx_snr);
    TEST_ASSERT_EQUAL_INT32(-110, b.rx_rssi);
    TEST_ASSERT_EQUAL_UINT32(2, a.hop_start);
    TEST_ASSERT_EQUAL_UINT32(1, a.hop_limit);
    TEST_ASSERT_EQUAL_UINT32(0, b.hop_limit);
    TEST_ASSERT_EQUAL_HEX32(0x0B, a.relay_node);
    TEST_ASSERT_EQUAL_HEX32(0x42, b.relay_node);
    TEST_ASSERT_EQUAL_HEX32(first.channel, a.channel);
    TEST_ASSERT_EQUAL(meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA, a.transport_mechanism);
    TEST_ASSERT_EQUAL_UINT32(first.encrypted.size + MESHTASTIC_HEADER_LENGTH, a.size);
    TEST_ASSERT_EQUAL(meshtastic_RxReport_DecodeState_DECODED, a.decode_state);
    TEST_ASSERT_EQUAL(meshtastic_RxReport_DecodeState_DECODED, b.decode_state);
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TEXT_MESSAGE_APP, a.portnum);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(a.rx_uptime_ms, b.rx_uptime_ms);
}

// A frame on a channel we hold no key for is still reported, as NO_CHANNEL with its hash and no portnum.
void test_rxReports_unknownChannel_reportedAsNoChannel(void)
{
    connect();
    subscribe(true, false);
    meshtastic_MeshPacket foreign = makeUnknownChannelBroadcast(UNKNOWN_ID);
    foreign.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    runPipelineIngress(foreign);

    const Drained d = drain();
    TEST_ASSERT_EQUAL_size_t(1, d.reports.size());
    TEST_ASSERT_EQUAL(meshtastic_RxReport_DecodeState_NO_CHANNEL, d.reports[0].decode_state);
    TEST_ASSERT_EQUAL_HEX32(0xFE, d.reports[0].channel);
    TEST_ASSERT_EQUAL(meshtastic_PortNum_UNKNOWN_APP, d.reports[0].portnum);
    TEST_ASSERT_EQUAL_UINT32(16 + MESHTASTIC_HEADER_LENGTH, d.reports[0].size);
}

// The radio heard a sender on the ignore list, so the report says so even though the router drops it.
void test_rxReports_ignoredSender_stillReported(void)
{
    connect();
    subscribe(true, false);
    config.lora.ignore_incoming_count = 1;
    config.lora.ignore_incoming[0] = REMOTE_NODE;
    runPipelineIngress(makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, IGNORED_ID));

    const Drained d = drain();
    TEST_ASSERT_EQUAL_size_t(1, d.reports.size());
    TEST_ASSERT_EQUAL_HEX32(IGNORED_ID, d.reports[0].id);
}

// A client that never subscribed, or turned both streams off, sees no report and no overheard traceroute.
void test_rxReports_notSubscribedOrOff_nothingStreamed(void)
{
    connect();
    runPipelineIngress(makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, OFF_ID));
    runPipelineIngress(makeTraceroute(OTHER_NODE, OFF_ID + 1));
    Drained d = drain();
    TEST_ASSERT_EQUAL_size_t(0, d.reports.size());
    TEST_ASSERT_EQUAL_size_t(0, d.traceroutes.size());
    TEST_ASSERT_FALSE(rxReports.active());

    subscribe(true, true);
    TEST_ASSERT_TRUE(rxReports.active());
    subscribe(false, false);
    TEST_ASSERT_FALSE_MESSAGE(rxReports.active(), "an all-off subscription must drop the client");
    runPipelineIngress(makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, OFF_ID + 2));
    d = drain();
    TEST_ASSERT_EQUAL_size_t(0, d.reports.size());
}

// A new subscription replaces the old one: turning reports off while keeping traceroutes stops reports.
void test_rxReports_subscriptionReplacesPrevious(void)
{
    connect();
    subscribe(true, false);
    subscribe(false, true);
    runPipelineIngress(makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, REPLACE_ID));
    const Drained d = drain();
    TEST_ASSERT_EQUAL_size_t(0, d.reports.size());
    TEST_ASSERT_TRUE(rxReports.active());
}

// The subscription ends at close(): a reconnect on the same PhoneAPI starts unsubscribed.
void test_rxReports_close_endsSubscription(void)
{
    connect();
    subscribe(true, true);
    meshtastic_ToRadio bye = meshtastic_ToRadio_init_zero;
    bye.which_payload_variant = meshtastic_ToRadio_disconnect_tag;
    sendToRadio(bye);
    TEST_ASSERT_FALSE_MESSAGE(rxReports.active(), "close() must release the subscription");

    connect();
    runPipelineIngress(makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, CLOSE_ID));
    TEST_ASSERT_EQUAL_size_t(0, drain().reports.size());
}

// Before want_config there is no connection for the subscription to end with, so it is ignored.
void test_rxReports_beforeWantConfig_ignored(void)
{
    subscribe(true, true);
    TEST_ASSERT_FALSE(rxReports.active());
    connect();
    runPipelineIngress(makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, EARLY_ID));
    TEST_ASSERT_EQUAL_size_t(0, drain().reports.size());
}

// An overheard traceroute reaches the client as a decoded MeshPacket for every copy, route as heard;
// one addressed to us is left to the normal path. With only reports on, no traceroute packet is added.
void test_rxReports_overheardTraceroute_deliveredPerCopy(void)
{
    connect();
    subscribe(false, true);
    const meshtastic_MeshPacket overheard = makeTraceroute(OTHER_NODE, TRACE_ID);
    runPipelineIngress(overheard);
    runPipelineIngress(makeRelayedCopy(overheard));

    Drained d = drain();
    TEST_ASSERT_EQUAL_size_t(2, d.traceroutes.size());
    for (const meshtastic_MeshPacket &p : d.traceroutes) {
        TEST_ASSERT_EQUAL_HEX32(REMOTE_NODE, p.from);
        TEST_ASSERT_EQUAL_HEX32(OTHER_NODE, p.to);
        TEST_ASSERT_EQUAL_HEX32(TRACE_ID, p.id);
        meshtastic_RouteDiscovery route = meshtastic_RouteDiscovery_init_zero;
        TEST_ASSERT_TRUE(
            pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_RouteDiscovery_msg, &route));
        TEST_ASSERT_EQUAL_UINT8(1, route.route_count);
        TEST_ASSERT_EQUAL_HEX32(0x11111111, route.route[0]);
        TEST_ASSERT_EQUAL_UINT8(2, route.snr_towards_count);
    }
    TEST_ASSERT_EQUAL_HEX32(0x11, d.traceroutes[0].relay_node);
    TEST_ASSERT_EQUAL_HEX32(0x42, d.traceroutes[1].relay_node);
    TEST_ASSERT_EQUAL_UINT8(2, d.traceroutes[0].hop_limit);
    TEST_ASSERT_EQUAL_UINT8(1, d.traceroutes[1].hop_limit);

    subscribe(true, false);
    runPipelineIngress(makeTraceroute(OTHER_NODE, TRACE_ID + 1));
    d = drain();
    TEST_ASSERT_EQUAL_size_t(1, d.reports.size());
    TEST_ASSERT_EQUAL(meshtastic_PortNum_TRACEROUTE_APP, d.reports[0].portnum);
    TEST_ASSERT_EQUAL_size_t(0, d.traceroutes.size());
}

// The radio's note for a frame lends its coding rate and airtime to that frame's report only.
void test_rxReports_loraNote_attachedToItsPacket(void)
{
    connect();
    subscribe(true, false);
    meshtastic_MeshPacket *noted = packetPool.allocCopy(makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, NOTE_ID));
    meshtastic_MeshPacket unnoted = makeChannelBroadcastFrom(REMOTE_NODE, NODENUM_BROADCAST, NOTE_ID + 1);
    rxReports.noteLoraRx(noted, 5, 1234);
    runPipelineIngress(unnoted);
    pipelineRouter->enqueueReceivedMessage(noted);
    pipelineRouter->runOnce();

    const Drained d = drain();
    TEST_ASSERT_EQUAL_size_t(2, d.reports.size());
    TEST_ASSERT_EQUAL_HEX32(NOTE_ID + 1, d.reports[0].id);
    TEST_ASSERT_EQUAL_UINT32(0, d.reports[0].coding_rate);
    TEST_ASSERT_EQUAL_UINT32(0, d.reports[0].airtime_ms);
    TEST_ASSERT_EQUAL_HEX32(NOTE_ID, d.reports[1].id);
    TEST_ASSERT_EQUAL_UINT32(5, d.reports[1].coding_rate);
    TEST_ASSERT_EQUAL_UINT32(1234, d.reports[1].airtime_ms);
}

// --- RxReportStream alone, with stand-in client handles ---

static meshtastic_MeshPacket makeHeard(PacketId id)
{
    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_TEXT_MESSAGE_APP, 4);
    p.id = id;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    return p;
}

static meshtastic_RxReportSubscription subscription(bool reports, bool traceroutes)
{
    meshtastic_RxReportSubscription s = meshtastic_RxReportSubscription_init_zero;
    s.rx_reports = reports;
    s.overheard_traceroutes = traceroutes;
    return s;
}

static std::vector<uint32_t> reportIds(RxReportStream &s, const void *client)
{
    std::vector<uint32_t> ids;
    meshtastic_FromRadio out;
    while (s.nextFor(client, out)) {
        TEST_ASSERT_EQUAL(meshtastic_FromRadio_rx_report_tag, out.which_payload_variant);
        ids.push_back(out.rx_report.id);
    }
    return ids;
}

// A client that falls more than a ring behind resumes at the oldest report still held, in order, and
// never rereads an overwritten slot.
void test_rxReports_slowClient_losesOldestOnly(void)
{
    RxReportStream s;
    int client;
    TEST_ASSERT_TRUE(s.subscribe(&client, subscription(true, false)));
    const uint32_t total = RxReportStream::REPORT_SLOTS + 3;
    for (uint32_t i = 0; i < total; i++)
        s.observe(makeHeard(1000 + i), false, LOCAL_NODE);

    const std::vector<uint32_t> ids = reportIds(s, &client);
    TEST_ASSERT_EQUAL_size_t(RxReportStream::REPORT_SLOTS, ids.size());
    for (size_t i = 0; i < ids.size(); i++)
        TEST_ASSERT_EQUAL_UINT32(1000 + 3 + i, ids[i]);
    TEST_ASSERT_FALSE(s.hasFor(&client));
}

// Each client reads every report on its own cursor; one that joins later starts at what arrives next.
void test_rxReports_clients_haveIndependentCursors(void)
{
    RxReportStream s;
    int early, late;
    s.subscribe(&early, subscription(true, false));
    s.observe(makeHeard(2000), false, LOCAL_NODE);
    s.subscribe(&late, subscription(true, false));
    s.observe(makeHeard(2001), false, LOCAL_NODE);

    const std::vector<uint32_t> lateIds = reportIds(s, &late);
    TEST_ASSERT_EQUAL_size_t(1, lateIds.size());
    TEST_ASSERT_EQUAL_UINT32(2001, lateIds[0]);
    const std::vector<uint32_t> earlyIds = reportIds(s, &early);
    TEST_ASSERT_EQUAL_size_t(2, earlyIds.size());
    TEST_ASSERT_EQUAL_UINT32(2000, earlyIds[0]);
    TEST_ASSERT_EQUAL_UINT32(2001, earlyIds[1]);
}

// Clients past MAX_CLIENTS are refused rather than evicting a live one; a released slot is reusable.
void test_rxReports_clientSlots_refuseWhenFull(void)
{
    RxReportStream s;
    int clients[RxReportStream::MAX_CLIENTS + 1];
    for (size_t i = 0; i < RxReportStream::MAX_CLIENTS; i++)
        TEST_ASSERT_TRUE(s.subscribe(&clients[i], subscription(true, false)));
    TEST_ASSERT_FALSE(s.subscribe(&clients[RxReportStream::MAX_CLIENTS], subscription(true, false)));
    s.observe(makeHeard(3000), false, LOCAL_NODE);
    TEST_ASSERT_TRUE_MESSAGE(s.hasFor(&clients[0]), "a refused client must not evict an existing one");

    s.release(&clients[1]);
    TEST_ASSERT_TRUE(s.subscribe(&clients[RxReportStream::MAX_CLIENTS], subscription(true, false)));
}

// A traceroute addressed to us is not an overheard one: the normal path already delivers it.
void test_rxReports_tracerouteToUs_notStreamed(void)
{
    RxReportStream s;
    int client;
    s.subscribe(&client, subscription(false, true));
    meshtastic_MeshPacket toUs = makeDecoded(REMOTE_NODE, LOCAL_NODE, meshtastic_PortNum_TRACEROUTE_APP, 4);
    s.observe(toUs, false, LOCAL_NODE);
    TEST_ASSERT_FALSE(s.hasFor(&client));

    toUs.to = OTHER_NODE;
    s.observe(toUs, false, LOCAL_NODE);
    TEST_ASSERT_TRUE(s.hasFor(&client));
    s.release(&client); // returns the held copy to packetPool
}

// A note older than NOTE_MAX_AGE_MS belongs to a frame that never reached observe(); a later packet in
// the same pool slot must not inherit its coding rate.
void test_rxReports_staleNote_notAttached(void)
{
    RxReportStream s;
    int client;
    s.subscribe(&client, subscription(true, false));
    meshtastic_MeshPacket p = makeHeard(4000);
    Time::setTestMillis(10000);
    s.noteLoraRx(&p, 8, 300);
    Time::advanceTestMillis(RxReportStream::NOTE_MAX_AGE_MS);
    s.observe(p, false, LOCAL_NODE);
    meshtastic_FromRadio out;
    TEST_ASSERT_TRUE(s.nextFor(&client, out));
    TEST_ASSERT_EQUAL_UINT32(0, out.rx_report.coding_rate);
    TEST_ASSERT_EQUAL_UINT32(0, out.rx_report.airtime_ms);

    p.id = 4001;
    s.noteLoraRx(&p, 8, 300);
    Time::advanceTestMillis(RxReportStream::NOTE_MAX_AGE_MS - 1);
    s.observe(p, false, LOCAL_NODE);
    TEST_ASSERT_TRUE(s.nextFor(&client, out));
    TEST_ASSERT_EQUAL_UINT32(8, out.rx_report.coding_rate);
    TEST_ASSERT_EQUAL_UINT32(300, out.rx_report.airtime_ms);
}

void setup()
{
    pipelineHarnessCreate();
    UNITY_BEGIN();
    RUN_TEST(test_rxReports_firstCopyAndRepeat_eachReported);
    RUN_TEST(test_rxReports_unknownChannel_reportedAsNoChannel);
    RUN_TEST(test_rxReports_ignoredSender_stillReported);
    RUN_TEST(test_rxReports_notSubscribedOrOff_nothingStreamed);
    RUN_TEST(test_rxReports_subscriptionReplacesPrevious);
    RUN_TEST(test_rxReports_close_endsSubscription);
    RUN_TEST(test_rxReports_beforeWantConfig_ignored);
    RUN_TEST(test_rxReports_overheardTraceroute_deliveredPerCopy);
    RUN_TEST(test_rxReports_loraNote_attachedToItsPacket);
    RUN_TEST(test_rxReports_slowClient_losesOldestOnly);
    RUN_TEST(test_rxReports_clients_haveIndependentCursors);
    RUN_TEST(test_rxReports_clientSlots_refuseWhenFull);
    RUN_TEST(test_rxReports_tracerouteToUs_notStreamed);
    RUN_TEST(test_rxReports_staleNote_notAttached);
    const int result = UNITY_END();
    pipelineHarnessDestroy();
    exit(result);
}

#else // XEdDSA or PKI excluded: the ingress harness needs both

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}

#endif

void loop() {}
