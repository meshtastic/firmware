// Two radios on one node: planRadioPlacement() in src/mesh/RadioPlacement.cpp, MultiRadioInterface in
// src/mesh/MultiRadioInterface.cpp, the per-radio state in src/mesh/RadioPathService.cpp, and the transmit
// coordination between two RadioLibInterface objects in src/mesh/RadioLibInterface.cpp.
//
// Why: the Router knows one interface, so everything that tells the radios apart hangs on the path. A path must have
// exactly one radio, a packet must reach the radio that serves its path, and what one radio does to its own transmit
// attempt or receive map must leave the other's alone.
//
// Regressions guarded:
// - One shared transmit attempt: radio 1's attempt overwrites the first's, whose radio then never returns
//   to its listen path and goes deaf on the lead path until the next settings change.
// - One shared receive map: each radio's report erases the other's, so routing stops using paths that are heard.
// - Radio 1 failing, or having nothing to do, and taking radio 0 down with it or still feeding in frames.
// - Two radios on one band transmitting into each other's receiver, or one of them staying deaf afterwards.
// - A radio on another band needlessly idled, which halves what radio 1 was bought for.
// - Any of the last three through an order of events no single test sets up: see RandomAir, which prints its seed.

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
#include "support/DeterministicRng.h"
#include "support/MockMeshService.h"
#include <cstring>
#include <string>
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

static RadioPlacement place(const std::vector<RadioPath> &paths, RadioCapability radio0, RadioCapability radio1,
                            uint8_t transmitOnly = 0)
{
    const RadioCapability radios[2] = {radio0, radio1};
    return planRadioPlacement(paths.data(), (uint8_t)paths.size(), transmitOnly, radios, false,
                              meshtastic_Config_LoRaConfig_RegionCode_UNSET);
}

void test_placement_radio1ListensOnTheOtherBand(void)
{
    const RadioPlacement p = place({leadPath(), widePath()}, SUB_GHZ, WIDE_ONLY);
    TEST_ASSERT_EQUAL_UINT8(0, p.home[0]);
    TEST_ASSERT_EQUAL_UINT8(1, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[0]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[1]);
    TEST_ASSERT_EQUAL_HEX8(0x03, p.listening);
}

void test_placement_radio1TakesAnSfTheRadio0CannotHear(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath()}, SUB_GHZ, SUB_GHZ);
    TEST_ASSERT_EQUAL_UINT8(1, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[1]);
}

// An LR2021 hears the SF beside the lead path itself, which leaves radio 1 free for the other band.
void test_placement_sideDetectorLeavesTheRadio1Free(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath(), widePath()}, SUB_GHZ_SIDE_DETECTORS, WIDE_ONLY);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[1]);
    TEST_ASSERT_EQUAL_UINT8(2, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[2]);
    TEST_ASSERT_EQUAL_HEX8(0x07, p.listening);
}

void test_placement_radio1UsesItsOwnSideDetectors(void)
{
    const RadioPlacement p =
        place({leadPath(), widePath(), pathOf(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST, widePath().slot + 1)},
              SUB_GHZ, {true, true, 4, true});
    TEST_ASSERT_EQUAL_UINT8(1, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(1, p.radioOf[2]);
    TEST_ASSERT_EQUAL_HEX8(0x07, p.listening);
}

void test_placement_withoutARadio1EverythingIsTheRadio0s(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath(), widePath()}, SUB_GHZ, MISSING);
    TEST_ASSERT_EQUAL_UINT8(RADIO_PATH_INVALID_ID, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[1]);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[2]);
    TEST_ASSERT_EQUAL_HEX8(0x01, p.listening);
}

void test_placement_radio1StaysOffWhenItCanCarryNothing(void)
{
    const RadioPlacement p = place({leadPath(), mediumPath()}, SUB_GHZ, WIDE_ONLY);
    TEST_ASSERT_EQUAL_UINT8(RADIO_PATH_INVALID_ID, p.home[1]);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[1]);
}

// A visit makes its radio deaf to its home path for as long as it lasts, so it is not radio 0 that leaves.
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
void test_placement_pathTheRadio0AlreadyHearsNeedsNoRadio1(void)
{
    RadioPath quieter = leadPath();
    quieter.power = 5;
    const RadioPlacement p = place({leadPath(), quieter, mediumPath()}, SUB_GHZ, SUB_GHZ);
    TEST_ASSERT_EQUAL_UINT8(0, p.radioOf[1]);
    TEST_ASSERT_EQUAL_UINT8(2, p.home[1]);
}

// ---------------------------------------------------------------- fakes and fixture

static int chipsStarted; // by init(), whether or not they answered

class FakeRadio : public RadioInterface
{
  public:
    bool wide, sub;
    bool failInit = false, failReconfigure = false;
    int inits = 0, reconfigures = 0, drops = 0, resumes = 0, sleeps = 0, cancels = 0, pathCancels = 0;
    int abandons = 0;
    uint8_t queueFree = 16;
    std::vector<PacketId> sent;

    FakeRadio(bool wide, bool sub) : wide(wide), sub(sub) {}
    bool wideLora() override { return wide; }
    bool supportsSubGhz() override { return sub; }
    bool init() override
    {
        inits++;
        chipsStarted++;
        return !failInit && applyForTest();
    }
    bool reconfigure() override
    {
        reconfigures++;
        return !failReconfigure && RadioInterface::reconfigure();
    }
    bool applyForTest() { return RadioInterface::reconfigure(); }
    void loseChip() { disabled = true; } // as a driver does, without the sleep() of disable()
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
    void abandonWork() override { abandons++; }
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
    FakeRadio *radio0, *radio1;
    MultiRadioInterface radio;
    explicit Node(bool wideOnly = true) : Node(new FakeRadio(false, true), new FakeRadio(wideOnly, !wideOnly)) {}
    Node(FakeRadio *a, FakeRadio *b)
        : radio0(a), radio1(b), radio(std::unique_ptr<RadioInterface>(a), std::unique_ptr<RadioInterface>(b))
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

// A beacon target is all it takes: radio 1 listens there, and routing treats it as a path that is heard.
void test_multiRadio_beaconTargetBecomesTheRadio1sHome(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    TEST_ASSERT_TRUE(radioPathService.singlePath());
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    const PathRef side = radioPathService.refFor(1);
    TEST_ASSERT_FALSE(radioPathService.singlePath());
    TEST_ASSERT_TRUE(radioPathService.pathReceives(side));
    TEST_ASSERT_EQUAL_UINT8(1, radioPathService.radioForPath(side));
    TEST_ASSERT_TRUE(node.radio1->appliedRef() == side);
    TEST_ASSERT_TRUE(node.radio0->appliedRef() == radioPathService.leadPath());
    TEST_ASSERT_TRUE(node.radio1->getFreq() > 2000.0f);
    TEST_ASSERT_TRUE_MESSAGE(node.radio.getFreq() < 1000.0f, "the node answers with radio 0's frequency");
}

void test_multiRadio_sendsOnTheRadioThatServesThePath(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(radioPathService.refFor(1), 0x11)));
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(radioPathService.refFor(0), 0x10)));
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(PathRef{}, 0x12)));
    TEST_ASSERT_EQUAL_UINT32(1, node.radio1->sent.size());
    TEST_ASSERT_EQUAL_UINT32(0x11, node.radio1->sent[0]);
    TEST_ASSERT_EQUAL_UINT32(2, node.radio0->sent.size());
}

void test_multiRadio_cancelReachesOneRadioByPathAndBothWithout(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.radio.cancelSendingOnPath(1, 2, radioPathService.refFor(1));
    TEST_ASSERT_EQUAL_INT(0, node.radio0->pathCancels);
    TEST_ASSERT_EQUAL_INT(1, node.radio1->pathCancels);
    node.radio.cancelSending(1, 2);
    TEST_ASSERT_EQUAL_INT(1, node.radio0->cancels);
    TEST_ASSERT_EQUAL_INT(1, node.radio1->cancels);
}

void test_multiRadio_queueStatusIsTheFullerRadios(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.radio1->queueFree = 3;
    TEST_ASSERT_EQUAL_UINT8(3, node.radio.getQueueStatus().free);
    node.radio0->queueFree = 1;
    TEST_ASSERT_EQUAL_UINT8(1, node.radio.getQueueStatus().free);
}

void test_multiRadio_failedRadio1LeavesTheRadio0Running(void)
{
    configureNode(EU868, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
    Node node(false);
    node.radio1->failInit = true;
    TEST_ASSERT_TRUE(node.radio.init());
    const PathRef side = radioPathService.refFor(1);
    TEST_ASSERT_FALSE(radioPathService.pathReceives(side));
    TEST_ASSERT_TRUE(radioPathService.singlePath());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, radioPathService.radioForPath(side), "radio 0 visits it instead");
    TEST_ASSERT_FALSE(node.radio0->isDisabled());
    TEST_ASSERT_NULL_MESSAGE(node.radio.getRadio(1), "nothing may talk to a chip that never started, at sleep above all");

    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(side, 0x15)));
    TEST_ASSERT_EQUAL_UINT32(1, node.radio0->sent.size());
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_TRUE(node.radio.canSleep(true));
    TEST_ASSERT_FALSE(node.radio.cancelSendingTo(1, 2, 3));
    node.radio.disable();
    TEST_ASSERT_TRUE(node.radio0->isDisabled());
}

// One radio in a two-radio build: it must behave as if it were the only kind.
void test_multiRadio_worksWithoutARadio1(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    auto *radio0 = new FakeRadio(false, true);
    MultiRadioInterface radio(std::unique_ptr<RadioInterface>(radio0), nullptr);
    TEST_ASSERT_TRUE(radio.init());
    TEST_ASSERT_TRUE(radio.reconfigure());
    TEST_ASSERT_TRUE(radioPathService.singlePath());
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, radio.send(packetOn(PathRef{}, 0x16)));
    TEST_ASSERT_EQUAL_UINT32(1, radio0->sent.size());
    radio.dropPathWork();
    radio.resumePathWork();
    TEST_ASSERT_EQUAL_INT(1, radio0->resumes);
}

void test_multiRadio_radio1FailingLaterIsDisabled(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.radio1->failReconfigure = true;
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_TRUE(node.radio1->isDisabled());
    TEST_ASSERT_FALSE(node.radio0->isDisabled());
    TEST_ASSERT_FALSE(radioPathService.pathReceives(radioPathService.refFor(1)));
}

// The path service disables a radio that cannot return to its home path, behind the interface's back.
void test_multiRadio_radioThatGaveUpLosesItsPaths(void)
{
    configureNode(EU868, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
    Node node(false);
    TEST_ASSERT_TRUE(node.radio.init());
    TEST_ASSERT_EQUAL_UINT8(1, radioPathService.radioForPath(radioPathService.refFor(1)));
    node.radio1->failReconfigure = true;
    radioPathService.noteTxListenSetLost(*node.radio1); // no attempt yet: must be ignored
    meshtastic_MeshPacket *p = packetOn(radioPathService.refFor(1), 0x14);
    TEST_ASSERT_TRUE(radioPathService.prepareTx(*node.radio1, *p));
    radioPathService.noteTxListenSetLost(*node.radio1);
    radioPathService.restoreListen(*node.radio1);
    packetPool.release(p);
    TEST_ASSERT_TRUE(node.radio1->isDisabled());
    TEST_ASSERT_FALSE(radioPathService.pathReceives(radioPathService.refFor(1)));

    // At once, not at the next settings change: a reply may already be on its way
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(radioPathService.refFor(1), 0x17)));
    TEST_ASSERT_EQUAL_UINT32(1, node.radio0->sent.size());
    TEST_ASSERT_EQUAL_UINT32(0, node.radio1->sent.size());
    TEST_ASSERT_EQUAL_UINT8(0, radioPathService.radioForPath(radioPathService.refFor(1)));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, node.radio1->abandons, "its queued packets would pin the path table");

    node.radio1->failReconfigure = false;
    const int before = node.radio1->reconfigures;
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_EQUAL_INT(before, node.radio1->reconfigures);
    TEST_ASSERT_FALSE(radioPathService.pathReceives(radioPathService.refFor(1)));
}

// ---------------------------------------------------------------- a board whose second chip may be of any type

static std::vector<FakeRadio *> made;
static size_t fittedChip;

// Three drivers, as a board would try them: sub-GHz only, 2.4 GHz only, and both. Only the fitted chip's starts.
static std::unique_ptr<RadioInterface> makeFakeRadio1(uint8_t attempt)
{
    static const bool wide[] = {false, true, true}, sub[] = {true, false, true};
    if (attempt >= 3)
        return nullptr;
    auto *radio = new FakeRadio(wide[attempt], sub[attempt]);
    radio->failInit = attempt != fittedChip;
    made.push_back(radio);
    return std::unique_ptr<RadioInterface>(radio);
}

struct ProbedNode {
    FakeRadio *radio0 = new FakeRadio(false, true);
    MultiRadioInterface radio;
    explicit ProbedNode(size_t fitted)
        : radio((fittedChip = fitted, chipsStarted = 0, made.clear(), prepared(radio0)), makeFakeRadio1)
    {
    }
    static std::unique_ptr<RadioInterface> prepared(FakeRadio *radio0)
    {
        TEST_ASSERT_TRUE(radio0->init());
        return std::unique_ptr<RadioInterface>(radio0);
    }
};

void test_multiRadio_findsTheChipFittedAsRadio1(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    for (size_t fitted : {1, 2}) {
        ProbedNode node(fitted);
        node.radio.startOthers();
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, node.radio0->inits, "radio 0 was running already");
        // Radio 0, then the 2.4 GHz chips up to the fitted one: the sub-GHz chip has no path to start on
        TEST_ASSERT_EQUAL_INT(1 + (int)fitted, chipsStarted);
        TEST_ASSERT_NOT_NULL(node.radio.getRadio(1));
        TEST_ASSERT_EQUAL_PTR(made[fitted], node.radio.getRadio(1));
        TEST_ASSERT_EQUAL_UINT8(1, node.radio.getRadio(1)->getRadioIndex());
        TEST_ASSERT_TRUE(made[fitted]->appliedRef() == radioPathService.refFor(1));
        TEST_ASSERT_TRUE(radioPathService.pathReceives(radioPathService.refFor(1)));
        TEST_ASSERT_EQUAL_PTR_MESSAGE(&node.radio, RadioInterface::active, "pin checks must ask about both radios");
    }
}

// No chip fitted, or none that answers.
void test_multiRadio_radio1NothingAnswersLeavesRadio0Visiting(void)
{
    configureNode(EU868, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
    ProbedNode node(99);
    node.radio.startOthers();
    TEST_ASSERT_NULL(node.radio.getRadio(1));
    const PathRef side = radioPathService.refFor(1);
    TEST_ASSERT_EQUAL_UINT8(0, radioPathService.radioForPath(side));
    TEST_ASSERT_FALSE(radioPathService.pathReceives(side));
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(side, 0x18)));
    TEST_ASSERT_EQUAL_UINT32(1, node.radio0->sent.size());
    const int before = chipsStarted;
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, chipsStarted, "tried once, not on every settings change");
}

// Nothing can be started without a path, so the search waits for one.
void test_multiRadio_radio1IsLookedForWhenAPathAppears(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    moduleConfig.mesh_beacon.broadcast_targets_count = 0;
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    ProbedNode node(1);
    node.radio.startOthers();
    TEST_ASSERT_NULL(node.radio.getRadio(1));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, chipsStarted, "no chip may be started without a path");

    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    node.radio.dropPathWork();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, made[made.size() - 1]->resumes, "the settings change is still going on");
    node.radio.resumePathWork();
    TEST_ASSERT_NOT_NULL(node.radio.getRadio(1));
    TEST_ASSERT_TRUE(radioPathService.pathReceives(radioPathService.refFor(1)));
}

// The fitted chip is 2.4 GHz only and the first path is not. The others are tried and fail; this one must still get its turn.
void test_multiRadio_chipWithoutAPathIsTriedWhenItGetsOne(void)
{
    configureNode(EU868, meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST);
    ProbedNode node(1);
    node.radio.startOthers();
    TEST_ASSERT_NULL(node.radio.getRadio(1));
    TEST_ASSERT_EQUAL_INT(3, chipsStarted);

    node.radio.dropPathWork();
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    node.radio.resumePathWork();
    TEST_ASSERT_NOT_NULL(node.radio.getRadio(1));
    TEST_ASSERT_EQUAL_INT_MESSAGE(4, chipsStarted, "those that did not answer are not tried again");
    TEST_ASSERT_TRUE(radioPathService.pathReceives(radioPathService.refFor(1)));
}

// A driver that gives up on its own has not stopped its packet, and radio 0 may be waiting for the end of it.
void test_multiRadio_radio1GivenUpMidPacketIsStopped(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.radio1->loseChip();
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, node.radio.send(packetOn(radioPathService.refFor(0), 0x47)));
    TEST_ASSERT_EQUAL_INT(1, node.radio1->sleeps);
    TEST_ASSERT_EQUAL_INT(1, node.radio1->abandons);
}

// A settings change may be the first to notice. Standby on a chip that is asleep or dead can assert.
void test_multiRadio_settingsChangeLeavesAFailedRadio1Alone(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.radio1->disable();
    node.radio.dropPathWork();
    TEST_ASSERT_EQUAL_INT(0, node.radio1->drops);
    TEST_ASSERT_EQUAL_INT(1, node.radio1->abandons);
    TEST_ASSERT_EQUAL_INT(1, node.radio0->drops);
}

void test_multiRadio_radio0FailureFailsTheWhole(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    node.radio0->failReconfigure = true;
    const int before = node.radio1->reconfigures;
    TEST_ASSERT_FALSE(node.radio.reconfigure());
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, node.radio1->reconfigures, "the settings did not take, so neither radio moves");
    node.radio.disable();
    TEST_ASSERT_TRUE(node.radio0->isDisabled());
    TEST_ASSERT_TRUE(node.radio1->isDisabled());
    TEST_ASSERT_EQUAL_INT(ERRNO_DISABLED, node.radio.send(packetOn(PathRef{}, 0x13)));
}

// Radio 1 needs no path at boot. It starts when one appears, and goes quiet, not stale, when it is removed.
void test_multiRadio_radio1FollowsTheSettings(void)
{
    configureNode(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST);
    moduleConfig.mesh_beacon.broadcast_targets_count = 0;
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    Node node;
    TEST_ASSERT_TRUE(node.radio.init());
    TEST_ASSERT_EQUAL_INT(0, node.radio1->inits);

    moduleConfig.mesh_beacon.broadcast_targets_count = 1;
    node.radio.dropPathWork();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    TEST_ASSERT_EQUAL_INT(1, node.radio1->inits);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, node.radio1->resumes, "held until the settings change is complete");
    node.radio.resumePathWork();
    TEST_ASSERT_EQUAL_INT(1, node.radio1->resumes);

    moduleConfig.mesh_beacon.broadcast_targets_count = 0;
    node.radio.dropPathWork();
    TEST_ASSERT_TRUE(radioPathService.rebuildFromSettings());
    TEST_ASSERT_TRUE(node.radio.reconfigure());
    node.radio.resumePathWork();
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, node.radio1->resumes, "a radio without a path must not listen");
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
    FakeRadio radio0(false, true), radio1(true, false);
    radio1.setRadioIndex(1);
    TEST_ASSERT_TRUE(radio0.applyForTest());
    TEST_ASSERT_TRUE(radio1.applyForTest());

    meshtastic_MeshPacket *visit = packetOn(radioPathService.refFor(2), 0x21);
    meshtastic_MeshPacket *side = packetOn(radioPathService.refFor(1), 0x22);
    TEST_ASSERT_TRUE(radioPathService.prepareTx(radio0, *visit));
    TEST_ASSERT_TRUE(radio0.appliedRef() == radioPathService.refFor(2));
    TEST_ASSERT_TRUE(radioPathService.prepareTx(radio1, *side));
    TEST_ASSERT_FALSE(radioPathService.txAttemptSwitched(radio1));
    TEST_ASSERT_TRUE(radioPathService.txAttemptSwitched(radio0));
    TEST_ASSERT_TRUE(radioPathService.txAttemptActiveOn(radioPathService.refFor(1)));

    radioPathService.restoreListen(radio1);
    TEST_ASSERT_FALSE(radioPathService.txAttemptActiveOn(radioPathService.refFor(1)));
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.txAttemptActiveOn(radioPathService.refFor(2)), "radio 0 is still sending");
    radioPathService.restoreListen(radio0);
    TEST_ASSERT_TRUE_MESSAGE(radio0.appliedRef() == radioPathService.leadPath(), "radio 0 must come back to its path");
    TEST_ASSERT_TRUE(radio1.appliedRef() == radioPathService.refFor(1));
    packetPool.release(visit);
    packetPool.release(side);
}

void test_pathService_radio1ReturnsToItsOwnHome(void)
{
    const RadioPath paths[3] = {leadPath(), widePath(), pathOf(LORA24, meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST)};
    TEST_ASSERT_TRUE(radioPathService.publish(paths, 3));
    RadioPlacement placement;
    placement.home[1] = 1;
    placement.radioOf[1] = placement.radioOf[2] = 1;
    radioPathService.setPlacement(placement);
    FakeRadio radio1(true, false);
    radio1.setRadioIndex(1);
    TEST_ASSERT_TRUE(radio1.applyForTest());
    meshtastic_MeshPacket *visit = packetOn(radioPathService.refFor(2), 0x23);
    TEST_ASSERT_TRUE(radioPathService.prepareTx(radio1, *visit));
    TEST_ASSERT_TRUE(radio1.appliedRef() == radioPathService.refFor(2));
    radioPathService.restoreListen(radio1);
    TEST_ASSERT_TRUE(radio1.appliedRef() == radioPathService.refFor(1));
    packetPool.release(visit);
}

void test_pathService_receiveMapsAreKeptPerRadio(void)
{
    publishThree();
    const PathRef leadRef = radioPathService.refFor(0), side = radioPathService.refFor(1);
    radioPathService.noteReceivePlacedPaths(&side, 1, 1);
    radioPathService.noteReceivePlacedPaths(&leadRef, 1, 0);
    TEST_ASSERT_TRUE_MESSAGE(radioPathService.pathReceives(side), "radio 0's report erased radio 1's");
    radioPathService.noteReceivePlacedPaths(nullptr, 0, 1);
    TEST_ASSERT_FALSE(radioPathService.pathReceives(side));
}

void test_pathService_receptionNamesItsRadio(void)
{
    publishThree();
    FakeRadio radio1(true, false);
    radio1.setRadioIndex(1);
    TEST_ASSERT_TRUE(radio1.applyForTest());
    RxStatus status;
    status.detectorValid = true;
    status.detector = 0;
    const RxContext rx = RadioPathHooks::captureRx(radio1, status);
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
    static int clock;    // counts events on both chips, to tell which came first
    int lastStandby = 0; // on that clock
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
        lastStandby = ++clock;
        return RADIOLIB_ERR_NONE;
    }
    Module *getMod() override { return nullptr; }
};
int FakeChip::clock;

class AirRadio : public RadioLibInterface
{
  public:
    bool midFrame = false;
    int launches = 0, rxStarts = 0, agcResets = 0, reinits = 0;
    int lastRxStart = 0; // on FakeChip's clock
    bool deaf = false;   // it takes commands, but never starts to receive
    uint32_t frameMs = 10;
    explicit AirRadio(FakeChip *chip) : RadioLibInterface(nullptr, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, chip) {}

    void tuneTo(const RadioPath &path) { applyPathSnapshot(path, PathRef{}); }
    void listen() { startReceive(); }
    bool listening() const { return isReceiving; }
    void runThread() { run(); }
    void finishSend() { completeSending(); }
    bool inFlight() const { return sendingPacket != nullptr; }
    uint32_t patienceMs() { return 4 * maxRxFrameMsec(); } // what a peer waits for us, by the driver's own frame time
    bool idlesPeer() const { return mustIdlePeer(); }
    bool waitsForReinit() const { return setupLost; }
    void noteGoodFrame() { lastRxGoodMs++; }
    void raiseRxDone()
    {
        notify(ISR_RX, true);
        run();
    }
    void giveUp() { RadioInterface::disable(); } // the thread base class has a disable() too
    void raiseTxDone()
    {
        notify(ISR_TX, true);
        run();
    }
    void standBy() // what every driver does before it starts to receive, scan or sleep
    {
        isReceiving = false;
        completeSending();
        RadioLibInterface::setStandby();
    }
    bool resetAGC() override
    {
        agcResets++;
        return true;
    }
    bool recoverChipStateLoss() override
    {
        reinits++;
        return true;
    }
    bool sleep() override
    {
        standBy();
        return true;
    }

    void startReceive() override
    {
        if (holdReceiveForPeer())
            return;
        standBy();
        rxStarts++;
        lastRxStart = ++FakeChip::clock;
        if (deaf)
            rxOffline = true;
        else
            RadioLibInterface::startReceive();
    }
    int16_t launchTransmit(size_t) override
    {
        launches++;
        return RADIOLIB_ERR_NONE;
    }
    bool isActivelyReceiving() override { return midFrame; }
    bool isChannelActive() override
    {
        standBy();
        return false;
    }
    uint32_t getPacketTime(uint32_t, bool) override { return frameMs; }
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

// Radio 1 is built after radio 0 has started. Taking its instance pointer would send radio 0's interrupts to the new one.
void test_radioLib_buildingRadio1LeavesRadio0ItsInterrupts(void)
{
    FakeChip chip0, chip1;
    AirRadio radio0(&chip0);
    RadioLibInterface::buildingRadio1 = true;
    AirRadio radio1(&chip1);
    RadioLibInterface::buildingRadio1 = false;
    TEST_ASSERT_EQUAL_PTR(&radio0, RadioLibInterface::getInstance(0));
    radio1.setRadioIndex(1);
    TEST_ASSERT_EQUAL_PTR(&radio0, RadioLibInterface::getInstance(0));
    TEST_ASSERT_EQUAL_PTR(&radio1, RadioLibInterface::getInstance(1));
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

// At a slow SF four frames outlast any fixed limit, so the wait must add up over looks that each find it still receiving.
void test_airShare_slowPeerThatNeverStopsReceivingIsGivenUpOnToo(void)
{
    Time::setTestMillis(100000);
    Air air(leadPath(), mediumPath());
    air.b.frameMs = 20000;
    air.b.midFrame = true;
    sendAndRun(air.a, 0x3b);
    const uint32_t patience = air.b.patienceMs();
    TEST_ASSERT_GREATER_THAN_UINT32_MESSAGE(60000, patience, "a shorter wait would not test this");
    for (int i = 0; i < 9; i++) {
        Time::advanceTestMillis(patience / 10);
        air.a.runThread();
    }
    TEST_ASSERT_EQUAL_INT(0, air.a.launches);
    Time::advanceTestMillis(patience / 10 + 10);
    air.a.runThread();
    TEST_ASSERT_EQUAL_INT(1, air.a.launches);
    air.a.finishSend();
}

// The peer received, then sent, and is receiving again. Time spent on the first frame must not count against the second.
void test_airShare_waitStartsAgainAfterThePeerHasSent(void)
{
    Time::setTestMillis(100000);
    Air air(leadPath(), mediumPath());
    air.b.frameMs = 5000; // short enough that the wait ends well inside PEER_BUSY_STALE_MS
    air.b.midFrame = true;
    sendAndRun(air.a, 0x3c);
    air.b.midFrame = false;
    sendAndRun(air.b, 0x3d);
    TEST_ASSERT_EQUAL_INT(1, air.b.launches);
    const uint32_t patience = air.b.patienceMs();
    Time::advanceTestMillis(patience * 2 / 3);
    air.a.runThread();
    air.b.finishSend();
    air.b.listen();
    air.b.midFrame = true;
    Time::advanceTestMillis(patience * 2 / 3);
    air.a.runThread();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, air.a.launches, "this frame has only just begun");
    TEST_ASSERT_TRUE(air.a.cancelSending(0x1234, 0x3c));
}

// Frames arriving back to back look like one long reception, but a peer that delivers them has not died.
void test_airShare_waitStartsAgainAfterThePeerDeliversAFrame(void)
{
    Time::setTestMillis(100000);
    Air air(leadPath(), mediumPath());
    air.b.frameMs = 5000; // short enough that the wait ends well inside PEER_BUSY_STALE_MS
    air.b.midFrame = true;
    sendAndRun(air.a, 0x3e);
    const uint32_t patience = air.b.patienceMs();
    Time::advanceTestMillis(patience * 2 / 3);
    air.b.noteGoodFrame();
    air.a.runThread();
    Time::advanceTestMillis(patience * 2 / 3);
    air.a.runThread();
    TEST_ASSERT_EQUAL_INT(0, air.a.launches);
    TEST_ASSERT_TRUE(air.a.cancelSending(0x1234, 0x3e));
}

// Nothing tries a failed radio 1 again until a restart, and the periodic upkeep is what would.
void test_radioLib_upkeepLeavesAFailedRadio1Off(void)
{
    Air air(leadPath(), mediumPath());
    air.b.periodicRadioMaintenance();
    TEST_ASSERT_EQUAL_INT(1, air.b.agcResets);
    air.b.giveUp();
    air.b.periodicRadioMaintenance();
    TEST_ASSERT_EQUAL_INT(1, air.b.agcResets);

    // Radio 0 is all a node may have, and this upkeep is what ends in a reboot if it stays deaf
    air.a.giveUp();
    air.a.periodicRadioMaintenance();
    TEST_ASSERT_EQUAL_INT(1, air.a.agcResets);
}

// No TX_DONE ever comes. The radio that stopped for this packet must not stay stopped with it.
void test_airShare_radio1ThatNeverFinishesSendingIsGivenUp(void)
{
    Time::setTestMillis(100000);
    Air air(leadPath(), mediumPath());
    sendAndRun(air.b, 0x40);
    TEST_ASSERT_FALSE(air.a.listening());
    Time::advanceTestMillis(1000);
    air.b.pollMissedIrqs();
    TEST_ASSERT_TRUE_MESSAGE(air.b.inFlight(), "still within a slow packet's time");
    Time::advanceTestMillis(5000);
    air.b.pollMissedIrqs();
    TEST_ASSERT_FALSE_MESSAGE(air.b.isDisabled(), "once may be a chip that has reset itself");
    TEST_ASSERT_EQUAL_INT(1, air.b.reinits);
    TEST_ASSERT_TRUE(air.a.listening());
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(air.chipB.lastStandby, air.a.lastRxStart, "the transmitter must be off first");
    for (PacketId id : {0x48, 0x49}) {
        Time::advanceTestMillis(31000);
        sendAndRun(air.b, id);
        TEST_ASSERT_TRUE(air.b.inFlight());
        Time::advanceTestMillis(6000);
        air.b.pollMissedIrqs();
    }
    TEST_ASSERT_TRUE(air.b.isDisabled());
    TEST_ASSERT_FALSE_MESSAGE(air.b.inFlight(), "the last packet must be let go of");
    sendAndRun(air.a, 0x41);
    TEST_ASSERT_EQUAL_INT(1, air.a.launches);
    air.a.finishSend();
}

// Two bad packets long ago must not count towards giving up today.
void test_airShare_aPacketThatEndsClearsTheStuckCount(void)
{
    Time::setTestMillis(100000);
    Air air(leadPath(), mediumPath());
    for (PacketId id = 0x50; id < 0x58; id++) {
        sendAndRun(air.b, id);
        TEST_ASSERT_TRUE(air.b.inFlight());
        if (id % 3) {
            Time::advanceTestMillis(37000);
            air.b.pollMissedIrqs();
        } else {
            air.b.raiseTxDone();
        }
    }
    TEST_ASSERT_FALSE(air.b.isDisabled());
}

// Radio 0 is re-initialised instead: without it there is no node.
void test_airShare_radio0ThatNeverFinishesSendingStartsAgain(void)
{
    Time::setTestMillis(100000);
    Air air(leadPath(), mediumPath());
    sendAndRun(air.a, 0x42);
    Time::advanceTestMillis(6000);
    air.a.pollMissedIrqs();
    TEST_ASSERT_FALSE(air.a.isDisabled());
    TEST_ASSERT_FALSE(air.a.inFlight());
    TEST_ASSERT_EQUAL_INT(1, air.a.reinits);
    TEST_ASSERT_TRUE(air.a.listening());
    TEST_ASSERT_TRUE(air.b.listening());
}

// Both sent at once, on different bands. Back in the other's band, this one must wait for that packet to end.
void test_airShare_radioMovingIntoThePeersBandWaitsForItsPacket(void)
{
    Air air(leadPath(), widePath());
    sendAndRun(air.a, 0x43);
    sendAndRun(air.b, 0x44);
    TEST_ASSERT_TRUE(air.a.inFlight());
    TEST_ASSERT_TRUE(air.b.inFlight());
    air.b.tuneTo(mediumPath());
    air.b.finishSend();
    air.b.listen();
    TEST_ASSERT_FALSE(air.b.listening());
    sendAndRun(air.b, 0x45);
    TEST_ASSERT_EQUAL_INT(1, air.b.launches);
    air.a.finishSend();
    TEST_ASSERT_TRUE(air.b.listening());
    TEST_ASSERT_TRUE(air.b.cancelSending(0x1234, 0x45));
}

// A settings change cuts a packet short. Its transmitter must be off before the other radio listens again.
void test_airShare_cutOffPacketIsOffTheAirBeforeThePeerListens(void)
{
    Air air(leadPath(), mediumPath());
    sendAndRun(air.a, 0x46);
    air.a.dropPathWork();
    TEST_ASSERT_TRUE(air.b.listening());
    TEST_ASSERT_GREATER_THAN_INT(air.chipA.lastStandby, air.b.lastRxStart);
}

// It takes every command and never receives. Rebooting would take radio 0 down with it, again and again.
void test_radioLib_deafRadio1IsGivenUpWithoutAReboot(void)
{
    Time::setTestMillis(100000);
    rebootAtMsec = 0;
    Air air(leadPath(), mediumPath());
    air.b.deaf = true;
    air.b.listen();
    for (int i = 0; i < 3; i++) {
        air.b.periodicRadioMaintenance();
        TEST_ASSERT_FALSE(air.b.isDisabled());
        Time::advanceTestMillis(31000);
    }
    air.b.periodicRadioMaintenance();
    TEST_ASSERT_TRUE(air.b.isDisabled());
    TEST_ASSERT_EQUAL_UINT32(0, rebootAtMsec);
}

// Its last path was removed, so it is in standby on settings nobody uses. The upkeep would start it listening.
void test_radioLib_upkeepLeavesARadio1WithoutAPathInStandby(void)
{
    Air air(leadPath(), mediumPath());
    air.b.dropPathWork();
    const int starts = air.b.rxStarts;
    air.b.pollMissedIrqs();
    air.b.periodicRadioMaintenance();
    TEST_ASSERT_EQUAL_INT(0, air.b.agcResets);
    TEST_ASSERT_EQUAL_INT(starts, air.b.rxStarts);
    TEST_ASSERT_FALSE(air.b.listening());
}

// What a failed radio still holds would pin the path table, and what it still delivers would come from no path.
void test_radioLib_abandonedRadioNeitherSendsNorReceives(void)
{
    Air air(leadPath(), mediumPath());
    meshtastic_MeshPacket *p = packetOn(PathRef{}, 0x3f);
    p->from = 0x1234;
    p->to = NODENUM_BROADCAST;
    TEST_ASSERT_EQUAL_INT(ERRNO_OK, air.b.send(p));
    air.b.abandonWork();
    TEST_ASSERT_FALSE(air.b.findInTxQueue(0x1234, 0x3f));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, air.chipB.standbys, "the chip may no longer answer");
    const int starts = air.b.rxStarts;
    air.b.raiseRxDone();
    TEST_ASSERT_EQUAL_INT(0, air.b.launches);
    TEST_ASSERT_EQUAL_INT_MESSAGE(starts, air.b.rxStarts, "a late interrupt must not start it again");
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

/**
 * Two radios, random events in random order, and three rules that must hold after every one of them:
 * - neither radio is on the air beside the other, or listens beside the other's transmitter, on one band;
 * - a radio that is off, or has no path, neither listens nor sends;
 * - once the events stop and every packet has ended, each radio that is on and has a path is listening. Only a radio 1 that
 *   waits for its re-init gets the upkeep for that: one that is deaf for any other reason must not need it.
 *
 * The faults it guards against need two things in an order nobody thought of: a retune into the other's band in the middle
 * of its packet, a settings change that cuts a packet short, a radio given up while the other waits for it.
 */
class RandomAir
{
  public:
    explicit RandomAir(uint64_t seed) : seed(seed), air(leadPath(), mediumPath()) { rngSeed(seed); }

    /// Why the rules were broken, or an empty string
    std::string run(int events)
    {
        for (int i = 0; i < events; i++) {
            one();
            dropWhatFailed();
            if (air.b.waitsForReinit() && !gotStuck)
                return "radio 1 lost its settings though nothing was wrong with it" + trail();
            gotStuck = gotStuck && !air.b.listening();
            const std::string wrong = rules();
            if (!wrong.empty())
                return wrong + trail();
        }
        settle();
        for (AirRadio *radio : {&air.a, &air.b}) {
            if (on(*radio) && !radio->listening())
                return std::string(name(*radio)) + " is deaf after everything ended" + trail();
            if (radio->inFlight() || radio->packetsInTxQueue())
                return std::string(name(*radio)) + " still holds a packet after everything ended" + trail();
        }
        return rebootAtMsec ? "a reboot was asked for" + trail() : "";
    }
    int launches() const { return air.a.launches + air.b.launches; }
    bool radio1Lasted() const { return !air.b.isDisabled(); }

  private:
    uint64_t seed;
    Air air;
    const bool neverEnds = seed % 4 == 0; // radio 1's packets, so that it is given up
    bool paused[2] = {};
    bool gotStuck = false; // radio 1 had a packet that never ended, and has not listened since
    PacketId nextId = 1;
    std::vector<std::string> events;

    int indexOf(const AirRadio &radio) const { return &radio == &air.b; }
    const char *name(const AirRadio &radio) const { return indexOf(radio) ? "radio 1" : "radio 0"; }
    bool on(const AirRadio &radio) const { return !radio.isDisabled() && !paused[indexOf(radio)]; }
    void note(const AirRadio &radio, const char *what) { events.push_back(std::string(name(radio)) + " " + what); }
    std::string trail() const
    {
        std::string text = " (seed " + std::to_string(seed) + "), after:";
        for (size_t i = events.size() > 12 ? events.size() - 12 : 0; i < events.size(); i++)
            text += "\n  " + events[i];
        return text;
    }
    static RadioPath anyPath()
    {
        switch (rngRange(3)) {
        case 0:
            return leadPath();
        case 1:
            return mediumPath();
        default:
            return widePath();
        }
    }

    void one()
    {
        AirRadio &radio = rngRange(2) ? air.b : air.a;
        Time::advanceTestMillis(rngRange(400));
        switch (rngRange(11)) {
        case 0:
        case 1:
            if (on(radio) && radio.packetsInTxQueue() < 3) {
                note(radio, "gets a packet to send");
                meshtastic_MeshPacket *p = packetOn(PathRef{}, nextId++);
                p->from = 0x1234;
                p->to = NODENUM_BROADCAST;
                (void)radio.send(p);
            }
            break;
        case 2:
        case 3:
        case 4:
            note(radio, "runs its thread");
            radio.runThread();
            break;
        case 5:
        case 6:
            if (radio.inFlight() && !(neverEnds && &radio == &air.b)) {
                note(radio, "ends its packet");
                radio.raiseTxDone();
            }
            break;
        case 7:
            if (radio.listening()) {
                note(radio, radio.midFrame ? "has its frame in" : "starts to receive a frame");
                radio.midFrame = !radio.midFrame;
                if (!radio.midFrame)
                    radio.noteGoodFrame();
            }
            break;
        case 8: // as a visit does, and the way back from one
            if (on(radio) && !radio.inFlight()) {
                note(radio, "retunes");
                radio.standBy();
                radio.midFrame = false;
                radio.tuneTo(anyPath());
                radio.listen();
            }
            break;
        case 9:
            if (radio.isDisabled())
                break;
            note(radio, paused[indexOf(radio)] ? "gets a path" : "is stopped for a settings change");
            if (paused[indexOf(radio)]) {
                radio.tuneTo(anyPath());
                paused[indexOf(radio)] = false;
                radio.resumePathWork();
            } else {
                radio.dropPathWork();
                radio.midFrame = false;
                paused[indexOf(radio)] = true;
            }
            break;
        default: {
            const bool late = !rngRange(8); // long enough for a packet to count as stuck
            note(radio, late ? "gets its upkeep, late" : "gets its upkeep");
            if (late)
                Time::advanceTestMillis(7000);
            const bool sending = radio.inFlight();
            radio.pollMissedIrqs();
            if (&radio == &air.b && sending && !radio.inFlight())
                gotStuck = true;
            radio.periodicRadioMaintenance();
            break;
        }
        }
    }
    void dropWhatFailed() // as MultiRadioInterface does
    {
        if (air.b.isDisabled()) {
            air.b.giveUp();
            air.b.abandonWork();
        }
    }
    std::string rules()
    {
        const bool oneBand = air.a.idlesPeer();
        if (oneBand && air.a.inFlight() && air.b.inFlight())
            return "both radios are sending on one band";
        for (AirRadio *radio : {&air.a, &air.b}) {
            const AirRadio &other = radio == &air.a ? air.b : air.a;
            if (oneBand && radio->inFlight() && other.listening())
                return std::string(name(other)) + " listens beside the other's transmitter";
            if (!on(*radio) && (radio->listening() || radio->inFlight()))
                return std::string(name(*radio)) + " is off or has no path, and is still working";
        }
        return "";
    }
    void settle()
    {
        air.a.midFrame = air.b.midFrame = false;
        for (int i = 0; i < 80; i++) // a re-init can take 40 of these, and then there may be three packets to send
            for (AirRadio *radio : {&air.a, &air.b}) {
                Time::advanceTestMillis(500);
                radio->runThread();
                if (radio->inFlight())
                    radio->raiseTxDone();
                if (i % 10 == 9 && radio->waitsForReinit())
                    radio->periodicRadioMaintenance();
            }
    }
};

void test_airShare_rulesHoldInAnyOrderOfEvents(void)
{
    class NoLog : public Print
    {
        size_t write(uint8_t) override { return 1; }
        size_t write(const uint8_t *, size_t size) override { return size; }
    } noLog;
    console->setDestination(&noLog);
    rebootAtMsec = 0;
    std::string wrong;
    int launches = 0, lasted = 0;
    static constexpr int ORDERS = 300;
    for (int i = 1; i <= ORDERS && wrong.empty(); i++) {
        Time::setTestMillis(100000);
        RandomAir order((uint64_t)i);
        wrong = order.run(400);
        launches += order.launches();
        lasted += order.radio1Lasted();
    }
    console->setDestination(&Serial);
    rebootAtMsec = 0;
    TEST_ASSERT_TRUE_MESSAGE(wrong.empty(), wrong.c_str());
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(ORDERS * 5, launches, "too few packets went out to test anything");
    TEST_ASSERT_GREATER_THAN_INT_MESSAGE(ORDERS / 4, lasted, "radio 1 must last through enough of them");
    TEST_ASSERT_LESS_THAN_INT_MESSAGE(ORDERS, lasted, "and be given up in some");
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_placement_radio1ListensOnTheOtherBand);
    RUN_TEST(test_placement_radio1TakesAnSfTheRadio0CannotHear);
    RUN_TEST(test_placement_sideDetectorLeavesTheRadio1Free);
    RUN_TEST(test_placement_radio1UsesItsOwnSideDetectors);
    RUN_TEST(test_placement_withoutARadio1EverythingIsTheRadio0s);
    RUN_TEST(test_placement_radio1StaysOffWhenItCanCarryNothing);
    RUN_TEST(test_placement_visitsGoToTheRadioWithoutTheLeadPath);
    RUN_TEST(test_placement_transmitOnlyPathIsNeverAHome);
    RUN_TEST(test_placement_homeIsNeverAPathTheListenSetRefuses);
    RUN_TEST(test_placement_pathTheRadio0AlreadyHearsNeedsNoRadio1);
    RUN_TEST(test_multiRadio_beaconTargetBecomesTheRadio1sHome);
    RUN_TEST(test_multiRadio_sendsOnTheRadioThatServesThePath);
    RUN_TEST(test_multiRadio_cancelReachesOneRadioByPathAndBothWithout);
    RUN_TEST(test_multiRadio_queueStatusIsTheFullerRadios);
    RUN_TEST(test_multiRadio_failedRadio1LeavesTheRadio0Running);
    RUN_TEST(test_multiRadio_worksWithoutARadio1);
    RUN_TEST(test_multiRadio_radio1FailingLaterIsDisabled);
    RUN_TEST(test_multiRadio_radioThatGaveUpLosesItsPaths);
    RUN_TEST(test_multiRadio_findsTheChipFittedAsRadio1);
    RUN_TEST(test_multiRadio_radio1NothingAnswersLeavesRadio0Visiting);
    RUN_TEST(test_multiRadio_radio1IsLookedForWhenAPathAppears);
    RUN_TEST(test_multiRadio_settingsChangeLeavesAFailedRadio1Alone);
    RUN_TEST(test_multiRadio_radio0FailureFailsTheWhole);
    RUN_TEST(test_multiRadio_radio1FollowsTheSettings);
    RUN_TEST(test_pathService_oneRadiosAttemptDoesNotStrandTheOther);
    RUN_TEST(test_pathService_radio1ReturnsToItsOwnHome);
    RUN_TEST(test_pathService_receiveMapsAreKeptPerRadio);
    RUN_TEST(test_pathService_receptionNamesItsRadio);
    RUN_TEST(test_airShare_sameBandPeerIsDeafOnlyWhileWeTransmit);
    RUN_TEST(test_radioLib_buildingRadio1LeavesRadio0ItsInterrupts);
    RUN_TEST(test_airShare_waitsForAFrameThePeerIsReceiving);
    RUN_TEST(test_airShare_waitsForAFrameThePeerHasNotReadOut);
    RUN_TEST(test_airShare_peerThatNeverStopsReceivingIsNotWaitedForForever);
    RUN_TEST(test_airShare_slowPeerThatNeverStopsReceivingIsGivenUpOnToo);
    RUN_TEST(test_airShare_waitStartsAgainAfterThePeerHasSent);
    RUN_TEST(test_airShare_waitStartsAgainAfterThePeerDeliversAFrame);
    RUN_TEST(test_radioLib_upkeepLeavesAFailedRadio1Off);
    RUN_TEST(test_radioLib_abandonedRadioNeitherSendsNorReceives);
    RUN_TEST(test_airShare_radio1ThatNeverFinishesSendingIsGivenUp);
    RUN_TEST(test_airShare_aPacketThatEndsClearsTheStuckCount);
    RUN_TEST(test_airShare_radio0ThatNeverFinishesSendingStartsAgain);
    RUN_TEST(test_airShare_radioMovingIntoThePeersBandWaitsForItsPacket);
    RUN_TEST(test_airShare_cutOffPacketIsOffTheAirBeforeThePeerListens);
    RUN_TEST(test_radioLib_deafRadio1IsGivenUpWithoutAReboot);
    RUN_TEST(test_radioLib_upkeepLeavesARadio1WithoutAPathInStandby);
    RUN_TEST(test_multiRadio_chipWithoutAPathIsTriedWhenItGetsOne);
    RUN_TEST(test_multiRadio_radio1GivenUpMidPacketIsStopped);
    RUN_TEST(test_airShare_endOfTransmissionLeavesAPausedPeerStopped);
    RUN_TEST(test_airShare_sameBandRadiosTakeTurns);
    RUN_TEST(test_airShare_otherBandRadiosSendAtOnce);
    RUN_TEST(test_airShare_sharedPaTakesTurnsOnAnyBand);
    RUN_TEST(test_airShare_rulesHoldInAnyOrderOfEvents);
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
