// PositionModule's broadcast-policy and conversion helpers (src/modules/PositionModule.cpp):
// positionWithinPrecisionCell(), effectiveBroadcastIntervalMs(), shouldSendPositionToPhone(),
// copyAltitudeFields(), groundSpeedKmhToCmPerSec() and allocAtakPli()'s speed field, plus how a
// detected but stalled hardware RTC affects the mesh-time gate and the position packet time.
//
// Why: these decide how often a node sends its position and what the payload carries.
// Regression guarded: jitter inside the precision cell counted as movement, the stationary
// interval floor not applied, the phone cadence ignored or broken by millis() rollover,
// altitude presence lost, ground speed sent in the wrong unit, and a stalled RTC that still
// blocks mesh time or stamps its stale time on outgoing positions. NodeDB updates and
// publication are not exercised here.

#include "TestUtil.h"
#include "gps/RTC.h"
#include "main.h"
#include "mesh/NodeDB.h"
#include "mesh/Router.h"
#include "mesh/generated/meshtastic/atak.pb.h"
#include "modules/PositionModule.h"
#include "support/MockMeshService.h"
#include <cstring>
#include <unity.h>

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

// A PCF8563 that answers on I2C but whose oscillator is stopped reads back the last time written on
// every boot. readFromRTC() marks it stalled, and hasWorkingHardwareRTC() then reports false. The
// two places PositionModule used to test only rtc_found are pinned here through the module itself:
// - trySetRtc() (reached from handleReceivedProtobuf()) must accept a remote position's time when the
//   only "hardware RTC" is stalled. Before the fix the node ignored mesh time forever.
// - allocPositionPacket() (reached from allocReply()) must not stamp a position with device-quality
//   time from a stalled RTC; with only mesh-quality time it sends time 0.
// Each test runs the working-RTC case first, so an always-true or always-false gate fails too.
class PositionTimeProbe : public PositionModule
{
  public:
    using PositionModule::allocReply;
    using PositionModule::handleReceivedProtobuf;
};

static const uint32_t kMeshEpoch = 1800000000; // 2027-01-15, after any BUILD_EPOCH this tree is built with

struct PositionTimeFixture {
    NodeDB *savedNodeDB = nodeDB;
    Router *savedRouter = router;
    MeshService *savedService = service;
    meshtastic_LocalConfig savedConfig = config;
    meshtastic_Position savedLocalPosition = localPosition;
    ScanI2C::DeviceAddress savedRtc = rtc_found;
    meshtastic_Channel savedChannel0;
    MockMeshService *svc = nullptr;
    PositionTimeProbe *probe = nullptr;

    PositionTimeFixture()
    {
        nodeDB = new NodeDB(); // its constructor loads the globals, so they are set afterwards
        router = new Router();
        svc = new MockMeshService();
        service = svc;
        savedChannel0 = channels.getByIndex(0);
        meshtastic_Channel &ch = channels.getByIndex(0);
        ch.role = meshtastic_Channel_Role_PRIMARY;
        ch.settings.has_module_settings = true;
        ch.settings.module_settings.position_precision = 32;
        config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
        config.position.fixed_position = false;
        localPosition = meshtastic_Position_init_zero;
        localPosition.latitude_i = 374221234;
        localPosition.longitude_i = -1220845678;
        rtc_found = ScanI2C::DeviceAddress(ScanI2C::I2CPort::WIRE, 0x51);
        resetRTCStateForTests();
        probe = new PositionTimeProbe();
    }

    ~PositionTimeFixture()
    {
        delete probe;
        meshtastic_MeshPacket *p;
        while ((p = svc->getForPhone()) != nullptr)
            svc->releaseToPool(p);
        service = savedService;
        delete svc;
        delete router;
        delete nodeDB;
        nodeDB = savedNodeDB;
        router = savedRouter;
        config = savedConfig;
        localPosition = savedLocalPosition;
        channels.getByIndex(0) = savedChannel0;
        rtc_found = savedRtc;
        resetRTCStateForTests();
    }

    // Deliver a remote position carrying kMeshEpoch on the primary channel; returns the RTC quality after.
    RTCQuality receiveRemoteTime()
    {
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
        mp.from = nodeDB->getNodeNum() ^ 0x5A5A5A5A;
        mp.channel = 0;
        mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        mp.decoded.portnum = meshtastic_PortNum_POSITION_APP;
        meshtastic_Position pos = meshtastic_Position_init_zero;
        pos.latitude_i = 374000000;
        pos.longitude_i = -1220000000;
        pos.time = kMeshEpoch;
        pos.location_source = meshtastic_Position_LocSource_LOC_INTERNAL;
        probe->handleReceivedProtobuf(mp, &pos);
        return getRTCQuality();
    }

    // Build a position reply and decode its time field; UINT32_MAX if no packet came back.
    uint32_t replyTime()
    {
        meshtastic_MeshPacket *mp = probe->allocReply();
        if (!mp)
            return UINT32_MAX;
        meshtastic_Position out = meshtastic_Position_init_zero;
        bool ok = pb_decode_from_bytes(mp->decoded.payload.bytes, mp->decoded.payload.size, &meshtastic_Position_msg, &out);
        packetPool.release(mp);
        return ok ? out.time : UINT32_MAX;
    }
};

static void test_meshTimeGate_stalledRtcAcceptsMeshTime()
{
    RTCQuality withWorkingRtc, withStalledRtc;
    uint32_t meshTime;
    {
        PositionTimeFixture f;
        withWorkingRtc = f.receiveRemoteTime();
    }
    {
        PositionTimeFixture f;
        setRTCStalledForTests(true);
        withStalledRtc = f.receiveRemoteTime();
        meshTime = getValidTime(RTCQualityFromNet);
    }

    TEST_ASSERT_EQUAL_MESSAGE(RTCQualityNone, withWorkingRtc, "a working RTC still outranks mesh time");
    TEST_ASSERT_EQUAL_MESSAGE(RTCQualityFromNet, withStalledRtc, "a stalled RTC must not block mesh time");
    TEST_ASSERT_UINT32_WITHIN(5, kMeshEpoch, meshTime);
}

static void test_positionPacketTime_stalledRtcSendsNoTime()
{
    uint32_t withWorkingRtc, withStalledRtc;
    {
        PositionTimeFixture f;
        struct timeval tv = {(time_t)kMeshEpoch, 0};
        perhapsSetRTC(RTCQualityFromNet, &tv);
        f.receiveRemoteTime(); // sets the module's precision from channel 0
        withWorkingRtc = f.replyTime();
    }
    {
        PositionTimeFixture f;
        struct timeval tv = {(time_t)kMeshEpoch, 0};
        perhapsSetRTC(RTCQualityFromNet, &tv);
        setRTCStalledForTests(true);
        f.receiveRemoteTime();
        withStalledRtc = f.replyTime();
    }

    TEST_ASSERT_UINT32_WITHIN_MESSAGE(5, kMeshEpoch, withWorkingRtc, "a working RTC's time is sent");
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, withStalledRtc, "mesh-quality time from a stalled RTC node is stripped");
}

void setUp(void) {}

void tearDown(void) {}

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
    RUN_TEST(test_meshTimeGate_stalledRtcAcceptsMeshTime);
    RUN_TEST(test_positionPacketTime_stalledRtcSendsNoTime);
    exit(UNITY_END());
}

void loop() {}
}
