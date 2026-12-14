// Duplicate and own-echo MQTT uplink filtering for USERPREFS_MQTT_UPLINK_ALL_SEEN.
//
// Symbols under test:
//   - Router::publishFilteredToMqtt(), Router::publishDecodedToMqtt(), and
//     Router::perhapsHandleReceived() in src/mesh/Router.cpp
//   - isDefaultServer() / MQTT::isUsingDefaultServer() in src/mqtt/MQTT.cpp
//
// Why: when USERPREFS_MQTT_UPLINK_ALL_SEEN is enabled on a private/custom MQTT broker,
// analytics gateways need every heard copy of decodable channel traffic (duplicates and
// overheard rebroadcasts of our own packets) with that copy's link metrics (relay_node,
// rx_snr, rx_rssi, hop_limit, rx_time). That behavior must remain strictly off by default,
// never activate against the public default broker (including case/dot/whitespace variants),
// never uplink PKI DMs multiple times, never re-uplink via_mqtt copies, never leak
// plaintext when mqtt.encryption_enabled is true, and still honor post-decode filters.
//
// Regressions guarded:
//   - Duplicates or own-number echoes uploaded when the feature flag is off or when
//     configured for the default public broker.
//   - Duplicate copies losing their own relay_node/SNR/RSSI/hop_limit or leaking
//     plaintext under encryption_enabled when reprocessPacket() decodes in place.
//   - PKI DMs (addressed to us or opaque between peers) uploaded more than once.
//   - via_mqtt duplicates or post-decode-filtered packets (disabled NeighborInfo,
//     non-standard ports under CORE_PORTNUMS_ONLY) bypassing policy on duplicate copies.

#include "MeshTypes.h" // include BEFORE TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#if !(MESHTASTIC_EXCLUDE_PKI) && !(MESHTASTIC_EXCLUDE_XEDDSA) && !MESHTASTIC_EXCLUDE_MQTT

#include "memory/MemAudit.h"
#include "mqtt/ServiceEnvelope.h"
#include "support/AuthPipelineHarness.h"

namespace
{

class UplinkTestMqtt : public AuthPipelineMqtt
{
  public:
    struct PublishedEnvelope {
        std::string topic;
        std::basic_string<uint8_t> bytes;
    };

    bool popEnvelope(PublishedEnvelope &out)
    {
        QueueEntry *entry = mqttQueue.dequeuePtr(0);
        if (!entry)
            return false;
        out.topic = entry->topic;
        out.bytes = entry->envBytes;
        delete entry;
        return true;
    }
};

static UplinkTestMqtt *uplinkMqtt = nullptr;

static void configureMqtt(const char *address, bool encryptionEnabled)
{
    delete pipelineMqtt;
    mqtt = pipelineMqtt = uplinkMqtt = nullptr;

    moduleConfig.mqtt.enabled = true;
    moduleConfig.mqtt.encryption_enabled = encryptionEnabled;
    memset(moduleConfig.mqtt.address, 0, sizeof(moduleConfig.mqtt.address));
    strncpy(moduleConfig.mqtt.address, address, sizeof(moduleConfig.mqtt.address) - 1);

    channels.getByIndex(0).settings.uplink_enabled = true;

    uplinkMqtt = new UplinkTestMqtt();
    mqtt = pipelineMqtt = uplinkMqtt;
}

static meshtastic_MeshPacket makeChannelTextPacket(NodeNum from, NodeNum to, PacketId id, uint8_t hopLimit = 2,
                                                   uint8_t hopStart = 3, uint8_t relayNode = 0x11, float rxSnr = 5.5f,
                                                   int32_t rxRssi = -80)
{
    meshtastic_MeshPacket p = makeDecoded(from, to, meshtastic_PortNum_TEXT_MESSAGE_APP, SMALL_PAYLOAD);
    p.id = id;
    p.hop_limit = hopLimit;
    p.hop_start = hopStart;
    p.relay_node = relayNode;
    p.rx_snr = rxSnr;
    p.rx_rssi = rxRssi;
    p.has_rx_rssi = true;
    p.decoded.has_bitfield = true;
    p.decoded.bitfield = BITFIELD_OK_TO_MQTT_MASK;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    return channelEncode(p);
}

static void popAndVerifyEnvelope(const char *expectedChannelId, PacketId expectedId, uint8_t expectedRelay, float expectedSnr,
                                 int32_t expectedRssi, uint8_t expectedHopLimit, bool expectEncryptedVariant)
{
    UplinkTestMqtt::PublishedEnvelope raw;
    TEST_ASSERT_TRUE(uplinkMqtt->popEnvelope(raw));
    const DecodedServiceEnvelope env(raw.bytes.data(), raw.bytes.size());
    TEST_ASSERT_TRUE_MESSAGE(env.validDecode, "ServiceEnvelope must decode cleanly");
    TEST_ASSERT_NOT_NULL(env.packet);
    TEST_ASSERT_EQUAL_STRING(expectedChannelId, env.channel_id);
    TEST_ASSERT_EQUAL_UINT32(expectedId, env.packet->id);
    TEST_ASSERT_EQUAL_UINT8(expectedRelay, env.packet->relay_node);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, expectedSnr, env.packet->rx_snr);
    TEST_ASSERT_EQUAL_INT32(expectedRssi, env.packet->rx_rssi);
    TEST_ASSERT_EQUAL_UINT8(expectedHopLimit, env.packet->hop_limit);
    TEST_ASSERT_TRUE(env.packet->has_rx_time);
    TEST_ASSERT_EQUAL(expectEncryptedVariant ? meshtastic_MeshPacket_encrypted_tag : meshtastic_MeshPacket_decoded_tag,
                      env.packet->which_payload_variant);
}

} // namespace

void setUp(void)
{
    pipelineHarnessSetUp();
    setMqttUplinkAllSeenForTest(false);
    configureMqtt("mqtt.example.local", true);
}

void tearDown(void)
{
    setMqttUplinkAllSeenForTest(false);
    pipelineHarnessTearDown();
}

void test_disabled_by_default_drops_duplicate(void)
{
    const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, 0x10531001, 3, 3, 0x11, 6.0f, -75);
    meshtastic_MeshPacket second = makeRelayedCopy(first);
    second.relay_node = 0x22;
    second.rx_snr = -4.5f;
    second.rx_rssi = -105;

    runPipelineIngress(first);
    runPipelineIngress(second);

    TEST_ASSERT_EQUAL_INT(1, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x10531001, 0x11, 6.0f, -75, 3, true);
}

void test_enabled_custom_broker_uplinks_duplicate_with_link_metrics(void)
{
    setMqttUplinkAllSeenForTest(true);
    const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, 0x10531002, 3, 3, 0x11, 7.5f, -70);
    meshtastic_MeshPacket second = makeRelayedCopy(first);
    second.relay_node = 0x33;
    second.rx_snr = -8.25f;
    second.rx_rssi = -112;

    runPipelineIngress(first);
    runPipelineIngress(second);

    TEST_ASSERT_EQUAL_INT(2, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x10531002, 0x11, 7.5f, -70, 3, true);
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x10531002, 0x33, -8.25f, -112, 2, true);
}

void test_enabled_default_broker_blocks_duplicates(void)
{
    setMqttUplinkAllSeenForTest(true);
    const char *const defaultAddresses[] = {
        "",
        "mqtt.meshtastic.org",
        "MQTT.MESHTASTIC.ORG:1883",
        "mqtt.meshtastic.org.",
    };

    for (size_t i = 0; i < sizeof(defaultAddresses) / sizeof(defaultAddresses[0]); i++) {
        configureMqtt(defaultAddresses[i], true);
        TEST_ASSERT_TRUE(uplinkMqtt->isUsingDefaultServer());

        const PacketId id = 0x10531010 + static_cast<PacketId>(i);
        const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, id, 3, 3, 0x11, 4.0f, -85);
        meshtastic_MeshPacket second = makeRelayedCopy(first);
        second.relay_node = 0x44;

        runPipelineIngress(first);
        runPipelineIngress(second);

        TEST_ASSERT_EQUAL_INT(1, uplinkMqtt->queueSize());
        uplinkMqtt->clearQueue();
    }
}

void test_enabled_uplinks_own_overheard_rebroadcast_in_history(void)
{
    setMqttUplinkAllSeenForTest(true);
    pipelineRouting->deliverAcks = true;

    const meshtastic_MeshPacket ours = makeChannelTextPacket(LOCAL_NODE, NODENUM_BROADCAST, 0x10531020, 3, 3, 0x0A, 0.0f, 0);
    pipelineRouter->remember(&ours);
    pipelineRouter->addPending(ours, UINT32_MAX);

    meshtastic_MeshPacket overheard = makeRelayedCopy(ours);
    overheard.relay_node = 0x55;
    overheard.rx_snr = 3.25f;
    overheard.rx_rssi = -92;

    runPipelineIngress(overheard);

    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
    TEST_ASSERT_EQUAL_UINT32(1, pipelineRouting->ackCalls);
    TEST_ASSERT_EQUAL(1, drainPhoneQueue()); // implicit ACK only
    TEST_ASSERT_EQUAL_INT(1, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x10531020, 0x55, 3.25f, -92, 2, true);
}

void test_enabled_uplinks_own_packet_expired_from_history(void)
{
    setMqttUplinkAllSeenForTest(true);

    // Not in PacketHistory, so it passes shouldFilterReceived() and hits the isFromUs(p) drop.
    const meshtastic_MeshPacket overheard =
        makeChannelTextPacket(LOCAL_NODE, NODENUM_BROADCAST, 0x10531030, 2, 3, 0x66, -2.5f, -98);

    runPipelineIngress(overheard);

    TEST_ASSERT_EQUAL_UINT32(0, pipelineModule->calls);
    TEST_ASSERT_EQUAL(0, drainPhoneQueue());
    TEST_ASSERT_EQUAL_INT(1, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x10531030, 0x66, -2.5f, -98, 2, true);
}

static meshtastic_MeshPacket makePkiPacketOkToMqtt(const RelayIdentity &from, const RelayIdentity &to, PacketId id)
{
    meshtastic_Data d = meshtastic_Data_init_zero;
    d.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    d.has_bitfield = true;
    d.bitfield = BITFIELD_OK_TO_MQTT_MASK;
    d.payload.size = SMALL_PAYLOAD;
    for (size_t i = 0; i < SMALL_PAYLOAD; i++)
        d.payload.bytes[i] = static_cast<uint8_t>(0xA0 + i);
    uint8_t plain[MAX_LORA_PAYLOAD_LEN + 1];
    const size_t plainSize = pb_encode_to_bytes(plain, sizeof(plain), &meshtastic_Data_msg, &d);
    TEST_ASSERT_GREATER_THAN(0, plainSize);

    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from.num;
    p.to = to.num;
    p.id = id;
    p.channel = 0;
    p.hop_limit = 2;
    p.hop_start = 3;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;

    meshtastic_NodeInfoLite_public_key_t toKey = {32, {0}};
    memcpy(toKey.bytes, to.pub, 32);
    uint8_t savedPriv[32];
    memcpy(savedPriv, crypto->private_key, sizeof(savedPriv));
    useDHKey(from.priv);
    TEST_ASSERT_TRUE(crypto->encryptCurve25519(p.to, p.from, toKey, p.id, plainSize, plain, p.encrypted.bytes));
    p.encrypted.size = plainSize + MESHTASTIC_PKC_OVERHEAD;
    crypto->setDHPrivateKey(savedPriv);
    return p;
}

void test_enabled_skips_duplicate_pki_dm_to_us(void)
{
    setMqttUplinkAllSeenForTest(true);
    const RelayIdentity us = installOurIdentity();
    const RelayIdentity peer = makeIdentity(REMOTE_NODE);
    mockNodeDB->addNode(REMOTE_NODE);
    mockNodeDB->setPublicKey(REMOTE_NODE, peer.pub);

    const meshtastic_MeshPacket first = makePkiPacketOkToMqtt(peer, us, 0x10531040);
    const meshtastic_MeshPacket second = makeRelayedCopy(first);

    useDHKey(us.priv);
    runPipelineIngress(first);
    runPipelineIngress(second);

    TEST_ASSERT_EQUAL_INT(1, uplinkMqtt->queueSize());
    popAndVerifyEnvelope("PKI", 0x10531040, 0, 0.0f, 0, 2, true);
}

void test_enabled_skips_duplicate_opaque_pki_dm(void)
{
    setMqttUplinkAllSeenForTest(true);
    const RelayIdentity sender = makeIdentity(ADMIN_NODE);
    const RelayIdentity recipient = makeIdentity(TARGET_NODE);

    const meshtastic_MeshPacket first = makePkiUnicastBetween(sender, recipient, meshtastic_PortNum_TEXT_MESSAGE_APP, 0x10531050);
    const meshtastic_MeshPacket second = makeRelayedCopy(first);

    runPipelineIngress(first);
    runPipelineIngress(second);

    TEST_ASSERT_EQUAL_INT(1, uplinkMqtt->queueSize());
    popAndVerifyEnvelope("PKI", 0x10531050, 0, 0.0f, 0, 2, true);
}

void test_enabled_skips_via_mqtt_duplicate(void)
{
    setMqttUplinkAllSeenForTest(true);
    const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, 0x10531060, 3, 3, 0x11, 5.0f, -77);
    meshtastic_MeshPacket second = makeRelayedCopy(first);
    second.via_mqtt = true;
    second.relay_node = 0x77;

    runPipelineIngress(first);
    runPipelineIngress(second);

    TEST_ASSERT_EQUAL_INT(1, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x10531060, 0x11, 5.0f, -77, 3, true);
}

void test_enabled_respects_post_decode_filters_on_duplicate(void)
{
    setMqttUplinkAllSeenForTest(true);
    moduleConfig.has_neighbor_info = true;
    moduleConfig.neighbor_info.enabled = false;

    meshtastic_MeshPacket p = makeDecoded(REMOTE_NODE, NODENUM_BROADCAST, meshtastic_PortNum_NEIGHBORINFO_APP, SMALL_PAYLOAD);
    p.id = 0x10531070;
    p.hop_limit = 3;
    p.hop_start = 3;
    p.relay_node = 0x11;
    p.decoded.has_bitfield = true;
    p.decoded.bitfield = BITFIELD_OK_TO_MQTT_MASK;
    p.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    const meshtastic_MeshPacket first = channelEncode(p);
    const meshtastic_MeshPacket second = makeRelayedCopy(first);

    runPipelineIngress(first);
    runPipelineIngress(second);

    TEST_ASSERT_EQUAL_INT(0, uplinkMqtt->queueSize());
}

void test_enabled_upgraded_duplicate_uplinks_encrypted_copy(void)
{
    setMqttUplinkAllSeenForTest(true);
    const PacketId id = 0x10531080;

    // First arrival has hop_limit=1, queued on TX so a later copy with hop_limit=2 triggers
    // perhapsHandleUpgradedPacket() -> reprocessPacket(), decoding p in place.
    const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, id, 1, 3, 0x11, 2.0f, -95);
    runPipelineIngress(first);

    pipelineRadio->holdInTxQueue(REMOTE_NODE, id);
    const meshtastic_MeshPacket upgraded = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, id, 2, 3, 0x88, 9.5f, -64);
    runPipelineIngress(upgraded);

    TEST_ASSERT_EQUAL_INT(2, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), id, 0x11, 2.0f, -95, 1, true);
    popAndVerifyEnvelope(channels.getGlobalId(0), id, 0x88, 9.5f, -64, 2, true);
}

void test_enabled_plaintext_mode_uplinks_decoded_duplicate(void)
{
    setMqttUplinkAllSeenForTest(true);
    configureMqtt("mqtt.example.local", false);

    const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, 0x10531090, 3, 3, 0x11, 4.5f, -82);
    meshtastic_MeshPacket second = makeRelayedCopy(first);
    second.relay_node = 0x99;
    second.rx_snr = -1.5f;
    second.rx_rssi = -101;

    runPipelineIngress(first);
    runPipelineIngress(second);

    TEST_ASSERT_EQUAL_INT(2, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x10531090, 0x11, 4.5f, -82, 3, false);
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x10531090, 0x99, -1.5f, -101, 2, false);
}

static int32_t livePacketPoolBytes()
{
    memaudit::Tag rows[memaudit::kMaxTags];
    const size_t count = memaudit::snapshot(rows, memaudit::kMaxTags);
    for (size_t i = 0; i < count; i++) {
        if (rows[i].tag && strcmp(rows[i].tag, "pktpool(live)") == 0)
            return rows[i].bytes;
    }
    return 0;
}

void test_enabled_does_not_leak_packet_pool(void)
{
    setMqttUplinkAllSeenForTest(true);
    const int32_t before = livePacketPoolBytes();

    const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, 0x105310A0, 3, 3, 0x11, 5.0f, -79);
    const meshtastic_MeshPacket second = makeRelayedCopy(first);
    runPipelineIngress(first);
    runPipelineIngress(second);
    uplinkMqtt->clearQueue();
    drainPhoneQueue();

    TEST_ASSERT_EQUAL_INT32(before, livePacketPoolBytes());
}

void test_enabled_address_change_to_default_without_restart_blocks_duplicates(void)
{
    setMqttUplinkAllSeenForTest(true);
    TEST_ASSERT_FALSE(uplinkMqtt->isUsingDefaultServer());

    // Mutate address to the default broker without reconstructing MQTT.
    strncpy(moduleConfig.mqtt.address, "mqtt.meshtastic.org", sizeof(moduleConfig.mqtt.address) - 1);
    TEST_ASSERT_TRUE(uplinkMqtt->isUsingDefaultServer());

    const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, 0x105310B0, 3, 3, 0x11, 5.0f, -79);
    meshtastic_MeshPacket second = makeRelayedCopy(first);
    second.relay_node = 0x22;

    runPipelineIngress(first);
    runPipelineIngress(second);

    TEST_ASSERT_EQUAL_INT(1, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), 0x105310B0, 0x11, 5.0f, -79, 3, true);
}

class CacheRaceRouter : public ReliableRouter
{
  public:
    bool injectViaMqttOverwrite = false;
    meshtastic_MeshPacket viaMqttPacket = meshtastic_MeshPacket_init_zero;

  protected:
    bool shouldFilterReceived(const meshtastic_MeshPacket *p) override
    {
        const bool filtered = ReliableRouter::shouldFilterReceived(p);
        if (filtered && injectViaMqttOverwrite) {
            injectViaMqttOverwrite = false;
            TEST_ASSERT_EQUAL(RoutingAuthVerdict::ACCEPT, passesRoutingAuthGate(&viaMqttPacket));
        }
        return filtered;
    }
};

void test_enabled_upgraded_duplicate_ignores_via_mqtt_cache_overwrite(void)
{
    setMqttUplinkAllSeenForTest(true);
    const PacketId id = 0x105310C0;

    CacheRaceRouter raceRouter;
    auto raceRadioOwner = std::make_unique<AuthPipelineRadio>();
    AuthPipelineRadio *raceRadio = raceRadioOwner.get();
    raceRouter.addInterface(std::move(raceRadioOwner));

    Router *savedRouter = router;
    router = &raceRouter;

    auto sendToRaceRouter = [&raceRouter](const meshtastic_MeshPacket &pkt) {
        meshtastic_MeshPacket *copy = packetPool.allocCopy(pkt);
        TEST_ASSERT_NOT_NULL(copy);
        raceRouter.enqueueReceivedMessage(copy);
        raceRouter.runOnce();
    };

    const meshtastic_MeshPacket first = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, id, 1, 3, 0x11, 2.0f, -95);
    sendToRaceRouter(first);

    raceRadio->holdInTxQueue(REMOTE_NODE, id);
    raceRouter.injectViaMqttOverwrite = true;
    raceRouter.viaMqttPacket = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, id, 2, 3, 0xCC, 1.0f, -88);
    raceRouter.viaMqttPacket.via_mqtt = true;

    const meshtastic_MeshPacket upgraded = makeChannelTextPacket(REMOTE_NODE, NODENUM_BROADCAST, id, 2, 3, 0x88, 9.5f, -64);
    sendToRaceRouter(upgraded);

    router = savedRouter;

    TEST_ASSERT_EQUAL_INT(2, uplinkMqtt->queueSize());
    popAndVerifyEnvelope(channels.getGlobalId(0), id, 0x11, 2.0f, -95, 1, true);
    popAndVerifyEnvelope(channels.getGlobalId(0), id, 0x88, 9.5f, -64, 2, true);
}

void setup()
{
    pipelineHarnessCreate();
    UNITY_BEGIN();
    RUN_TEST(test_disabled_by_default_drops_duplicate);
    RUN_TEST(test_enabled_custom_broker_uplinks_duplicate_with_link_metrics);
    RUN_TEST(test_enabled_default_broker_blocks_duplicates);
    RUN_TEST(test_enabled_uplinks_own_overheard_rebroadcast_in_history);
    RUN_TEST(test_enabled_uplinks_own_packet_expired_from_history);
    RUN_TEST(test_enabled_skips_duplicate_pki_dm_to_us);
    RUN_TEST(test_enabled_skips_duplicate_opaque_pki_dm);
    RUN_TEST(test_enabled_skips_via_mqtt_duplicate);
    RUN_TEST(test_enabled_respects_post_decode_filters_on_duplicate);
    RUN_TEST(test_enabled_upgraded_duplicate_uplinks_encrypted_copy);
    RUN_TEST(test_enabled_plaintext_mode_uplinks_decoded_duplicate);
    RUN_TEST(test_enabled_does_not_leak_packet_pool);
    RUN_TEST(test_enabled_address_change_to_default_without_restart_blocks_duplicates);
    RUN_TEST(test_enabled_upgraded_duplicate_ignores_via_mqtt_cache_overwrite);
    const int result = UNITY_END();
    pipelineHarnessDestroy();
    exit(result);
}

void loop() {}

#else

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
