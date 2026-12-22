// The "heard on the current LoRa config" mark - src/mesh/NodeDB.cpp and src/mesh/TypeConversions.cpp.
// Each node stores the slot it was last heard on; NodeInfo.heard_on_current_lora is that matching the
// slot the radio is committed to. The regression guarded is a client rolling through presets to scan
// for traffic: nothing may be swept on the way out, and returning to a slot must mark its nodes again.
#include "MeshTypes.h" // BEFORE TestUtil.h - provides WARM_NODE_COUNT / MAX_NUM_NODES via mesh-pb-constants.h
#include "TestUtil.h"
#include <unity.h>

#if defined(ARCH_PORTDUINO)
#define NDB_TEST_ENTRY extern "C"
#else
#define NDB_TEST_ENTRY
#endif

#include "mesh/Channels.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioPathService.h"
#include "mesh/Router.h"
#include "mesh/TypeConversions.h"
#include <cstring>

// Name and global scope both fixed by the `friend class NodeDBTestShim` declaration in NodeDB.h.
class NodeDBTestShim : public NodeDB
{
  public:
    void clearHot()
    {
        meshNodes->clear();
        numMeshNodes = 0;
    }

    // A node admitted without ever being heard over RF - an all-zero bitfield, as a pre-feature
    // record loaded from disk has.
    void push(NodeNum num)
    {
        meshtastic_NodeInfoLite n = meshtastic_NodeInfoLite_init_zero;
        n.num = num;
        n.last_heard = 1000;
        meshNodes->push_back(n);
        numMeshNodes = meshNodes->size();
    }
};

namespace
{

NodeDBTestShim *db = nullptr;
meshtastic_Config_LoRaConfig savedLora;

// Every field the snapshot reads is non-default, so changing one is a real change, not a zero swap.
meshtastic_Config_LoRaConfig baselineLora()
{
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    lora.use_preset = true;
    lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    lora.bandwidth = 250;
    lora.spread_factor = 11;
    lora.coding_rate = 5;
    lora.override_frequency = 869.525f;
    lora.channel_num = 7;
    return lora;
}

uint16_t fp(const meshtastic_Config_LoRaConfig &lora, const char *name)
{
    return loraSlotSnapshotFrom(lora, name).fingerprint();
}

// What a client actually sees: derived at conversion time from the slot the radio is committed to.
bool heard(NodeNum num)
{
    return TypeConversions::ConvertToNodeInfo(db->getMeshNode(num), nullptr, nullptr).heard_on_current_lora;
}

// A decoded packet as updateFrom() sees it coming off the RX pipeline.
meshtastic_MeshPacket rxPacket(NodeNum from)
{
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = from;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.has_rx_time = true;
    mp.rx_time = 1000;
    mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    return mp;
}

// Move the radio the way a client's set_config(lora) does, committing to the new slot.
void commitPreset(meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    config.lora.modem_preset = preset;
    db->refreshCommittedLoraSlot();
}

void commitHome()
{
    config.lora = savedLora;
    db->refreshCommittedLoraSlot();
}

} // namespace

void setUp(void)
{
    db->clearHot();
    db->clearRfEvidence();
    radioPathService.reset();
    config.lora = savedLora;
    db->refreshCommittedLoraSlot();
}

void tearDown(void) {}

// ---------- the fingerprint: what counts as a different slot ---------------------------------

static void test_fingerprint_identicalConfigMatches(void)
{
    const meshtastic_Config_LoRaConfig lora = baselineLora();
    TEST_ASSERT_EQUAL_UINT16(fp(lora, "LongFast"), fp(lora, "LongFast"));
}

static void test_fingerprint_regionIsASlotChange(void)
{
    meshtastic_Config_LoRaConfig other = baselineLora();
    other.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(baselineLora(), "LongFast"), fp(other, "LongFast"));
}

static void test_fingerprint_presetIsASlotChange(void)
{
    meshtastic_Config_LoRaConfig other = baselineLora();
    other.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST;
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(baselineLora(), "LongFast"), fp(other, "LongFast"));
}

static void test_fingerprint_channelNumChangesSlot(void)
{
    meshtastic_Config_LoRaConfig other = baselineLora();
    other.channel_num = 8;
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(baselineLora(), "LongFast"), fp(other, "LongFast"));
}

static void test_fingerprint_overrideFrequencyIsASlotChange(void)
{
    meshtastic_Config_LoRaConfig other = baselineLora();
    other.override_frequency = 869.4f;
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(baselineLora(), "LongFast"), fp(other, "LongFast"));
}

// Slot is the hash of the primary channel name, so a rename or a scanned QR moves the radio.
static void test_fingerprint_primaryChannelRenameIsASlotChange(void)
{
    const meshtastic_Config_LoRaConfig lora = baselineLora();
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(lora, "LongFast"), fp(lora, "MyMesh"));
}

static void test_fingerprint_usePresetToggleIsASlotChange(void)
{
    meshtastic_Config_LoRaConfig other = baselineLora();
    other.use_preset = false;
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(baselineLora(), "LongFast"), fp(other, "LongFast"));
}

// The dormant half of the preset/custom pair moves nothing on air; editing it must not read as a move.
static void test_fingerprint_dormantModemFieldsIgnoredWhenUsingPreset(void)
{
    meshtastic_Config_LoRaConfig other = baselineLora(); // use_preset = true
    other.bandwidth = 125;
    other.spread_factor = 7;
    other.coding_rate = 8;
    TEST_ASSERT_EQUAL_UINT16(fp(baselineLora(), "LongFast"), fp(other, "LongFast"));
}

static void test_fingerprint_dormantPresetIgnoredWhenNotUsingPreset(void)
{
    meshtastic_Config_LoRaConfig base = baselineLora();
    base.use_preset = false;
    meshtastic_Config_LoRaConfig other = base;
    other.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST;
    TEST_ASSERT_EQUAL_UINT16(fp(base, "LongFast"), fp(other, "LongFast"));
}

static void test_fingerprint_customModemFieldsCountWhenNotUsingPreset(void)
{
    meshtastic_Config_LoRaConfig base = baselineLora();
    base.use_preset = false;
    meshtastic_Config_LoRaConfig bw = base, sf = base, cr = base;
    bw.bandwidth = 125;
    sf.spread_factor = 7;
    cr.coding_rate = 8;
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(base, "LongFast"), fp(bw, "LongFast"));
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(base, "LongFast"), fp(sf, "LongFast"));
    TEST_ASSERT_NOT_EQUAL_UINT16(fp(base, "LongFast"), fp(cr, "LongFast"));
}

// ---------- storing the slot on a hear -------------------------------------------------------

static void test_hear_rfHearMarksNodeOnCurrentSlot(void)
{
    db->updateFrom(rxPacket(0x4444));
    TEST_ASSERT_TRUE(heard(0x4444));
}

// noteRfHear() runs for every RF packet, including ones for other nodes: admitting their senders would
// bypass updateFrom()'s full-database admission throttle.
static void test_hear_overheardPacketAdmitsNoNode(void)
{
    meshtastic_MeshPacket mp = rxPacket(0x5555);
    mp.to = 0x6666;
    db->noteRfHear(mp);
    TEST_ASSERT_NULL(db->getMeshNode(0x5555));
}

// A gateway rebroadcast is TRANSPORT_LORA + via_mqtt: we heard the gateway, not the node.
static void test_hear_mqttRelayDoesNotMark(void)
{
    meshtastic_MeshPacket mp = rxPacket(0x5555);
    mp.via_mqtt = true;
    db->updateFrom(mp);
    TEST_ASSERT_NOT_NULL(db->getMeshNode(0x5555)); // admitted...
    TEST_ASSERT_FALSE(heard(0x5555));              // ...but not as an RF hear on this slot
}

static void test_hear_mqttTransportDoesNotMark(void)
{
    meshtastic_MeshPacket mp = rxPacket(0x6666);
    mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    db->updateFrom(mp);
    TEST_ASSERT_NOT_NULL(db->getMeshNode(0x6666));
    TEST_ASSERT_FALSE(heard(0x6666));
}

// The mark is about the radio, not the clock: an RF hear counts before the clock is trusted.
static void test_hear_countsWithUntrustedClock(void)
{
    meshtastic_MeshPacket mp = rxPacket(0x7777);
    mp.has_rx_time = false;
    db->updateFrom(mp);
    TEST_ASSERT_TRUE(heard(0x7777));
}

// A pre-feature record has an all-zero bitfield. Without the has-RF-hear bit gating it, stored slot 0
// would collide with whatever the radio happens to be on and mark every legacy node heard.
static void test_hear_legacyRecordReadsUnheard(void)
{
    db->push(0xAAAA);
    TEST_ASSERT_FALSE(heard(0xAAAA));
}

// ---------- the scan: rolling through presets and back ---------------------------------------

// The regression this design exists for. A client scanning A->B->C->A must leave A's marks intact:
// the hops sweep nothing, and coming home makes the stored slots match again on their own.
static void test_scan_roundTripRestoresTheMark(void)
{
    db->updateFrom(rxPacket(0x1111)); // heard on A
    TEST_ASSERT_TRUE(heard(0x1111));

    commitPreset(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST); // hop to B
    TEST_ASSERT_FALSE(heard(0x1111));                                  // unreachable while parked on B

    commitPreset(meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST); // hop to C
    TEST_ASSERT_FALSE(heard(0x1111));

    commitHome();
    TEST_ASSERT_TRUE(heard(0x1111));
}

// The other direction: a node heard only while parked on B must not read as reachable back on A.
static void test_scan_nodeHeardOnOtherSlotStaysUnheardAtHome(void)
{
    commitPreset(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    db->updateFrom(rxPacket(0x2222)); // a foreign node, heard on B
    TEST_ASSERT_TRUE(heard(0x2222));

    commitHome();
    TEST_ASSERT_FALSE(heard(0x2222));
}

// Re-reading the committed slot is not a sweep: it must never touch a node's stored bitfield, which
// is what keeps a scan off the flash and makes the round trip above possible at all.
static void test_scan_refreshWritesNoNode(void)
{
    db->updateFrom(rxPacket(0x3333));
    const uint32_t before = db->getMeshNode(0x3333)->bitfield;

    commitPreset(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);

    TEST_ASSERT_EQUAL_UINT32(before, db->getMeshNode(0x3333)->bitfield);
}

static void configureEvidenceFixture()
{
    memset(&channelFile, 0, sizeof(channelFile));
    config.lora = meshtastic_Config_LoRaConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    channelFile.channels_count = 2;
    for (uint8_t i = 0; i < 2; i++) {
        meshtastic_Channel &ch = channelFile.channels[i];
        ch = meshtastic_Channel_init_zero;
        ch.index = i;
        ch.has_settings = true;
        ch.role = i == 0 ? meshtastic_Channel_Role_PRIMARY : meshtastic_Channel_Role_SECONDARY;
        if (i == 0) {
            ch.settings.psk.size = 1;
            ch.settings.psk.bytes[0] = 1;
        } else {
            strncpy(ch.settings.name, "Second", sizeof(ch.settings.name) - 1);
        }
    }
    channels.onConfigChanged();
    db->refreshCommittedLoraSlot();

    RadioPath paths[2];
    paths[0] = RadioPath{};
    paths[0].preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    paths[0].usePreset = true;
    paths[0].region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    paths[0].slot = 1;
    paths[0].frequencyMHz = 869.525f;
    paths[0].spreadFactor = 11;
    paths[0].codingRate = 5;
    paths[0].bandwidthKHz = 250.0f;
    paths[0].preambleLength = 16;
    paths[1] = paths[0];
    paths[1].preset = meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST;
    paths[1].slot = 2;
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 2));
    uint8_t masks[MAX_NUM_CHANNELS] = {};
    masks[0] = 0x03; // channel 0 is a member of both paths
    masks[1] = 0x01; // channel 1 belongs to the home path only
    channels.applyPathTable(paths, 2, masks, radioPathService.channelRevision());
}

static RxContext authenticatedRx(const PathRef &path)
{
    RxContext rx;
    rx.path = path;
    rx.radio = 0;
    rx.detector = 0;
    rx.flags = RX_CONTEXT_VALID | RX_CONTEXT_AUTHENTICATED;
    return rx;
}

static void test_hear_capturedFrameDeliveredAfterCommitDoesNotStampLiveSlot(void)
{
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    // Whole feature off never produces an RxContext: updateFrom(rx=nullptr) stamps the live slot.
    meshtastic_MeshPacket mp = rxPacket(0x4444);
    db->updateFrom(mp, nullptr);
    TEST_ASSERT_TRUE(heard(0x4444));
    commitPreset(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    TEST_ASSERT_FALSE(heard(0x4444));
    db->updateFrom(mp, nullptr);
    TEST_ASSERT_TRUE_MESSAGE(heard(0x4444), "no captured context must stamp the currently committed slot");
#else
    configureEvidenceFixture();
    const PathRef home = radioPathService.refFor(0);
    const RxContext rx = authenticatedRx(home);
    meshtastic_MeshPacket mp = rxPacket(0x4444);
    mp.channel = 0;
    db->updateFrom(mp, &rx);
    TEST_ASSERT_TRUE(heard(0x4444));
    TEST_ASSERT_EQUAL_UINT8(0, db->getLastHeardPath(0x4444));
    TEST_ASSERT_EQUAL_UINT8(0, db->getLastHeardChannel(0x4444));

    commitPreset(meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    RadioPath paths[MAX_RADIO_PATHS];
    PathRef refs[MAX_RADIO_PATHS];
    const uint8_t pathCount = radioPathService.copyPublishedPaths(paths, refs, MAX_RADIO_PATHS);
    TEST_ASSERT_TRUE(radioPathService.publish(paths, pathCount));
    TEST_ASSERT_FALSE(heard(0x4444));

    db->updateFrom(mp, &rx); // stale captured frame delivered after the commit
    TEST_ASSERT_FALSE_MESSAGE(heard(0x4444), "a stale capture must not stamp the live slot");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, db->getLastHeardPath(0x4444), "old identity is retained rather than rewritten");
#endif
}

static void test_hear_unknownPhysicalCaptureSuppressesAttribution(void)
{
    meshtastic_MeshPacket mp = rxPacket(0x8888);
    RxContext rx;
    rx.radio = 0;
    rx.detector = 0;
    rx.flags = RX_CONTEXT_PHYSICAL;
    db->updateFrom(mp, &rx);
    TEST_ASSERT_NOT_NULL(db->getMeshNode(0x8888));
    TEST_ASSERT_FALSE_MESSAGE(heard(0x8888), "an unknown physical capture must not stamp the committed slot");
    TEST_ASSERT_NULL(db->getRfEvidence(0x8888));
    uint8_t pathId = 0xff, channel = 0xff;
    TEST_ASSERT_FALSE(db->getLastHeardPair(0x8888, pathId, channel));
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
static void test_hear_authenticatedNonNodeInfoUpdatesLastChannel(void)
{
    configureEvidenceFixture();
    const PathRef home = radioPathService.refFor(0);
    const RxContext rx = authenticatedRx(home);
    meshtastic_MeshPacket mp = rxPacket(0x5555);
    mp.channel = 1;
    db->updateFrom(mp, &rx);
    TEST_ASSERT_EQUAL_UINT8(1, db->getLastHeardChannel(0x5555));
    TEST_ASSERT_EQUAL_UINT8(0, db->getLastHeardPath(0x5555));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, db->getMeshNode(0x5555)->channel,
                                    "volatile last channel must not rewrite persisted node state");
    TEST_ASSERT_EQUAL_UINT8(0x01, db->getHeardPathMask(0x5555));

    mp.channel = 0;
    db->updateFrom(mp, &rx);
    TEST_ASSERT_EQUAL_UINT8(0, db->getLastHeardChannel(0x5555));
    TEST_ASSERT_EQUAL_UINT8(0, db->getMeshNode(0x5555)->channel);
}
#endif

static void test_hear_unauthenticatedAndMqttFramesKeepNoRfEvidence(void)
{
    configureEvidenceFixture();
    const PathRef home = radioPathService.refFor(0);
    RxContext rx = authenticatedRx(home);
    rx.flags = RX_CONTEXT_VALID; // captured identity without authentication
    meshtastic_MeshPacket mp = rxPacket(0x6666);
    mp.channel = 0;
    db->updateFrom(mp, &rx);
    TEST_ASSERT_NULL(db->getRfEvidence(0x6666));
    TEST_ASSERT_FALSE(heard(0x6666));

    rx.flags |= RX_CONTEXT_AUTHENTICATED;
    mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_MQTT;
    db->updateFrom(mp, &rx);
    TEST_ASSERT_NULL(db->getRfEvidence(0x6666));

    mp.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    mp.via_mqtt = true;
    db->updateFrom(mp, &rx);
    TEST_ASSERT_NULL(db->getRfEvidence(0x6666));
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
static void test_hear_duplicateArrivalsAccumulateMaskAndLastPair(void)
{
    configureEvidenceFixture();
    const PathRef home = radioPathService.refFor(0);
    const PathRef target = radioPathService.refFor(1);
    db->noteRfEvidence(0x7777, home, 1, false);
    db->noteRfEvidence(0x7777, target, 0, true);
    TEST_ASSERT_EQUAL_UINT8(0x03, db->getHeardPathMask(0x7777));
    TEST_ASSERT_EQUAL_UINT8(0x02, db->getDirectPathMask(0x7777));
    uint8_t pathId = 0xff, channel = 0xff;
    TEST_ASSERT_TRUE(db->getLastHeardPair(0x7777, pathId, channel));
    TEST_ASSERT_EQUAL_UINT8(1, pathId);
    TEST_ASSERT_EQUAL_UINT8(0, channel);

    db->noteRfEvidence(0x7777, home, 1, false);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0x03, db->getHeardPathMask(0x7777), "a duplicate arrival keeps the accumulated mask");
    TEST_ASSERT_TRUE(db->getLastHeardPair(0x7777, pathId, channel));
    TEST_ASSERT_EQUAL_UINT8(0, pathId);
    TEST_ASSERT_EQUAL_UINT8(1, channel);
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
static void test_pathEvidence_failurePrecedenceStaleRefsAndPerPathExpiry(void)
{
    configureEvidenceFixture();
    const PathRef staleHome = radioPathService.refFor(0);
    const uint8_t num = 0x9999;

    radioPathService.reset();
    configureEvidenceFixture();
    const PathRef home = radioPathService.refFor(0);
    const PathRef target = radioPathService.refFor(1);

    db->notePathFailure(num, staleHome, 9000);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, db->getFailedPathMask(num), "stale failure reference must not create evidence");
    db->notePathAck(num, staleHome);
    TEST_ASSERT_FALSE(db->isPathProven(num, staleHome));

    db->notePathAck(num, home);
    TEST_ASSERT_TRUE(db->isPathProven(num, home));
    db->notePathFailure(num, home, 2000);
    TEST_ASSERT_FALSE_MESSAGE(db->isPathProven(num, home), "failure overrides an older ACK proof");
    TEST_ASSERT_EQUAL_UINT8(0x01, db->getFailedPathMask(num));

    db->notePathFailure(num, target, 3000);
    TEST_ASSERT_TRUE(db->isPathSuppressed(num, home, 1500));
    TEST_ASSERT_TRUE(db->isPathSuppressed(num, target, 1500));
    TEST_ASSERT_FALSE_MESSAGE(db->isPathSuppressed(num, home, 2500), "home deadline expiry is independent of target");
    TEST_ASSERT_TRUE(db->isPathSuppressed(num, target, 2500));
    TEST_ASSERT_FALSE(db->isPathSuppressed(num, target, 3500));

    db->notePathAck(num, target);
    TEST_ASSERT_TRUE(db->isPathProven(num, target));
    TEST_ASSERT_FALSE(db->isPathSuppressed(num, target, 2500));
    TEST_ASSERT_EQUAL_UINT8(0x00, db->getFailedPathMask(num) & 0x02);
}
#endif

static void test_singlePath_channelSelectionUsesNodeInfoChannel(void)
{
    configureEvidenceFixture();
    RadioPath paths[MAX_RADIO_PATHS];
    PathRef refs[MAX_RADIO_PATHS];
    radioPathService.copyPublishedPaths(paths, refs, MAX_RADIO_PATHS);
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 1));
    TEST_ASSERT_TRUE(radioPathService.singlePath());
    const PathRef home = radioPathService.refFor(0);

    db->push(0x5566);
    meshtastic_NodeInfoLite *node = db->getMeshNode(0x5566);
    TEST_ASSERT_NOT_NULL(node);
    node->channel = 1;
    db->noteRfEvidence(0x5566, home, 0, false);
    const NodeNum saved = myNodeInfo.my_node_num;
    myNodeInfo.my_node_num = 0xAAAA0001;
    meshtastic_MeshPacket p = rxPacket(0xAAAA0001);
    p.to = 0x5566;
    p.channel = 0;
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, getEffectiveChannelIndex(&p),
                                    "single path must use the cached NodeInfo channel, not RF evidence");
#else
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, radioPathService.channelForPacket(p),
                                    "single path must use the cached NodeInfo channel, not RF evidence");
#endif
    myNodeInfo.my_node_num = saved;
}

static void test_singlePath_slotStampIsLegacyWithoutRxContext(void)
{
    configureEvidenceFixture();
    RadioPath paths[MAX_RADIO_PATHS];
    PathRef refs[MAX_RADIO_PATHS];
    radioPathService.copyPublishedPaths(paths, refs, MAX_RADIO_PATHS);
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 1));
    db->clearRfEvidence();
    db->clearHot();

    meshtastic_MeshPacket mp = rxPacket(0x6677);
    db->updateFrom(mp, nullptr);
    TEST_ASSERT_TRUE(heard(0x6677));
    TEST_ASSERT_NULL_MESSAGE(db->getRfEvidence(0x6677), "single path must keep legacy slot stamping without path evidence");
    TEST_ASSERT_EQUAL_UINT8(RADIO_PATH_INVALID_ID, db->getLastHeardPath(0x6677));
}

NDB_TEST_ENTRY void setup()
{
    initializeTestEnvironment();
    db = new NodeDBTestShim();
    nodeDB = db;
    savedLora = config.lora;

    UNITY_BEGIN();
    RUN_TEST(test_fingerprint_identicalConfigMatches);
    RUN_TEST(test_fingerprint_regionIsASlotChange);
    RUN_TEST(test_fingerprint_presetIsASlotChange);
    RUN_TEST(test_fingerprint_channelNumChangesSlot);
    RUN_TEST(test_fingerprint_overrideFrequencyIsASlotChange);
    RUN_TEST(test_fingerprint_primaryChannelRenameIsASlotChange);
    RUN_TEST(test_fingerprint_usePresetToggleIsASlotChange);
    RUN_TEST(test_fingerprint_dormantModemFieldsIgnoredWhenUsingPreset);
    RUN_TEST(test_fingerprint_dormantPresetIgnoredWhenNotUsingPreset);
    RUN_TEST(test_fingerprint_customModemFieldsCountWhenNotUsingPreset);
    RUN_TEST(test_hear_rfHearMarksNodeOnCurrentSlot);
    RUN_TEST(test_hear_overheardPacketAdmitsNoNode);
    RUN_TEST(test_hear_mqttRelayDoesNotMark);
    RUN_TEST(test_hear_mqttTransportDoesNotMark);
    RUN_TEST(test_hear_countsWithUntrustedClock);
    RUN_TEST(test_hear_legacyRecordReadsUnheard);
    RUN_TEST(test_scan_roundTripRestoresTheMark);
    RUN_TEST(test_scan_nodeHeardOnOtherSlotStaysUnheardAtHome);
    RUN_TEST(test_scan_refreshWritesNoNode);
    RUN_TEST(test_hear_capturedFrameDeliveredAfterCommitDoesNotStampLiveSlot);
    RUN_TEST(test_hear_unknownPhysicalCaptureSuppressesAttribution);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_hear_authenticatedNonNodeInfoUpdatesLastChannel);
#endif
    RUN_TEST(test_hear_unauthenticatedAndMqttFramesKeepNoRfEvidence);
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    RUN_TEST(test_hear_duplicateArrivalsAccumulateMaskAndLastPair);
    RUN_TEST(test_pathEvidence_failurePrecedenceStaleRefsAndPerPathExpiry);
#endif
    RUN_TEST(test_singlePath_channelSelectionUsesNodeInfoChannel);
    RUN_TEST(test_singlePath_slotStampIsLegacyWithoutRxContext);
    exit(UNITY_END());
}
NDB_TEST_ENTRY void loop() {}
