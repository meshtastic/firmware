// PositionModule's broadcast-policy and conversion helpers (src/modules/PositionModule.cpp):
// positionWithinPrecisionCell(), effectiveBroadcastIntervalMs(), shouldSendPositionToPhone(),
// copyAltitudeFields(), groundSpeedKmhToCmPerSec() and allocAtakPli()'s speed field, and when allocPositionPacket()
// lets a TAK Tracker send its PLI.
//
// Why: these decide how often a node sends its position and what the payload carries.
// Regression guarded: jitter inside the precision cell counted as movement, the stationary
// interval floor not applied, the phone cadence ignored or broken by millis() rollover,
// altitude presence lost, and ground speed sent in the wrong unit.
//
// Also the periodic broadcast gate: runOnce() and trySmartBroadcast() (reached through
// handleNewPosition()) with positionSharingEnabled(). Since 2.8 position sharing is opt-in per
// channel, so "valid position, no channel with position_precision > 0" is the default state of
// every node with a GPS fix or a fixed position. In that state runOnce() must not call
// sendOurPosition() at all and must log the policy skip once at INFO, not on every 5 s tick;
// leaving lastGpsSend unstamped so a skip never advances the cadence (a node that has not sent yet,
// or whose interval ran out while sharing was off, sends on the first tick after a channel opts in;
// the stationary floor still applies as usual), and leaving currentGeneration alone so that send
// still asks for replies. A real send failure (the
// router refusing the packet) is not a policy skip and keeps retrying on every tick.
// Regression guarded: the skip line on every tick (7,418 lines in 10.5 h on a field node),
// sendOurPosition() being attempted with nothing to send on, a skip stamping the cadence or
// consuming the channel change, the notice never coming back after sharing is switched on and off
// again (including when the on period only ever saw busy-channel ticks or a direct
// sendOurPosition() from AdminModule), a router refusal being treated as sent, and a node with LoRa TX off publishing its
// position to MQTT every 5 s because the disabled radio's answer counted as a refusal. The log lines are read through
// console->setDestination() at the info log level; sends are what the router was handed.
//
// Also allocReply() on a TAK tracker: it answers no position request (see the tests' own comment).

#include "FSCommon.h"
#include "MeshTypes.h"
#include "TestUtil.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "mesh/Channels.h"
#include "mesh/NodeDB.h"
#include "mesh/RadioInterface.h"
#include "mesh/Router.h"
#include "mesh/TransmitHistory.h"
#include "mesh/generated/meshtastic/atak.pb.h"
#include "modules/PositionModule.h"
#include "modules/RoutingModule.h"
#include "support/MockMeshService.h"
#include <cstring>
#include <memory>
#include <string>
#include <unity.h>
#include <vector>
#if ARCH_PORTDUINO
#include "platform/portduino/PortduinoGlue.h"
#endif

// These exercise PositionModule's pure broadcast-policy helpers (stationary detection and the
// interval floor). They take plain values, so no device globals or fake clock are needed.

// Coordinates sharing the top `precision` bits land in the same grid cell.
static void test_withinPrecisionCell_jitterStaysInCell()
{
    // At precision 16 the top 16 bits define the cell; the low 16 bits are GPS jitter.
    TEST_ASSERT_TRUE(PositionModule::positionWithinPrecisionCell(0x12340000, 0x22340000, 0x1234ABCD, 0x2234EF01, 16));
}

static void test_withinPrecisionCell_movingLatLeavesCell()
{
    TEST_ASSERT_FALSE(PositionModule::positionWithinPrecisionCell(0x12340000, 0x22340000, 0x12350000, 0x22340000, 16));
}

static void test_withinPrecisionCell_movingLonLeavesCell()
{
    TEST_ASSERT_FALSE(PositionModule::positionWithinPrecisionCell(0x12340000, 0x22340000, 0x12340000, 0x22350000, 16));
}

// precision 0 means position sharing is off - never treat as stationary/suppressible.
static void test_withinPrecisionCell_zeroPrecisionNeverSuppresses()
{
    TEST_ASSERT_FALSE(PositionModule::positionWithinPrecisionCell(0x12340000, 0x22340000, 0x12340000, 0x22340000, 0));
}

// Full precision (>=32): any difference matters, and identical full-precision coords still aren't
// "stationary" because there's no coarse cell to hold within.
static void test_withinPrecisionCell_fullPrecisionNeverSuppresses()
{
    TEST_ASSERT_FALSE(PositionModule::positionWithinPrecisionCell(0x12340000, 0x22340000, 0x12340000, 0x22340000, 32));
}

static void test_effectiveInterval_stationaryRaisesToFloor()
{
    TEST_ASSERT_EQUAL_UINT32(43200000U, PositionModule::effectiveBroadcastIntervalMs(60000U, true, 43200000U));
}

static void test_effectiveInterval_movingKeepsConfigured()
{
    TEST_ASSERT_EQUAL_UINT32(60000U, PositionModule::effectiveBroadcastIntervalMs(60000U, false, 43200000U));
}

// A configured interval already longer than the floor is never shortened.
static void test_effectiveInterval_longConfiguredWinsOverFloor()
{
    TEST_ASSERT_EQUAL_UINT32(50000000U, PositionModule::effectiveBroadcastIntervalMs(50000000U, true, 43200000U));
}

static void test_effectiveInterval_zeroFloorIsNoOp()
{
    TEST_ASSERT_EQUAL_UINT32(60000U, PositionModule::effectiveBroadcastIntervalMs(60000U, true, 0U));
}

// Local phone/UI play: positions are opt-in on the mesh, but our own position still streams to
// the connected phone at a fixed cadence (mirroring telemetry's local delivery).

// A never-sent state streams immediately once a valid position exists, regardless of the clock.
static void test_sendToPhone_firstSendIsImmediate()
{
    TEST_ASSERT_TRUE(PositionModule::shouldSendPositionToPhone(true, true, false, 5000U, 0U, 60000U));
    TEST_ASSERT_TRUE(PositionModule::shouldSendPositionToPhone(true, true, false, 0U, 0U, 60000U));
}

static void test_sendToPhone_holdsUntilCadenceElapses()
{
    TEST_ASSERT_FALSE(PositionModule::shouldSendPositionToPhone(true, true, true, 59999U, 1U, 60000U));
}

static void test_sendToPhone_sendsWhenCadenceElapses()
{
    TEST_ASSERT_TRUE(PositionModule::shouldSendPositionToPhone(true, true, true, 60001U, 1U, 60000U));
}

// No valid local position yet (e.g. GPS has no fix since boot): nothing to stream.
static void test_sendToPhone_requiresValidPosition()
{
    TEST_ASSERT_FALSE(PositionModule::shouldSendPositionToPhone(false, true, true, 60001U, 1U, 60000U));
}

// A backed-up toPhone queue means no client is draining it; don't pile on.
static void test_sendToPhone_requiresIdlePhoneQueue()
{
    TEST_ASSERT_FALSE(PositionModule::shouldSendPositionToPhone(true, false, true, 60001U, 1U, 60000U));
}

// millis() rollover: unsigned subtraction keeps the elapsed math correct across the wrap.
static void test_sendToPhone_survivesMillisRollover()
{
    constexpr uint32_t lastSent = UINT32_MAX - 29999U; // exactly 30,000 ms before the wrap to 0
    // "now" 40s after the wrap: 70,000 ms elapsed >= the 60s cadence, so it sends.
    TEST_ASSERT_TRUE(PositionModule::shouldSendPositionToPhone(true, true, true, 40000U, lastSent, 60000U));
    // "now" 10s after the wrap: only 40,000 ms elapsed, still held.
    TEST_ASSERT_FALSE(PositionModule::shouldSendPositionToPhone(true, true, true, 10000U, lastSent, 60000U));
}

// Regression: a send stamped at millis()==0 must still hold the cadence - the never-sent state
// is the everSentToPhone flag, not a lastSentMs==0 sentinel.
static void test_sendToPhone_sentAtTimeZeroStillHoldsCadence()
{
    TEST_ASSERT_FALSE(PositionModule::shouldSendPositionToPhone(true, true, true, 30000U, 0U, 60000U));
    TEST_ASSERT_TRUE(PositionModule::shouldSendPositionToPhone(true, true, true, 60000U, 0U, 60000U));
}

// copyAltitudeFields() carries each altitude field's presence from localPosition into the broadcast.
// A phone that sends a fix without an altitude, or a GGA with an empty altitude field, leaves the
// field absent; forcing presence on broadcast that as a reading of 0 m.
static constexpr uint32_t kAltMsl = meshtastic_Config_PositionConfig_PositionFlags_ALTITUDE |
                                    meshtastic_Config_PositionConfig_PositionFlags_ALTITUDE_MSL |
                                    meshtastic_Config_PositionConfig_PositionFlags_GEOIDAL_SEPARATION;
static constexpr uint32_t kAltHae =
    meshtastic_Config_PositionConfig_PositionFlags_ALTITUDE | meshtastic_Config_PositionConfig_PositionFlags_GEOIDAL_SEPARATION;

static void test_copyAltitude_absentStaysAbsent()
{
    const meshtastic_Position from = meshtastic_Position_init_default;
    meshtastic_Position msl = meshtastic_Position_init_default;
    meshtastic_Position hae = meshtastic_Position_init_default;
    PositionModule::copyAltitudeFields(msl, from, kAltMsl);
    PositionModule::copyAltitudeFields(hae, from, kAltHae);
    TEST_ASSERT_FALSE(msl.has_altitude);
    TEST_ASSERT_FALSE(msl.has_altitude_geoidal_separation);
    TEST_ASSERT_FALSE(hae.has_altitude_hae);
}

// 0 m is a reading: presence, not the value, decides whether it goes out.
static void test_copyAltitude_presentZeroStaysPresent()
{
    meshtastic_Position from = meshtastic_Position_init_default;
    from.has_altitude = true;
    meshtastic_Position to = meshtastic_Position_init_default;
    PositionModule::copyAltitudeFields(to, from, kAltMsl);
    TEST_ASSERT_TRUE(to.has_altitude);
    TEST_ASSERT_EQUAL_INT32(0, to.altitude);
}

static void test_copyAltitude_flagsPickMslOrHae()
{
    meshtastic_Position from = meshtastic_Position_init_default;
    from.has_altitude = true;
    from.altitude = 545;
    from.has_altitude_hae = true;
    from.altitude_hae = 591;
    from.has_altitude_geoidal_separation = true;
    from.altitude_geoidal_separation = 46;

    meshtastic_Position msl = meshtastic_Position_init_default;
    PositionModule::copyAltitudeFields(msl, from, kAltMsl);
    TEST_ASSERT_TRUE(msl.has_altitude);
    TEST_ASSERT_EQUAL_INT32(545, msl.altitude);
    TEST_ASSERT_FALSE(msl.has_altitude_hae);
    TEST_ASSERT_EQUAL_INT32(46, msl.altitude_geoidal_separation);

    meshtastic_Position hae = meshtastic_Position_init_default;
    PositionModule::copyAltitudeFields(hae, from, kAltHae);
    TEST_ASSERT_FALSE(hae.has_altitude);
    TEST_ASSERT_TRUE(hae.has_altitude_hae);
    TEST_ASSERT_EQUAL_INT32(591, hae.altitude_hae);
}

static void test_copyAltitude_noAltitudeFlagCopiesNothing()
{
    meshtastic_Position from = meshtastic_Position_init_default;
    from.has_altitude = true;
    from.altitude = 545;
    meshtastic_Position to = meshtastic_Position_init_default;
    PositionModule::copyAltitudeFields(to, from, meshtastic_Config_PositionConfig_PositionFlags_ALTITUDE_MSL);
    TEST_ASSERT_FALSE(to.has_altitude);
}

// groundSpeedKmhToCmPerSec() in src/modules/PositionModule.cpp feeds TAKPacketV2.speed in allocAtakPli().
// Position.ground_speed is km/h (GPS.cpp stores reader.speed.kmph()) and TAKPacketV2.speed is cm/s
// (atak.proto; TAKPacket-SDK divides by 100 to write CoT <track speed> in m/s). Guards against the raw
// km/h value landing in the cm/s field again, which a cm/s decoder reads as ~28x too slow.

static void test_groundSpeedKmhToCmPerSec_zeroStaysZero()
{
    TEST_ASSERT_EQUAL_UINT32(0U, PositionModule::groundSpeedKmhToCmPerSec(0U));
}

static void test_groundSpeedKmhToCmPerSec_exactMultiples()
{
    TEST_ASSERT_EQUAL_UINT32(250U, PositionModule::groundSpeedKmhToCmPerSec(9U));
    TEST_ASSERT_EQUAL_UINT32(1000U, PositionModule::groundSpeedKmhToCmPerSec(36U));
}

// 1 km/h is 27.78 cm/s and 100 km/h is 2777.78 cm/s: round to nearest, not truncate.
static void test_groundSpeedKmhToCmPerSec_roundsToNearest()
{
    TEST_ASSERT_EQUAL_UINT32(28U, PositionModule::groundSpeedKmhToCmPerSec(1U));
    TEST_ASSERT_EQUAL_UINT32(2778U, PositionModule::groundSpeedKmhToCmPerSec(100U));
}

// kmh * 250 overflows 32 bits above ~17M km/h; the result saturates instead of wrapping.
static void test_groundSpeedKmhToCmPerSec_saturatesAtMax()
{
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, PositionModule::groundSpeedKmhToCmPerSec(UINT32_MAX));
}

// The PLI itself: allocAtakPli() must put the converted value in TAKPacketV2.speed. The helper tests
// above would still pass with the raw km/h copied into the field, so this one decodes the packet.
class AtakPliProbe : public PositionModule
{
  public:
    using PositionModule::allocAtakPli;
};

static void test_allocAtakPli_speedIsCmPerSec()
{
    NodeDB *savedNodeDB = nodeDB;
    Router *savedRouter = router;
    meshtastic_LocalConfig savedConfig = config;
    meshtastic_LocalModuleConfig savedModuleConfig = moduleConfig;
    meshtastic_User savedOwner = owner;
    meshtastic_MyNodeInfo savedMyNodeInfo = myNodeInfo;
    meshtastic_Position savedLocalPosition = localPosition;

    nodeDB = new NodeDB(); // its constructor loads the globals, so they are set afterwards
    router = new Router();
    memset(&config, 0, sizeof(config));
    memset(&moduleConfig, 0, sizeof(moduleConfig));
    memset(&owner, 0, sizeof(owner));
    memset(&myNodeInfo, 0, sizeof(myNodeInfo));
    myNodeInfo.my_node_num = 0x11111111;
    localPosition = meshtastic_Position_init_zero;
    localPosition.has_ground_speed = true;
    localPosition.ground_speed = 100; // km/h
    AtakPliProbe *probe = new AtakPliProbe();

    meshtastic_MeshPacket *mp = probe->allocAtakPli();
    meshtastic_TAKPacketV2 tak = meshtastic_TAKPacketV2_init_zero;
    bool decoded = false;
    meshtastic_PortNum portnum = meshtastic_PortNum_UNKNOWN_APP;
    uint8_t flags = 0;
    if (mp) {
        portnum = mp->decoded.portnum;
        flags = mp->decoded.payload.bytes[0];
        decoded =
            pb_decode_from_bytes(mp->decoded.payload.bytes + 1, mp->decoded.payload.size - 1, &meshtastic_TAKPacketV2_msg, &tak);
        packetPool.release(mp);
    }

    // Globals are restored before asserting: a failed assertion longjmps past anything after it.
    delete probe;
    delete router;
    delete nodeDB;
    nodeDB = savedNodeDB;
    router = savedRouter;
    config = savedConfig;
    moduleConfig = savedModuleConfig;
    owner = savedOwner;
    myNodeInfo = savedMyNodeInfo;
    localPosition = savedLocalPosition;

    TEST_ASSERT_NOT_NULL(mp);
    TEST_ASSERT_EQUAL(meshtastic_PortNum_ATAK_PLUGIN_V2, portnum);
    TEST_ASSERT_EQUAL_HEX8(0xFF, flags);
    TEST_ASSERT_TRUE(decoded);
    TEST_ASSERT_EQUAL_UINT32(2778U, tak.speed); // 100 km/h in cm/s, not the raw 100
}

// ---------------------------------------------------------------------------
// Broadcast gate fixture: a module with a valid local position, one private channel, a router that
// records what it is handed, and the console captured. Each gate test installs it first; tearDown removes
// it, so a failed assertion still restores the globals. Scoped to those tests because every NodeDB
// construction persists the node DB, and the helper tests above have no use for one.
// ---------------------------------------------------------------------------
namespace
{

constexpr NodeNum kLocalNode = 0x11111111;
constexpr uint32_t kClockBaseMs = 60 * 60 * 1000;           // an hour in, past the smart-broadcast minimum interval
constexpr uint32_t kTickMs = 5000;                          // RUNONCE_INTERVAL
constexpr uint32_t kPastEveryIntervalMs = 25 * 3600 * 1000; // past the configured interval and the stationary floor
constexpr int kTicks = 20;
constexpr const char *kPolicySkipLine = "Position broadcasts off";                    // runOnce()'s one-time notice
constexpr const char *kAttemptSkipLine = "position sharing disabled on all channels"; // inside sendOurPosition()

class PositionModuleTestShim : public PositionModule
{
  public:
    using PositionModule::runOnce;
    bool requestIgnored() const { return ignoreRequest; }
};

class GateNodeDB : public NodeDB
{
  public:
    void addLocalNode()
    {
        meshtastic_NodeInfoLite node = meshtastic_NodeInfoLite_init_zero;
        node.num = kLocalNode;
        testNodes.clear();
        testNodes.push_back(node);
        meshNodes = &testNodes;
        numMeshNodes = testNodes.size();
    }

  private:
    std::vector<meshtastic_NodeInfoLite> testNodes;
};

class StubRadioInterface : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t, bool = false) override { return 100; }
};

class RecordingRouter : public Router
{
  public:
    RecordingRouter() { addInterface(std::unique_ptr<RadioInterface>(new StubRadioInterface())); }

    ~RecordingRouter()
    {
        for (auto *p : queued)
            packetPool.release(p);
    }

    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        sentPackets.push_back(*p);
        // An accepted packet sits in the TX queue, and sendToMesh() still copies it for the phone afterwards,
        // so hold it until teardown. SHOULD_RELEASE leaves it to the caller; any other failure frees it here.
        if (sendResult == ERRNO_OK)
            queued.push_back(p);
        else if (sendResult != ERRNO_SHOULD_RELEASE)
            packetPool.release(p);
        return sendResult;
    }

    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override { packetPool.release(p); }

    ErrorCode sendResult = ERRNO_OK;
    std::vector<meshtastic_MeshPacket> sentPackets;

  private:
    std::vector<meshtastic_MeshPacket *> queued;
};

class RecordingPrint : public Print
{
  public:
    size_t write(uint8_t value) override
    {
        output.push_back(static_cast<char>(value));
        return 1;
    }
    std::string output;
};

struct SavedGlobals {
    meshtastic_LocalConfig config;
    meshtastic_LocalModuleConfig moduleConfig;
    meshtastic_ChannelFile channelFile;
    meshtastic_User owner;
    meshtastic_MyNodeInfo myNodeInfo;
    meshtastic_Position localPosition;
    NodeDB *nodeDB;
    Router *router;
    MeshService *service;
    RoutingModule *routingModule;
    AirTime *airTime;
    TransmitHistory *transmitHistory;
    uint32_t radioGeneration;
#if ARCH_PORTDUINO
    portduino_log_level logLevel;
#endif
};

SavedGlobals saved;
GateNodeDB *gateNodeDB = nullptr;
RecordingRouter *gateRouter = nullptr;
MockMeshService *gateService = nullptr;
RoutingModule *gateRouting = nullptr; // setReplyTo() asks it for the response hop limit
AirTime *gateAirTime = nullptr;
PositionModuleTestShim *gateModule = nullptr;
RecordingPrint gateLog;
bool gateFixtureInstalled = false;

void setPositionSharing(bool on)
{
    meshtastic_Channel &primary = channelFile.channels[0];
    primary.settings.has_module_settings = on;
    primary.settings.module_settings.position_precision = on ? 32 : 0;
    channels.onConfigChanged();
}

void installGateFixture()
{
    gateFixtureInstalled = true;
    saved.config = config;
    saved.moduleConfig = moduleConfig;
    saved.channelFile = channelFile;
    saved.owner = owner;
    saved.myNodeInfo = myNodeInfo;
    saved.localPosition = localPosition;
    saved.nodeDB = nodeDB;
    saved.router = router;
    saved.service = service;
    saved.routingModule = routingModule;
    saved.airTime = airTime;
    saved.transmitHistory = transmitHistory;
    saved.radioGeneration = radioGeneration;
#if ARCH_PORTDUINO
    saved.logLevel = portduino_config.logoutputlevel;
#endif

    Time::resetMonotonicForTests();
    Time::setTestMillis(kClockBaseMs);

    // Start each gate test from an empty node DB. The constructor otherwise reloads the nodes.proto the previous
    // test saved, and the node list grows across the suite until it spills to the warm tier. The global
    // nodeDatabase outlives each NodeDB and loadProto() leaves it untouched when the file is missing, so clear it too.
    FSCom.remove(nodeDatabaseFileName);
    FSCom.remove("/prefs/warm.dat");
    nodeDatabase.nodes.clear();
    gateNodeDB = new GateNodeDB(); // its constructor loads the globals, so they are set afterwards
    nodeDB = gateNodeDB;
    memset(&config, 0, sizeof(config));
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    memset(&moduleConfig, 0, sizeof(moduleConfig));
    memset(&owner, 0, sizeof(owner));
    memset(&myNodeInfo, 0, sizeof(myNodeInfo));
    myNodeInfo.my_node_num = kLocalNode;

    // One private PRIMARY channel (32-byte key, so precision is not clamped), sharing off as on a default 2.8 node.
    memset(&channelFile, 0, sizeof(channelFile));
    channelFile.channels_count = 1;
    meshtastic_Channel &primary = channelFile.channels[0];
    primary.index = 0;
    primary.role = meshtastic_Channel_Role_PRIMARY;
    primary.has_settings = true;
    strncpy(primary.settings.name, "gate", sizeof(primary.settings.name) - 1);
    primary.settings.psk.size = 32;
    for (size_t i = 0; i < primary.settings.psk.size; ++i)
        primary.settings.psk.bytes[i] = static_cast<uint8_t>(0x80 + i);
    setPositionSharing(false);

    gateAirTime = new AirTime();
    airTime = gateAirTime;
    gateService = new MockMeshService();
    service = gateService;
    gateRouter = new RecordingRouter();
    router = gateRouter;
    gateRouting = new RoutingModule();
    routingModule = gateRouting;
    transmitHistory = nullptr; // nothing restored into lastGpsSend, nothing persisted
    radioGeneration = 1;       // a pending channel change: the first send must ask for replies

    gateNodeDB->addLocalNode();
    meshtastic_Position fix = meshtastic_Position_init_zero;
    fix.has_latitude_i = true;
    fix.latitude_i = 407825770;
    fix.has_longitude_i = true;
    fix.longitude_i = -1192084390;
    fix.location_source = meshtastic_Position_LocSource_LOC_INTERNAL;
    gateNodeDB->updatePosition(kLocalNode, fix, RX_SRC_LOCAL); // localPosition and our own satellite entry

    gateModule = new PositionModuleTestShim();

#if ARCH_PORTDUINO
    portduino_config.logoutputlevel = level_info; // the shipping default: DEBUG is not what an operator sees
#endif
    gateLog.output.clear();
    console->setDestination(&gateLog);
}

void removeGateFixture()
{
    if (!gateFixtureInstalled)
        return;
    gateFixtureInstalled = false;
    console->setDestination(&Serial);
#if ARCH_PORTDUINO
    portduino_config.logoutputlevel = saved.logLevel;
#endif

    delete gateModule;
    gateModule = nullptr;

    // sendToMesh() and the phone stream queue packets and queue statuses nothing drains here.
    while (auto *status = gateService->getQueueStatusForPhone())
        gateService->releaseQueueStatusToPool(status);
    while (auto *packet = gateService->getForPhone())
        gateService->releaseToPool(packet);

    routingModule = saved.routingModule;
    delete gateRouting;
    gateRouting = nullptr;
    service = saved.service;
    delete gateService;
    gateService = nullptr;
    router = saved.router;
    delete gateRouter;
    gateRouter = nullptr;
    airTime = saved.airTime;
    delete gateAirTime;
    gateAirTime = nullptr;

    nodeDB = saved.nodeDB;
    delete gateNodeDB;
    gateNodeDB = nullptr;

    config = saved.config;
    moduleConfig = saved.moduleConfig;
    channelFile = saved.channelFile;
    owner = saved.owner;
    myNodeInfo = saved.myNodeInfo;
    localPosition = saved.localPosition;
    transmitHistory = saved.transmitHistory;
    radioGeneration = saved.radioGeneration;
    if (channelFile.channels_count > 0) // the suite starts with none; fixing that up would log an error and invent one
        channels.onConfigChanged();

    Time::useRealClock();
}

void tick(int times = 1)
{
    for (int i = 0; i < times; i++) {
        gateModule->runOnce();
        Time::advanceTestMillis(kTickMs);
    }
}

size_t positionSends()
{
    size_t n = 0;
    for (const auto &p : gateRouter->sentPackets)
        if (p.decoded.portnum == meshtastic_PortNum_POSITION_APP)
            n++;
    return n;
}

size_t logLinesContaining(const char *needle)
{
    size_t n = 0;
    for (size_t pos = gateLog.output.find(needle); pos != std::string::npos; pos = gateLog.output.find(needle, pos + 1))
        n++;
    return n;
}

} // namespace

// The field symptom: valid position, no channel opted in, many ticks. Nothing reaches the router, sendOurPosition()
// is never entered (its own skip line would show it), and the policy notice appears once at the info level.
static void test_runOnce_sharingOff_skipsQuietlyAfterOneNotice()
{
    installGateFixture();
    tick(kTicks);

    TEST_ASSERT_EQUAL_UINT32(0, positionSends());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, logLinesContaining(kAttemptSkipLine), "sendOurPosition() was attempted");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, logLinesContaining(kPolicySkipLine), "policy notice must be logged once, at INFO");
}

// The skips must not stamp lastGpsSend or consume the channel change: the tick right after a channel opts in sends,
// and that send still asks for replies because radioGeneration moved and nothing has gone out since.
static void test_runOnce_optInAfterSkips_nextTickSendsWithReplies()
{
    installGateFixture();
    tick(kTicks);
    TEST_ASSERT_EQUAL_UINT32(0, positionSends());

    setPositionSharing(true);
    tick();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, positionSends(), "first tick after opt-in must send");
    const meshtastic_MeshPacket &sent = gateRouter->sentPackets.back();
    TEST_ASSERT_TRUE_MESSAGE(sent.decoded.want_response, "a skip consumed the pending channel change");
}

// On -> off re-arms the notice: it appears once more when the interval next elapses with sharing off, then stays quiet.
static void test_runOnce_sharingOnThenOff_noticeReturnsOnce()
{
    installGateFixture();
    tick(kTicks);
    TEST_ASSERT_EQUAL_UINT32(1, logLinesContaining(kPolicySkipLine));

    setPositionSharing(true);
    tick();
    TEST_ASSERT_EQUAL_UINT32(1, positionSends());

    setPositionSharing(false);
    Time::advanceTestMillis(kPastEveryIntervalMs);
    tick(kTicks);

    TEST_ASSERT_EQUAL_UINT32(1, positionSends());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, logLinesContaining(kAttemptSkipLine), "sendOurPosition() was attempted");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, logLinesContaining(kPolicySkipLine), "notice must return once after on -> off");
}

// The on -> off re-arm must not depend on the gate seeing sharing on. Here every tick while sharing is on is cut short
// by the channel-utilization check, so the gate never runs; the notice must still come back once sharing goes off.
static void test_runOnce_sharingOnOnlyWhileChannelBusy_noticeStillReturns()
{
    installGateFixture();
    tick(kTicks);
    TEST_ASSERT_EQUAL_UINT32(1, logLinesContaining(kPolicySkipLine));

    setPositionSharing(true);
    gateAirTime->logAirtime(RX_ALL_LOG, 40 * 1000); // 40 s busy in the 60 s window: over both thresholds
    tick();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, positionSends(), "the busy channel must have cut the tick short");

    setPositionSharing(false);
    Time::advanceTestMillis(kPastEveryIntervalMs); // the busy window decays
    tick(kTicks);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, logLinesContaining(kPolicySkipLine), "notice must return after on -> off");
}

// AdminModule's set_fixed_position calls sendOurPosition() directly, bypassing the runOnce() gate. A send there finds
// sharing on, so it must re-arm the notice just as the gate would.
static void test_directSendWhileSharing_reArmsNotice()
{
    installGateFixture();
    tick(kTicks);
    TEST_ASSERT_EQUAL_UINT32(1, logLinesContaining(kPolicySkipLine));

    setPositionSharing(true);
    TEST_ASSERT_TRUE(gateModule->sendOurPosition());
    setPositionSharing(false);
    tick(kTicks);

    TEST_ASSERT_EQUAL_UINT32(1, positionSends());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, logLinesContaining(kPolicySkipLine), "notice must return after on -> off");
}

// A router refusal is a real failure, not a policy skip: lastGpsSend stays unstamped, so every tick retries, and the
// first accepted send stamps the cadence so the ticks after it are quiet.
static void test_runOnce_routerRefusal_retriesEveryTick()
{
    installGateFixture();
    setPositionSharing(true);
    gateRouter->sendResult = ERRNO_UNKNOWN;
    tick(kTicks);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(kTicks, positionSends(), "a refused send must be retried on the next tick");
    TEST_ASSERT_EQUAL_UINT32(0, logLinesContaining(kPolicySkipLine));

    gateRouter->sendResult = ERRNO_OK;
    tick(kTicks);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(kTicks + 1, positionSends(), "an accepted send must stamp the cadence");
}

// With LoRa TX off (tx_enabled false) the radio answers ERRNO_DISABLED, but Router::send() has already handed the packet to
// MQTT and UDP by then. That send must stamp the cadence like an accepted one: otherwise every 5 s tick publishes the
// position again. The next one still goes out once the interval has passed.
static void test_runOnce_radioDisabled_keepsCadence()
{
    installGateFixture();
    setPositionSharing(true);
    gateRouter->sendResult = ERRNO_DISABLED;
    tick(kTicks);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, positionSends(), "a disabled radio must not make every tick publish again");

    Time::advanceTestMillis(kPastEveryIntervalMs);
    tick(kTicks);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, positionSends(), "the next broadcast must follow when the interval has passed");
}

// trySmartBroadcast() gets the same gate, silently: a new fix far from the last broadcast with sharing off neither
// enters sendOurPosition() nor logs. The opt-in half proves the same call does reach a send, so the first half is
// not passing because the smart path bailed out for some other reason.
static void test_trySmartBroadcast_sharingOff_isQuiet()
{
    installGateFixture();
    config.position.position_broadcast_smart_enabled = true;
    for (int i = 0; i < kTicks; i++) {
        gateModule->handleNewPosition();
        Time::advanceTestMillis(kTickMs);
    }

    TEST_ASSERT_EQUAL_UINT32(0, positionSends());
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, logLinesContaining(kAttemptSkipLine), "sendOurPosition() was attempted");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, logLinesContaining(kPolicySkipLine), "the smart path must not log the notice");

    setPositionSharing(true);
    gateModule->handleNewPosition();
    TEST_ASSERT_EQUAL_UINT32(1, positionSends());
}

// allocReply() answering a position request. A TAK tracker would answer with a TAK PLI on ATAK_PLUGIN_V2, which the
// Meshtastic clients that send position requests drop (ATAK itself never sends one), so the reply is airtime nobody
// uses. A TAK tracker answers nothing and marks the request ignored, so MeshModule sends no NAK either. The CLIENT case
// is the control: the same request still gets a POSITION_APP reply, so the check must not match every role.
// Driven through replyOnPositionChannel(), which sets the reply precision from the position channel and calls the
// same allocReply() that MeshModule calls for a want_response request.
//
// Regression guarded: deleting the TAK_TRACKER check sends a PLI; dropping its ignoreRequest leaves the request
// unignored; a check that matched every role fails the CLIENT control.
static void answerPositionRequest()
{
    meshtastic_MeshPacket req = meshtastic_MeshPacket_init_zero;
    req.from = 0x22222222;
    req.to = kLocalNode;
    req.id = 0x5151;
    req.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    req.decoded.portnum = meshtastic_PortNum_POSITION_APP;
    req.decoded.want_response = true;
    gateModule->replyOnPositionChannel(req);
}

static void test_allocReply_takTracker_ignoresPositionRequest()
{
    installGateFixture();
    setPositionSharing(true);
    config.device.role = meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;

    answerPositionRequest();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, gateRouter->sentPackets.size(), "a TAK tracker answered a position request");
    TEST_ASSERT_TRUE_MESSAGE(gateModule->requestIgnored(), "the request was not marked ignored, so MeshModule NAKs it");
}

static void test_allocReply_client_answersPositionRequest()
{
    installGateFixture();
    setPositionSharing(true);

    answerPositionRequest();

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, positionSends(), "a CLIENT stopped answering position requests");
    TEST_ASSERT_EQUAL_UINT32(0x5151, gateRouter->sentPackets[0].decoded.request_id);
    TEST_ASSERT_FALSE(gateModule->requestIgnored());
}

// A TAK Tracker sends its position as a TAK V2 PLI, which has no field to say the fix was coarsened, so ATAK would
// draw a reduced-precision fix as an exact point. So sendOurPosition() lets a TAK Tracker send a PLI only on a channel
// at full precision, which a public key never is (getPositionPrecisionForChannel() caps it); otherwise it sends no PLI
// at all (and no POSITION_APP in its place). The gate is on the mesh send only: the tracker's own phone still gets its
// position. A refusal still arms a power-saving tracker's sleep, which otherwise follows only a send.
// Regression guarded: a PLI built from the exact fix going out on a coarse or publicly-decryptable channel (the
// callsign beside the user's exact location), a private full-precision secondary blocked because the primary is
// public, the full-precision case losing its exact fix, the phone copy refused, and a power-saving tracker kept awake
// with GPS on.
static bool sentTakPli(meshtastic_TAKPacketV2 &tak)
{
    for (const auto &p : gateRouter->sentPackets) {
        if (p.decoded.portnum != meshtastic_PortNum_ATAK_PLUGIN_V2)
            continue;
        const auto &data = p.decoded.payload;
        tak = meshtastic_TAKPacketV2_init_zero;
        return data.size > 1 && data.bytes[0] == 0xff &&
               pb_decode_from_bytes(data.bytes + 1, data.size - 1, &meshtastic_TAKPacketV2_msg, &tak);
    }
    return false;
}

static void setPrimaryPrecision(uint32_t precision)
{
    meshtastic_Channel &primary = channelFile.channels[0];
    primary.settings.has_module_settings = true;
    primary.settings.module_settings.position_precision = precision;
    channels.onConfigChanged();
}

static void usePublicPrimaryKey()
{
    meshtastic_Channel &primary = channelFile.channels[0];
    primary.settings.psk.size = 1;
    primary.settings.psk.bytes[0] = 1; // the default key
    channels.onConfigChanged();
}

// A second private channel at this precision, at index 1.
static void addPrivateSecondary(uint32_t precision)
{
    channelFile.channels_count = 2;
    meshtastic_Channel &secondary = channelFile.channels[1];
    secondary = channelFile.channels[0];
    secondary.index = 1;
    secondary.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(secondary.settings.name, "team", sizeof(secondary.settings.name) - 1);
    secondary.settings.psk.size = 32;
    for (size_t i = 0; i < secondary.settings.psk.size; ++i)
        secondary.settings.psk.bytes[i] = static_cast<uint8_t>(0x40 + i);
    secondary.settings.has_module_settings = true;
    secondary.settings.module_settings.position_precision = precision;
    channels.onConfigChanged();
}

static void installTakTracker()
{
    installGateFixture();
    config.device.role = meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;
}

static void assertNoPositionSent()
{
    meshtastic_TAKPacketV2 tak;
    TEST_ASSERT_FALSE_MESSAGE(sentTakPli(tak), "a TAK Tracker sent a PLI below full precision");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, positionSends(), "a POSITION_APP went out in the PLI's place");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, gateService->notificationCount, "sleep announced without power saving");
}

static void test_takTrackerPli_fullPrecisionPrivateChannel_sendsExactFix()
{
    installTakTracker();
    setPrimaryPrecision(32);
    TEST_ASSERT_TRUE(gateModule->sendOurPosition(NODENUM_BROADCAST, false, 0));
    meshtastic_TAKPacketV2 tak;
    TEST_ASSERT_TRUE_MESSAGE(sentTakPli(tak), "no TAK PLI reached the router");
    TEST_ASSERT_EQUAL_INT32(407825770, tak.latitude_i);
    TEST_ASSERT_EQUAL_INT32(-1192084390, tak.longitude_i);
}

static void test_takTrackerPli_belowFullPrecision_sendsNothing()
{
    installTakTracker();
    setPrimaryPrecision(31);
    TEST_ASSERT_FALSE(gateModule->sendOurPosition(NODENUM_BROADCAST, false, 0));
    assertNoPositionSent();
}

// Configured at full precision, but a public key caps the channel's precision.
static void test_takTrackerPli_publicChannel_sendsNothing()
{
    installTakTracker();
    setPrimaryPrecision(32);
    usePublicPrimaryKey();
    TEST_ASSERT_FALSE(gateModule->sendOurPosition(NODENUM_BROADCAST, false, 0));
    assertNoPositionSent();
}

// Only the channel the PLI goes out on matters: a public primary does not block a private full-precision secondary.
static void test_takTrackerPli_privateSecondaryBesidePublicPrimary_sendsExactFix()
{
    installTakTracker();
    usePublicPrimaryKey();
    addPrivateSecondary(32);
    TEST_ASSERT_TRUE(gateModule->sendOurPosition(NODENUM_BROADCAST, false, 1));
    meshtastic_TAKPacketV2 tak;
    TEST_ASSERT_TRUE_MESSAGE(sentTakPli(tak), "a public primary blocked the private secondary's PLI");
    TEST_ASSERT_EQUAL_INT32(407825770, tak.latitude_i);
}

// The primary is private and at full precision, but a send asked for on another channel goes out at that
// channel's precision.
static void test_takTrackerPli_sendOnCoarserChannel_sendsNothing()
{
    installTakTracker();
    setPrimaryPrecision(32);
    addPrivateSecondary(13);
    TEST_ASSERT_FALSE(gateModule->sendOurPosition(NODENUM_BROADCAST, false, 1));
    assertNoPositionSent();
}

// The phone copy is local and always at full precision, so the mesh gate must not reach it.
static void test_takTrackerPli_belowFullPrecision_phoneStillGetsPosition()
{
    installTakTracker();
    setPrimaryPrecision(31);
    gateModule->runOnce();
    meshtastic_MeshPacket *toPhone = gateService->getForPhone();
    TEST_ASSERT_NOT_NULL_MESSAGE(toPhone, "the tracker's own phone lost its position");
    TEST_ASSERT_EQUAL(meshtastic_PortNum_ATAK_PLUGIN_V2, toPhone->decoded.portnum);
    gateService->releaseToPool(toPhone);
    meshtastic_TAKPacketV2 tak;
    TEST_ASSERT_FALSE_MESSAGE(sentTakPli(tak), "a PLI went to the mesh below full precision");
}

// A power-saving tracker arms deep sleep after a send; a refused one must arm it too, or it stays awake with GPS on.
// A second refusal must leave the armed sleep alone, or refusals faster than its 5 s deadline postpone it forever.
// Arming announces the sleep to the phone, which is what this counts; the module is rebuilt per test, so the armed
// sleep never reaches runOnce().
static void test_takTrackerPli_refusalStillArmsPowerSavingSleep()
{
    installTakTracker();
    config.power.is_power_saving = true;
    setPrimaryPrecision(31);
    TEST_ASSERT_FALSE(gateModule->sendOurPosition(NODENUM_BROADCAST, false, 0));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, gateService->notificationCount, "a refused send left the tracker awake");
    TEST_ASSERT_FALSE(gateModule->sendOurPosition(NODENUM_BROADCAST, false, 0));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, gateService->notificationCount, "a second refusal re-armed the sleep");
}

void setUp(void) {}

void tearDown(void)
{
    removeGateFixture();
}

extern "C" {
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_withinPrecisionCell_jitterStaysInCell);
    RUN_TEST(test_withinPrecisionCell_movingLatLeavesCell);
    RUN_TEST(test_withinPrecisionCell_movingLonLeavesCell);
    RUN_TEST(test_withinPrecisionCell_zeroPrecisionNeverSuppresses);
    RUN_TEST(test_withinPrecisionCell_fullPrecisionNeverSuppresses);
    RUN_TEST(test_effectiveInterval_stationaryRaisesToFloor);
    RUN_TEST(test_effectiveInterval_movingKeepsConfigured);
    RUN_TEST(test_effectiveInterval_longConfiguredWinsOverFloor);
    RUN_TEST(test_effectiveInterval_zeroFloorIsNoOp);
    RUN_TEST(test_sendToPhone_firstSendIsImmediate);
    RUN_TEST(test_sendToPhone_holdsUntilCadenceElapses);
    RUN_TEST(test_sendToPhone_sendsWhenCadenceElapses);
    RUN_TEST(test_sendToPhone_requiresValidPosition);
    RUN_TEST(test_sendToPhone_requiresIdlePhoneQueue);
    RUN_TEST(test_sendToPhone_survivesMillisRollover);
    RUN_TEST(test_sendToPhone_sentAtTimeZeroStillHoldsCadence);
    RUN_TEST(test_copyAltitude_absentStaysAbsent);
    RUN_TEST(test_copyAltitude_presentZeroStaysPresent);
    RUN_TEST(test_copyAltitude_flagsPickMslOrHae);
    RUN_TEST(test_copyAltitude_noAltitudeFlagCopiesNothing);
    RUN_TEST(test_groundSpeedKmhToCmPerSec_zeroStaysZero);
    RUN_TEST(test_groundSpeedKmhToCmPerSec_exactMultiples);
    RUN_TEST(test_groundSpeedKmhToCmPerSec_roundsToNearest);
    RUN_TEST(test_groundSpeedKmhToCmPerSec_saturatesAtMax);
    RUN_TEST(test_allocAtakPli_speedIsCmPerSec);
    RUN_TEST(test_runOnce_sharingOff_skipsQuietlyAfterOneNotice);
    RUN_TEST(test_runOnce_optInAfterSkips_nextTickSendsWithReplies);
    RUN_TEST(test_runOnce_sharingOnThenOff_noticeReturnsOnce);
    RUN_TEST(test_allocReply_takTracker_ignoresPositionRequest);
    RUN_TEST(test_allocReply_client_answersPositionRequest);
    RUN_TEST(test_runOnce_sharingOnOnlyWhileChannelBusy_noticeStillReturns);
    RUN_TEST(test_directSendWhileSharing_reArmsNotice);
    RUN_TEST(test_runOnce_routerRefusal_retriesEveryTick);
    RUN_TEST(test_runOnce_radioDisabled_keepsCadence);
    RUN_TEST(test_trySmartBroadcast_sharingOff_isQuiet);
    RUN_TEST(test_takTrackerPli_fullPrecisionPrivateChannel_sendsExactFix);
    RUN_TEST(test_takTrackerPli_belowFullPrecision_sendsNothing);
    RUN_TEST(test_takTrackerPli_publicChannel_sendsNothing);
    RUN_TEST(test_takTrackerPli_privateSecondaryBesidePublicPrimary_sendsExactFix);
    RUN_TEST(test_takTrackerPli_sendOnCoarserChannel_sendsNothing);
    RUN_TEST(test_takTrackerPli_belowFullPrecision_phoneStillGetsPosition);
    RUN_TEST(test_takTrackerPli_refusalStillArmsPowerSavingSleep);
    exit(UNITY_END());
}

void loop() {}
}
