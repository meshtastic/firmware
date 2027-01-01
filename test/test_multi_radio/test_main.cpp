// Two radios on one node: planRadioPlacement() in src/mesh/RadioPlacement.cpp, MultiRadioInterface in
// src/mesh/MultiRadioInterface.cpp, the per-radio state in src/mesh/RadioPathService.cpp, and the transmit
// coordination between two RadioLibInterface objects in src/mesh/RadioLibInterface.cpp.
//
// Why: the Router knows one interface, so everything that tells the radios apart hangs on the path. A path must have
// exactly one radio, a packet must reach the radio that serves its path, and what one radio does to its own transmit
// attempt or receive map must leave the other's alone.
//
// Regressions guarded:
// - One shared transmit attempt: the second radio's attempt overwrites the first's, whose radio then never returns
//   to its listen path and goes deaf on the lead path until the next settings change.
// - One shared receive map: each radio's report erases the other's, so routing stops using paths that are heard.
// - A second radio that fails, or has nothing to do, taking the lead radio down with it or still feeding in frames.
// - Two radios on one band transmitting into each other's receiver, or one of them staying deaf afterwards.
// - A radio on another band needlessly idled, which halves what the second radio was bought for.

#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "RadioPath.h"
#if MESHTASTIC_MAX_RADIOS > 1
#include "Channels.h"
#include "MultiRadioInterface.h"
#include "NodeDB.h"
#include "PacketPool.h"
#include "RadioLibInterface.h"
#include "RadioPathHook.h"
#include "RadioPathService.h"
#include "RadioPlacement.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "support/MockMeshService.h"
#include <cstring>
#include <vector>

static MockMeshService *mockService;
static NodeDB *savedNodeDB;
static AirTime *savedAirTime;

void setUp(void)
{
    mockService = new MockMeshService();
    service = mockService;
    savedNodeDB = nodeDB;
    savedAirTime = airTime;
    nodeDB = new NodeDB(); // loads persisted globals; reset them below for a deterministic fixture
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    devicestate.owner.is_licensed = false;
    airTime = new AirTime();
    radioPathService.reset();
}

void tearDown(void)
{
    Time::useTestClock = false;
    radioPathService.reset();
    delete airTime;
    airTime = savedAirTime;
    delete nodeDB;
    nodeDB = savedNodeDB;
    service = nullptr;
    delete mockService;
    mockService = nullptr;
}

static constexpr auto EU868 = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
static constexpr auto LORA24 = meshtastic_Config_LoRaConfig_RegionCode_LORA_24;

static RadioPath pathOf(meshtastic_Config_LoRaConfig_RegionCode region, meshtastic_Config_LoRaConfig_ModemPreset preset,
                        uint32_t slot = 0)
{
    meshtastic_Config_LoRaConfig lora = meshtastic_Config_LoRaConfig_init_zero;
    lora.region = region;
    lora.use_preset = true;
    lora.modem_preset = preset;
    lora.channel_num = slot;
    RadioPathResolution res;
    TEST_ASSERT_TRUE(resolveRadioPath(lora, "", RadioPathResolveOptions{}, false, res));
    return res.path;
}

static RadioPath leadPath()
{
    return pathOf(EU868, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST);
}
static RadioPath mediumPath() // same frequency and bandwidth as the lead path, another SF
{
    return pathOf(EU868, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
}
static RadioPath widePath()
{
    return pathOf(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
}

// ---------------------------------------------------------------- placement

static constexpr RadioCapability SUB_GHZ{false, true, 1, true};
static constexpr RadioCapability SUB_GHZ_SIDE_DETECTORS{true, true, 4, true};
static constexpr RadioCapability WIDE_ONLY{true, false, 1, true};
static constexpr RadioCapability MISSING{true, true, 1, false};

static RadioPlacement place(const std::vector<RadioPath> &paths, RadioCapability lead, RadioCapability second,
                            uint8_t transmitOnly = 0)
{
    const RadioCapability radios[2] = {lead, second};
    return planRadioPlacement(paths.data(), (uint8_t)paths.size(), transmitOnly, radios, false,
                              meshtastic_Config_LoRaConfig_RegionCode_UNSET);
}

void test_placement_secondRadioListensOnTheOtherBand(void)
{
    const RadioPlacement p = place({leadPath(), widePath()}, SUB_GHZ, WIDE_ONLY);
    TEST_ASSERT_EQUAL_UINT8(0, p.home[0]);
    TEST_ASSERT_EQUAL_UINT8(1, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[0]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[1]);
    TEST_ASSERT_EQUAL_HEX8(0x03, p.listening);
}

void test_placement_secondRadioTakesAnSfTheLeadRadioCannotHear(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath()}, SUB_GHZ, SUB_GHZ);
    TEST_ASSERT_EQUAL_UINT8(1, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[1]);
}

// An LR2021 hears the SF beside the lead path itself, which leaves the second radio free for the other band.
void test_placement_sideDetectorLeavesTheSecondRadioFree(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath(), widePath()}, SUB_GHZ_SIDE_DETECTORS, WIDE_ONLY);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[1]);
    TEST_ASSERT_EQUAL_UINT8(2, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[2]);
    TEST_ASSERT_EQUAL_HEX8(0x07, p.listening);
}

void test_placement_secondRadioUsesItsOwnSideDetectors(void)
{
    const RadioPlacement p = place({leadPath(), widePath(), pathOf(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST,
                                                                    widePath().slot + 1)},
                                   SUB_GHZ, {true, true, 4, true});
    TEST_ASSERT_EQUAL_UINT8(1, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[2]);
    TEST_ASSERT_EQUAL_HEX8(0x07, p.listening);
}

void test_placement_withoutASecondRadioEverythingIsTheLeadRadios(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath(), widePath()}, SUB_GHZ, MISSING);
    TEST_ASSERT_EQUAL_UINT8(RADIO_PATH_INVALID_ID, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[1]);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[2]);
    TEST_ASSERT_EQUAL_HEX8(0x01, p.listening);
}

void test_placement_secondRadioStaysOffWhenItCanCarryNothing(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath()}, SUB_GHZ, WIDE_ONLY);
    TEST_ASSERT_EQUAL_UINT8(RADIO_PATH_INVALID_ID, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[1]);
}

// A visit makes its radio deaf to its home path for as long as it lasts, so it is not the lead radio that leaves.
void test_placement_visitsGoToTheRadioWithoutTheLeadPath(void)
{
    const RadioPath other = pathOf(EU868, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    const RadioPlacement p = place({leadPath(), mediumPath(), other}, SUB_GHZ, SUB_GHZ);
    TEST_ASSERT_EQUAL_UINT8(1, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[2]);
    TEST_ASSERT_EQUAL_HEX8(0x03, p.listening);
}

void test_placement_transmitOnlyPathIsNeverAHome(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath(), widePath()}, SUB_GHZ, SUB_GHZ_SIDE_DETECTORS, 1u << 1);
    TEST_ASSERT_EQUAL_UINT8(2, p.home[1]);
    TEST_ASSERT_EQUAL_HEX8(0x05, p.listening);
}

// RadioLib's LR2021 listen set needs 8 symbols or more. A radio told to listen there would fail and be turned off.
void test_placement_homeIsNeverAPathTheListenSetRefuses(void)
{
    RadioPath shortPreamble = mediumPath();
    shortPreamble.preambleLength = 6;
    RadioPlacement p = place({leadPath(), shortPreamble, widePath()}, SUB_GHZ, SUB_GHZ_SIDE_DETECTORS);
    TEST_ASSERT_EQUAL_UINT8(2, p.home[1]);
    TEST_ASSERT_EQUAL_HEX8(0x05, p.listening);
    p = place({leadPath(), shortPreamble}, SUB_GHZ, SUB_GHZ);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, p.home[1], "the other chips take it");
}

// The same settings at another power: two radios on it would hear every packet twice and nothing more.
void test_placement_pathTheLeadRadioAlreadyHearsNeedsNoSecondRadio(void)
{
    RadioPath quieter = leadPath();
    quieter.power = 5;
    const RadioPlacement p = place({leadPath(), quieter, mediumPath()}, SUB_GHZ, SUB_GHZ);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[1]);
    TEST_ASSERT_EQUAL_UINT8(2, p.home[1]);
}

// ---------------------------------------------------------------- fakes and fixture

class FakeRadio : public RadioInterface
{
  public:
    bool wide, sub;
    bool failInit = false, failReconfigure = false;
    int inits = 0, reconfigures = 0, drops = 0, resumes = 0, sleeps = 0, cancels = 0, pathCancels = 0;
    int queueDrops = 0;
    uint8_t queueFree = 16;
    std::vector<PacketId> sent;

    FakeRadio(bool wide, bool sub) : wide(wide), sub(sub) {}
    bool wideLora() override { return wide; }
    bool supportsSubGhz() override { return sub; }
    bool init() override
    {
        inits++;
        return !failInit && applyForTest();
    }
    bool reconfigure() override
    {
        reconfigures++;
        return !failReconfigure && RadioInterface::reconfigure();
    }
    bool applyForTest() { return RadioInterface::reconfigure(); }
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sent.push_back(p->id);
        packetPool.release(p);
        return ERRNO_OK;
    }
    meshtastic_QueueStatus getQueueStatus() override
    {
        meshtastic_QueueStatus qs = {};
        qs.free = queueFree;
        qs.maxlen = 16;
        return qs;
    }
    bool cancelSending(NodeNum, PacketId) override { return ++cancels > 0; }
    bool cancelSendingOnPath(NodeNum, PacketId, const PathRef &) override { return ++pathCancels > 0; }
    void dropPathWork() override { drops++; }
    void dropQueue() override { queueDrops++; }
    void resumePathWork() override { resumes++; }
    bool sleep() override
    {
        sleeps++;
        return true;
    }
    uint32_t getPacketTime(uint32_t, bool) override { return 10; }
    const PathRef &appliedRef() const { return appliedPath; }
};

static void configureNode(meshtastic_Config_LoRaConfig_RegionCode targetRegion, meshtastic_Config_LoRaConfig_ModemPreset preset)
{
    memset(&channelFile, 0, sizeof(channelFile));
    config.lora.region = EU868;
    config.lora.use_preset = true;
    config.lora.tx_enabled = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    channelFile.channels_count = 1;
    meshtastic_Channel &ch = channelFile.channels[0];
    ch.has_settings = true;
    ch.role = meshtastic_Channel_Role_PRIMARY;
    strncpy(ch.settings.name, "shared", sizeof(ch.settings.name) - 1);
    ch.settings.psk.size = 1;
    ch.settings.psk.bytes[0] = 1;
    channels.onConfigChanged();
    initRegion();
    moduleConfig.has_mesh_beacon = true;
    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    moduleConfig.mesh_beacon.broadcast_targets[0].has_preset = true;
    moduleConfig.mesh_beacon.broadcast_targets[0].preset = preset;
    moduleConfig.mesh_beacon.broadcast_targets[0].region = targetRegion;
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_EQUAL_UINT8(2, radioPathService.publishedPathCount());
}

struct Node {
    FakeRadio *lead, *second;
    MultiRadioInterface radio;
    explicit Node(bool wideOnly = true) : Node(new FakeRadio(false, true), new FakeRadio(wideOnly, !wideOnly)) {}
    Node(FakeRadio *a, FakeRadio *b)
        : lead(a), second(b), radio(std::unique_ptr<RadioInterface>(a), std::unique_ptr<RadioInterface>(b))
    {
    }
};

static meshtastic_MeshPacket *packetOn(PathRef path, PacketId id)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    TEST_ASSERT_NOT_NULL(p);
    p->id = id;
    p->which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p->encrypted.size = 8;
    if (path.valid())
        TEST_ASSERT_TRUE(radioPathService.bindPacket(p, path, 0));
    return p;
}

// ---------------------------------------------------------------- the interface the Router sees

// A beacon target is all it takes: the second radio listens there, and routing treats it as a path that is heard.
void test_multiRadio_beaconTargetBecomesTheSecondRadiosHome(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    TEST_ASSERT_TRUE(radioPathService.singlePath());
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    const PathRef side = radioPathService.refFor(1);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    TEST_ASSERT_TRUE(radioPathService.pathReceives(side));
    TEST_ASSERT_EQUAL_UINT8(1, radioPathService.radioForPath(side));
    TEST_ASSERT_TRUE(node.second->appliedRef() == side);
    TEST_ASSERT_TRUE(node.lead->appliedRef() == radioPathService.leadPath());
    TEST_ASSERT_TRUE(node.second->getFreq() > 2000.0f);
    TEST_ASSERT_TRUE_MESSAGE(node.radio.getFreq() < 1000.0f, "the node answers with the lead radio's frequency");
}

void test_multiRadio_sendsOnTheRadioThatServesThePath(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(radioPathService.refFor(1), 0x11)));
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(radioPathService.refFor(0), 0x10)));
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(PathRef{}, 0x12)));
    TEST_ASSERT_EQUAL_UINT32(1, node.second->sent.size());
    TEST_ASSERT_EQUAL_UINT32(0x11, node.second->sent[0]);
    TEST_ASSERT_EQUAL_UINT32(2, node.lead->sent.size());
}

void test_multiRadio_cancelReachesOneRadioByPathAndBothWithout(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.radio.cancelSendingOnPath(1, 2, radioPathService.refFor(1));
    TEST_ASSERT_EQUAL_INT(0, node.lead->pathCancels);
    TEST_ASSERT_EQUAL_INT(1, node.second->pathCancels);
    node.radio.cancelSending(1, 2);
    TEST_ASSERT_EQUAL_INT(1, node.lead->cancels);
    TEST_ASSERT_EQUAL_INT(1, node.second->cancels);
}

void test_multiRadio_queueStatusIsTheFullerRadios(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.second->queueFree = 3;
    TEST_ASSERT_EQUAL_UINT8(3, node.radio.getQueueStatus().free);
    node.lead->queueFree = 1;
    TEST_ASSERT_EQUAL_UINT8(1, node.radio.getQueueStatus().free);
}

void test_multiRadio_failedSecondRadioLeavesTheLeadRadioRunning(void)
{
    configureNode(EU868, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
    Node node(false);
    node.second->failInit = true;
    TEST_ASSERT_TRUE(node.radio.init());
    const PathRef side = radioPathService.refFor(1);
    TEST_ASSERT_FALSE(radioPathService.pathReceives(side));
    TEST_ASSERT_TRUE(radioPathService.singlePath());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, radioPathService.radioForPath(side), "the lead radio visits it instead");
    TEST_ASSERT_FALSE(node.lead->isDisabled());
    TEST_ASSERT_NULL_MESSAGE(node.radio.getRadio(1), "nothing may talk to a chip that never started, at sleep above all");

    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(side, 0x15)));
    TEST_ASSERT_EQUAL_UINT32(1, node.lead->sent.size());
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_TRUE(node.radio.canSleep(true));
    TEST_ASSERT_FALSE(node.radio.cancelSendingTo(1, 2, 3));
    node.radio.disable();
    TEST_ASSERT_TRUE(node.lead->isDisabled());
}

// One radio in a two-radio build: it must behave as if it were the only kind.
void test_multiRadio_worksWithoutASecondRadio(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    auto *lead = new FakeRadio(false, true);
    MultiRadioInterface radio(std::unique_ptr<RadioInterface>(lead), nullptr);
    TEST_ASSERT_TRUE(radio.init());
    TEST_ASSERT_TRUE(radio.reconfigure());
    TEST_ASSERT_TRUE(radioPathService.singlePath());
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, radio.send(packetOn(PathRef{}, 0x16)));
    TEST_ASSERT_EQUAL_UINT32(1, lead->sent.size());
    radio.dropPathWork();
    radio.resumePathWork();
    TEST_ASSERT_EQUAL_INT(1, lead->resumes);
}

void test_multiRadio_secondRadioFailingLaterIsDisabled(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.second->failReconfigure = true;
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_TRUE(node.second->isDisabled());
    TEST_ASSERT_FALSE(node.lead->isDisabled());
    TEST_ASSERT_FALSE(radioPathService.pathReceives(radioPathService.refFor(1)));
}

// The path service disables a radio that cannot return to its home path, behind the interface's back.
void test_multiRadio_radioThatGaveUpLosesItsPaths(void)
{
    configureNode(EU868, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
    Node node(false);
    TEST_ASSERT_TRUE(node.radio.init());
    TEST_ASSERT_EQUAL_UINT8(1, radioPathService.radioForPath(radioPathService.refFor(1)));
    node.second->failReconfigure = true;
    radioPathService.noteTxListenSetLost(*node.second); // no attempt yet: must be ignored
    meshtastic_MeshPacket *p = packetOn(radioPathService.refFor(1), 0x14);
    TEST_ASSERT_TRUE(radioPathService.prepareTx(*node.second, *p));
    radioPathService.noteTxListenSetLost(*node.second);
    radioPathService.restoreListen(*node.second);
    packetPool.release(p);
    TEST_ASSERT_TRUE(node.second->isDisabled());
    TEST_ASSERT_FALSE(radioPathService.pathReceives(radioPathService.refFor(1)));

    // At once, not at the next settings change: a reply may already be on its way
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(radioPathService.refFor(1), 0x17)));
    TEST_ASSERT_EQUAL_UINT32(1, node.lead->sent.size());
    TEST_ASSERT_EQUAL_UINT32(0, node.second->sent.size());
    TEST_ASSERT_EQUAL_UINT8(0, radioPathService.radioForPath(radioPathService.refFor(1)));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, node.second->queueDrops, "its queued packets would pin the path table");

    node.second->failReconfigure = false;
    const int before = node.second->reconfigures;
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_EQUAL_INT(before, node.second->reconfigures);
    TEST_ASSERT_FALSE(radioPathService.pathReceives(radioPathService.refFor(1)));
}

void test_multiRadio_leadRadioFailureFailsTheWhole(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.lead->failReconfigure = true;
    const int before = node.second->reconfigures;
    TEST_ASSERT_FALSE(node.radio.reconfigure());
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, node.second->reconfigures, "the settings did not take, so neither radio moves");
    node.radio.disable();
    TEST_ASSERT_TRUE(node.lead->isDisabled());
    TEST_ASSERT_TRUE(node.second->isDisabled());
    TEST_ASSERT_EQUAL_INT(ERRNO_DISABLED, node.radio.send(packetOn(PathRef{}, 0x13)));
}

// The second radio needs no path at boot. It starts when one appears, and goes quiet, not stale, when it is removed.
void test_multiRadio_secondRadioFollowsTheSettings(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    moduleConfig.mesh_beacon.broadcast_targets_count = 0;
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    TEST_ASSERT_EQUAL_INT(0, node.second->inits);

    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    node.radio.dropPathWork();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_EQUAL_INT(1, node.second->inits);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, node.second->resumes, "held until the settings change is complete");
    node.radio.resumePathWork();
    TEST_ASSERT_EQUAL_INT(1, node.second->resumes);

    moduleConfig.mesh_beacon.broadcast_targets_count = 0;
    node.radio.dropPathWork();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    node.radio.resumePathWork();
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, node.second->resumes, "a radio without a path must not listen");
    TEST_ASSERT_TRUE(radioPathService.singlePath());
}

// ---------------------------------------------------------------- per-radio state in the path service

static void publishThree()
{
    const RadioPath paths[3] = {leadPath(), widePath(), mediumPath()};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 3));
    RadioPlacement placement;
    placement.home[1] = 1;
    placement.radioOf[1] = 1;
    radioPathService.setPlacement(placement);
}

void test_pathService_oneRadiosAttemptDoesNotStrandTheOther(void)
{
    publishThree();
    FakeRadio lead(false, true), second(true, false);
    second.setRadioIndex(1);
    TEST_ASSERT_TRUE(lead.applyForTest());
    TEST_ASSERT_TRUE(second.applyForTest());

    meshtastic_MeshPacket *visit = packetOn(radioPathService.refFor(2), 0x21);
    meshtastic_MeshPacket *side = packetOn(radioPathService.refFor(1), 0x22);
    TEST_ASSERT_TRUE(radioPathService.prepareTx(lead, *visit));
    TEST_ASSERT_TRUE(lead.appliedRef() == radioPathService.refFor(2));
    TEST_ASSERT_TRUE(radioPathService.prepareTx(second, *side));
    TEST_ASSERT_FALSE(radioPathService.txAttemptSwitched(second));
    TEST_ASSERT_TRUE(radioPathService.txAttemptSwitched(lead));
    TEST_ASSERT_TRUE(radioPathService.txAttemptActiveOn(radioPathService.refFor(1)));

    radioPathService.restoreListen(second);
    TEST_ASSERT_FALSE(radioPathService.txAttemptActiveOn(radioPathService.refFor(1)));
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.txAttemptActiveOn(radioPathService.refFor(2)), "the lead radio is still sending");
    radioPathService.restoreListen(lead);
    TEST_ASSERT_TRUE_MESSAGE(lead.appliedRef() == radioPathService.leadPath(), "the lead radio must come back to its path");
    TEST_ASSERT_TRUE(second.appliedRef() == radioPathService.refFor(1));
    packetPool.release(visit);
    packetPool.release(side);
}

void test_pathService_secondRadioReturnsToItsOwnHome(void)
{
    const RadioPath paths[3] = {leadPath(), widePath(), pathOf(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST)};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 3));
    RadioPlacement placement;
    placement.home[1] = 1;
    placement.radioOf[1] = placement.radioOf[2] = 1;
    radioPathService.setPlacement(placement);
    FakeRadio second(true, false);
    second.setRadioIndex(1);
    TEST_ASSERT_TRUE(second.applyForTest());
    meshtastic_MeshPacket *visit = packetOn(radioPathService.refFor(2), 0x23);
    TEST_ASSERT_TRUE(radioPathService.prepareTx(second, *visit));
    TEST_ASSERT_TRUE(second.appliedRef() == radioPathService.refFor(2));
    radioPathService.restoreListen(second);
    TEST_ASSERT_TRUE(second.appliedRef() == radioPathService.refFor(1));
    packetPool.release(visit);
}

void test_pathService_receiveMapsAreKeptPerRadio(void)
{
    publishThree();
    const PathRef lead = radioPathService.refFor(0), side = radioPathService.refFor(1);
    radioPathService.noteReceivePlacedPaths(&side, 1, 1);
    radioPathService.noteReceivePlacedPaths(&lead, 1, 0);
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.pathReceives(side), "the lead radio's report erased the second radio's");
    radioPathService.noteReceivePlacedPaths(nullptr, 0, 1);
    TEST_ASSERT_FALSE(radioPathService.pathReceives(side));
}

void test_pathService_receptionNamesItsRadio(void)
{
    publishThree();
    FakeRadio second(true, false);
    second.setRadioIndex(1);
    TEST_ASSERT_TRUE(second.applyForTest());
    RxStatus status;
    status.detectorValid = true;
    status.detector = 0;
    const RxContext rx = RadioPathHooks::captureRx(second, status);
    TEST_ASSERT_TRUE(rxContextIsValid(rx));
    TEST_ASSERT_EQUAL_UINT8(1, rx.radio);
    TEST_ASSERT_TRUE(rx.path == radioPathService.refFor(1));
}

// ---------------------------------------------------------------- two RadioLib radios sharing the air

class FakeChip : public PhysicalLayer
{
  public:
    uint32_t irqFlags = 0;
    int standbys = 0;
    FakeChip()
    {
        for (uint8_t i = 0; i < sizeof(irqMap) / sizeof(irqMap[0]); i++)
            irqMap[i] = 1UL << i;
    }
    uint32_t getIrqFlags() override { return irqFlags; }
    int16_t clearIrqFlags(uint32_t) override { return RADIOLIB_ERR_NONE; }
    int16_t standby() override
    {
        standbys++;
        return RADIOLIB_ERR_NONE;
    }
    Module *getMod() override { return nullptr; }
};

class AirRadio : public RadioLibInterface
{
  public:
    bool midFrame = false;
    int launches = 0, rxStarts = 0;
    explicit AirRadio(FakeChip *chip) : RadioLibInterface(nullptr, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, chip) {}

    void tuneTo(const RadioPath &path) { applyPathSnapshot(path, PathRef{}); }
    void listen() { startReceive(); }
    bool listening() const { return isReceiving; }
    void runThread() { run(); }
    void finishSend() { completeSending(); }
    bool inFlight() const { return sendingPacket != nullptr; }
    bool idlesPeer() const { return mustIdlePeer(); }

    void startReceive() override
    {
        if (holdReceiveForPeer())
            return;
        rxStarts++;
        RadioLibInterface::startReceive();
    }
    int16_t launchTransmit(size_t) override
    {
        launches++;
        return RADIOLIB_ERR_NONE;
    }
    bool isActivelyReceiving() override { return midFrame; }
    bool isChannelActive() override { return false; }
    uint32_t getPacketTime(uint32_t, bool) override { return 10; }
    int16_t getCurrentRSSI() override { return 0; }
    void addReceiveMetadata(meshtastic_MeshPacket *) override {}
    void setRadioIsr(void (*)()) override {}
    void clearRadioIsr() override {}
    void configHardwareForSend() override {}
};

struct Air {
    FakeChip chipA, chipB;
    AirRadio a{&chipA}, b{&chipB};
    Air(const RadioPath &pathA, const RadioPath &pathB, bool sharedPa = false)
    {
        config.lora.region = EU868;
        config.lora.tx_enabled = true;
        config.lora.override_duty_cycle = true;
        a.setRadioIndex(0);
        b.setRadioIndex(1);
        a.setTransmitPeer(&b, sharedPa);
        b.setTransmitPeer(&a, sharedPa);
        a.tuneTo(pathA);
        b.tuneTo(pathB);
        a.listen();
        b.listen();
    }
};

static void sendAndRun(AirRadio &radio, PacketId id)
{
    meshtastic_MeshPacket *p = packetOn(PathRef{}, id);
    p->from = 0x1234;
    p->to = NODENUM_BROADCAST;
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, radio.send(p));
    radio.runThread();
}

void test_airShare_sameBandPeerIsDeafOnlyWhileWeTransmit(void)
{
    Air air(leadPath(), mediumPath());
    sendAndRun(air.a, 0x31);
    TEST_ASSERT_EQUAL_INT(1, air.a.launches);
    TEST_ASSERT_TRUE(air.a.inFlight());
    TEST_ASSERT_FALSE_MESSAGE(air.b.listening(), "its receiver must not be on beside our transmitter");
    TEST_ASSERT_EQUAL_INT(1, air.chipB.standbys);
    const int starts = air.b.rxStarts;
    air.b.listen(); // any re-arm in between, as from the periodic upkeep
    TEST_ASSERT_EQUAL_INT(starts, air.b.rxStarts);

    air.a.finishSend();
    TEST_ASSERT_TRUE_MESSAGE(air.b.listening(), "the peer must listen again when we are done");
}

void test_airShare_waitsForAFrameThePeerIsReceiving(void)
{
    Air air(leadPath(), mediumPath());
    air.b.midFrame = true;
    sendAndRun(air.a, 0x32);
    TEST_ASSERT_EQUAL_INT(0, air.a.launches);
    TEST_ASSERT_TRUE(air.b.listening());
    TEST_ASSERT_TRUE_MESSAGE(air.a.findInTxQueue(0x1234, 0x32), "the packet must stay queued");
    TEST_ASSERT_TRUE_MESSAGE(air.a.listening(), "and we go on listening meanwhile");

    air.b.midFrame = false;
    air.a.runThread();
    TEST_ASSERT_EQUAL_INT(1, air.a.launches);
    air.a.finishSend();
}

// RX_DONE latched but not read out: standby here would throw away a frame that has already arrived.
void test_airShare_waitsForAFrameThePeerHasNotReadOut(void)
{
    Air air(leadPath(), mediumPath());
    air.chipB.irqFlags = 1UL << RADIOLIB_IRQ_RX_DONE;
    sendAndRun(air.a, 0x33);
    TEST_ASSERT_EQUAL_INT(0, air.a.launches);
    TEST_ASSERT_TRUE(air.a.cancelSending(0x1234, 0x33));
}

// A chip that has died can read as "receiving" for ever. It must not take the working radio off the air with it.
void test_airShare_peerThatNeverStopsReceivingIsNotWaitedForForever(void)
{
    Time::setTestMillis(100000);
    Air air(leadPath(), mediumPath());
    air.b.midFrame = true;
    sendAndRun(air.a, 0x3a);
    Time::advanceTestMillis(10);
    air.a.runThread();
    TEST_ASSERT_EQUAL_INT(0, air.a.launches);
    Time::advanceTestMillis(50000);
    air.a.runThread();
    TEST_ASSERT_EQUAL_INT(1, air.a.launches);
    air.a.finishSend();
}

// A settings change stops both radios, the listening one first. Ending the other's packet must not start it again.
void test_airShare_endOfTransmissionLeavesAPausedPeerStopped(void)
{
    Air air(leadPath(), mediumPath());
    sendAndRun(air.b, 0x39);
    air.a.dropPathWork();
    air.b.dropPathWork();
    TEST_ASSERT_FALSE(air.a.listening());
    air.a.resumePathWork();
    TEST_ASSERT_TRUE(air.a.listening());
}

void test_airShare_sameBandRadiosTakeTurns(void)
{
    Air air(leadPath(), mediumPath());
    sendAndRun(air.a, 0x34);
    sendAndRun(air.b, 0x35);
    TEST_ASSERT_EQUAL_INT(1, air.a.launches);
    TEST_ASSERT_EQUAL_INT(0, air.b.launches);
    air.a.finishSend();
    air.b.runThread();
    TEST_ASSERT_EQUAL_INT(1, air.b.launches);
    air.b.finishSend();
    TEST_ASSERT_TRUE(air.a.listening());
}

void test_airShare_otherBandRadiosSendAtOnce(void)
{
    Air air(leadPath(), widePath());
    TEST_ASSERT_FALSE(air.a.idlesPeer());
    sendAndRun(air.a, 0x36);
    TEST_ASSERT_TRUE(air.b.listening());
    sendAndRun(air.b, 0x37);
    TEST_ASSERT_TRUE(air.a.inFlight());
    TEST_ASSERT_TRUE(air.b.inFlight());
    air.a.finishSend();
    air.b.finishSend();
}

void test_airShare_sharedPaTakesTurnsOnAnyBand(void)
{
    Air air(leadPath(), widePath(), true);
    sendAndRun(air.a, 0x38);
    TEST_ASSERT_FALSE(air.b.listening());
    air.a.finishSend();
    TEST_ASSERT_TRUE(air.b.listening());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_placement_secondRadioListensOnTheOtherBand);
    RUN_TEST(test_placement_secondRadioTakesAnSfTheLeadRadioCannotHear);
    RUN_TEST(test_placement_sideDetectorLeavesTheSecondRadioFree);
    RUN_TEST(test_placement_secondRadioUsesItsOwnSideDetectors);
    RUN_TEST(test_placement_withoutASecondRadioEverythingIsTheLeadRadios);
    RUN_TEST(test_placement_secondRadioStaysOffWhenItCanCarryNothing);
    RUN_TEST(test_placement_visitsGoToTheRadioWithoutTheLeadPath);
    RUN_TEST(test_placement_transmitOnlyPathIsNeverAHome);
    RUN_TEST(test_placement_homeIsNeverAPathTheListenSetRefuses);
    RUN_TEST(test_placement_pathTheLeadRadioAlreadyHearsNeedsNoSecondRadio);
    RUN_TEST(test_multiRadio_beaconTargetBecomesTheSecondRadiosHome);
    RUN_TEST(test_multiRadio_sendsOnTheRadioThatServesThePath);
    RUN_TEST(test_multiRadio_cancelReachesOneRadioByPathAndBothWithout);
    RUN_TEST(test_multiRadio_queueStatusIsTheFullerRadios);
    RUN_TEST(test_multiRadio_failedSecondRadioLeavesTheLeadRadioRunning);
    RUN_TEST(test_multiRadio_worksWithoutASecondRadio);
    RUN_TEST(test_multiRadio_secondRadioFailingLaterIsDisabled);
    RUN_TEST(test_multiRadio_radioThatGaveUpLosesItsPaths);
    RUN_TEST(test_multiRadio_leadRadioFailureFailsTheWhole);
    RUN_TEST(test_multiRadio_secondRadioFollowsTheSettings);
    RUN_TEST(test_pathService_oneRadiosAttemptDoesNotStrandTheOther);
    RUN_TEST(test_pathService_secondRadioReturnsToItsOwnHome);
    RUN_TEST(test_pathService_receiveMapsAreKeptPerRadio);
    RUN_TEST(test_pathService_receptionNamesItsRadio);
    RUN_TEST(test_airShare_sameBandPeerIsDeafOnlyWhileWeTransmit);
    RUN_TEST(test_airShare_waitsForAFrameThePeerIsReceiving);
    RUN_TEST(test_airShare_waitsForAFrameThePeerHasNotReadOut);
    RUN_TEST(test_airShare_peerThatNeverStopsReceivingIsNotWaitedForForever);
    RUN_TEST(test_airShare_endOfTransmissionLeavesAPausedPeerStopped);
    RUN_TEST(test_airShare_sameBandRadiosTakeTurns);
    RUN_TEST(test_airShare_otherBandRadiosSendAtOnce);
    RUN_TEST(test_airShare_sharedPaTakesTurnsOnAnyBand);
    exit(UNITY_END());
}
#else
void setUp(void) {}
void tearDown(void) {}

// One radio per node in this build, so there is nothing of the above to test.
void test_multiRadio_notInThisBuild(void)
{
    TEST_IGNORE_MESSAGE("built for one radio");
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_multiRadio_notInThisBuild);
    exit(UNITY_END());
}
#endif

void loop() {}
