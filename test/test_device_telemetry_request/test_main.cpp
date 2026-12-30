// DeviceTelemetryModule::handleReceivedProtobuf() and EnvironmentTelemetryModule::handleReceivedProtobuf() in
// src/modules/Telemetry/ store a received DeviceMetrics or EnvironmentMetrics as the sender's last-known metrics
// (NodeDB::updateTelemetry()).
//
// Why: a client asks a node for its metrics with a Telemetry whose variant is set and every field left out (iOS
// TelemetryRequest.swift sends DeviceMetrics()). That names what is wanted; it is not a reading. A reading carries at
// least one field, and meshtastic-python's sendTelemetry() puts the requester's own metrics in its request, so
// want_response alone does not tell the two apart.
//
// Regression guarded (#12645): the receiver stored the empty request as the requester's metrics, replacing its real
// reading; the empty entry then reached clients, which showed battery 0% and airtime 0%. 2.8 stores environment
// metrics per node too, so an empty environment request wiped the requester's sensor readings the same way.
//
// Readings source selection is also exercised here: a sender favorited after reception must use its cached
// Mesh packet, while removing a favorite must still hide it without waiting for another packet.
//
// Local refresh eligibility must follow the displayed source: Mesh without a remote reading needs the local
// fallback, but refreshing a local alert must not replace a currently selected remote reading.
//
// Pages in TelemetryScreen.cpp must start at zero on entry or after a metric change, retain a full four-second
// dwell even at late uptime, and handle clock rollover and changed reading counts without invalid indexes.
//
// Every Telemetry here is zeroed with memset, padding included, as ProtobufModule::handleReceived() zeroes its scratch
// struct before decoding: the modules recognize an empty request by comparing the variant with init_zero.

#include "MeshTypes.h"
#include "TestUtil.h"
#include <cstring>
#include <unity.h>

#include "FSCommon.h"
#include "UptimeClock.h"
#include "configuration.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "modules/Telemetry/AirQualityTelemetry.h"
#include "modules/Telemetry/DeviceTelemetry.h"
#include "modules/Telemetry/EnvironmentTelemetry.h"
#include "modules/Telemetry/PowerTelemetry.h"
#include "support/MockMeshService.h"

namespace
{
constexpr NodeNum LOCAL_NODE = 0x11111111;
constexpr NodeNum REQUESTER = 0x22222222;

class DeviceProbe : public DeviceTelemetryModule
{
  public:
    using DeviceTelemetryModule::handleReceivedProtobuf;
};

class EnvironmentProbe : public EnvironmentTelemetryModule
{
  public:
    using EnvironmentTelemetryModule::handleReceivedProtobuf;
};

class PowerProbe : public PowerTelemetryModule
{
  public:
    using PowerTelemetryModule::handleReceivedProtobuf;
    const meshtastic_MeshPacket *storedPacket() const { return lastMeasurementPacket; }
    void clearStoredPacket()
    {
        if (lastMeasurementPacket != nullptr) {
            packetPool.release(lastMeasurementPacket);
            lastMeasurementPacket = nullptr;
        }
    }
};

class AirQualityProbe : public AirQualityTelemetryModule
{
  public:
    using AirQualityTelemetryModule::getAirQualityTelemetry;
    using AirQualityTelemetryModule::handleReceivedProtobuf;
    telemetryscreen::Readings &cachedReadings() { return readings; }
    const meshtastic_MeshPacket *storedPacket() const
    {
        uint32_t atMs;
        return readings.shown(DisplaySource::Mesh, atMs);
    }
};

NodeDB *testNodeDB;
MockMeshService *mockService;
DeviceProbe *deviceProbe;
EnvironmentProbe *environmentProbe;
PowerProbe *powerProbe;
AirQualityProbe *airQualityProbe;

void blank(meshtastic_Telemetry &t, pb_size_t variant)
{
    memset(&t, 0, sizeof(t));
    t.which_variant = variant;
}

void deviceReading(meshtastic_Telemetry &t, uint32_t battery, float airUtilTx)
{
    blank(t, meshtastic_Telemetry_device_metrics_tag);
    t.variant.device_metrics.has_battery_level = true;
    t.variant.device_metrics.battery_level = battery;
    t.variant.device_metrics.has_air_util_tx = true;
    t.variant.device_metrics.air_util_tx = airUtilTx;
}

void environmentReading(meshtastic_Telemetry &t, float temperature)
{
    blank(t, meshtastic_Telemetry_environment_metrics_tag);
    t.variant.environment_metrics.has_temperature = true;
    t.variant.environment_metrics.temperature = temperature;
}

void powerReading(meshtastic_Telemetry &t, float ch1Voltage)
{
    blank(t, meshtastic_Telemetry_power_metrics_tag);
    t.variant.power_metrics.has_ch1_voltage = true;
    t.variant.power_metrics.ch1_voltage = ch1Voltage;
}

void airQualityReading(meshtastic_Telemetry &t, uint32_t pm25)
{
    blank(t, meshtastic_Telemetry_air_quality_metrics_tag);
    t.variant.air_quality_metrics.has_pm25_standard = true;
    t.variant.air_quality_metrics.pm25_standard = pm25;
}

// Hand a module a decoded request from `from`, as ProtobufModule::handleReceived() does after decoding it.
template <typename Probe> void receiveRequest(Probe *probe, NodeNum from, meshtastic_Telemetry *t, uint32_t packetId = 0x0BADF00D)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = LOCAL_NODE;
    p.id = packetId;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
    p.decoded.want_response = true;
    probe->handleReceivedProtobuf(p, t);
}

void seedDevice(uint32_t battery, float airUtilTx)
{
    meshtastic_Telemetry t;
    deviceReading(t, battery, airUtilTx);
    nodeDB->updateTelemetry(REQUESTER, t, RX_SRC_RADIO);
}

void seedEnvironment(float temperature)
{
    meshtastic_Telemetry t;
    environmentReading(t, temperature);
    nodeDB->updateTelemetry(REQUESTER, t, RX_SRC_RADIO);
}
} // namespace

void setUp(void)
{
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    myNodeInfo.my_node_num = LOCAL_NODE;
    // Start each test from an empty node DB. The constructor otherwise reloads the nodes.proto the previous test
    // saved, and the node list grows across the suite until it spills to the warm tier. The global nodeDatabase
    // outlives each NodeDB and loadProto() leaves it untouched when the file is missing, so clear it too.
    FSCom.remove(nodeDatabaseFileName);
    FSCom.remove("/prefs/warm.dat");
    nodeDatabase.nodes.clear();
    testNodeDB = new NodeDB();
    nodeDB = testNodeDB;
    myNodeInfo.my_node_num = LOCAL_NODE;
    mockService = new MockMeshService();
    service = mockService;
    deviceProbe = new DeviceProbe();
    environmentProbe = new EnvironmentProbe();
    powerProbe = new PowerProbe();
    airQualityProbe = new AirQualityProbe();
}

void tearDown(void)
{
    Time::useRealClock();
    delete airQualityProbe;
    airQualityProbe = nullptr;
    powerProbe->clearStoredPacket();
    delete powerProbe;
    powerProbe = nullptr;
    delete environmentProbe;
    environmentProbe = nullptr;
    delete deviceProbe;
    deviceProbe = nullptr;
    service = nullptr;
    delete mockService;
    mockService = nullptr;
    nodeDB = nullptr;
    delete testNodeDB;
    testNodeDB = nullptr;
}

// The empty request, as iOS sends it, leaves the requester's stored reading untouched.
void test_empty_request_keeps_stored_metrics()
{
    seedDevice(87, 1.5f);

    meshtastic_Telemetry request;
    blank(request, meshtastic_Telemetry_device_metrics_tag);
    receiveRequest(deviceProbe, REQUESTER, &request);

    meshtastic_DeviceMetrics stored;
    TEST_ASSERT_TRUE(nodeDB->copyNodeTelemetry(REQUESTER, stored));
    TEST_ASSERT_TRUE(stored.has_battery_level);
    TEST_ASSERT_EQUAL_UINT32(87, stored.battery_level);
    TEST_ASSERT_EQUAL_FLOAT(1.5f, stored.air_util_tx);
}

// A request that carries the requester's own metrics, as meshtastic-python sends it, is still a reading.
void test_request_with_reading_is_stored()
{
    seedDevice(87, 1.5f);

    meshtastic_Telemetry request;
    deviceReading(request, 42, 3.25f);
    receiveRequest(deviceProbe, REQUESTER, &request);

    meshtastic_DeviceMetrics stored;
    TEST_ASSERT_TRUE(nodeDB->copyNodeTelemetry(REQUESTER, stored));
    TEST_ASSERT_EQUAL_UINT32(42, stored.battery_level);
    TEST_ASSERT_EQUAL_FLOAT(3.25f, stored.air_util_tx);
}

// One field is enough to make a reading: a node with no battery gauge may send voltage alone.
void test_reading_with_only_voltage_is_stored()
{
    seedDevice(87, 1.5f);

    meshtastic_Telemetry reading;
    blank(reading, meshtastic_Telemetry_device_metrics_tag);
    reading.variant.device_metrics.has_voltage = true;
    reading.variant.device_metrics.voltage = 3.7f;
    receiveRequest(deviceProbe, REQUESTER, &reading);

    meshtastic_DeviceMetrics stored;
    TEST_ASSERT_TRUE(nodeDB->copyNodeTelemetry(REQUESTER, stored));
    TEST_ASSERT_TRUE(stored.has_voltage);
    TEST_ASSERT_EQUAL_FLOAT(3.7f, stored.voltage);
}

// An empty environment request leaves the requester's stored sensor readings untouched.
void test_empty_environment_request_keeps_stored_metrics()
{
    seedEnvironment(21.5f);

    meshtastic_Telemetry request;
    blank(request, meshtastic_Telemetry_environment_metrics_tag);
    receiveRequest(environmentProbe, REQUESTER, &request);

    meshtastic_EnvironmentMetrics stored;
    TEST_ASSERT_TRUE(nodeDB->copyNodeEnvironment(REQUESTER, stored));
    TEST_ASSERT_TRUE(stored.has_temperature);
    TEST_ASSERT_EQUAL_FLOAT(21.5f, stored.temperature);
}

// An environment message that carries a reading replaces the stored one.
void test_environment_reading_is_stored()
{
    seedEnvironment(21.5f);

    meshtastic_Telemetry reading;
    environmentReading(reading, 30.0f);
    receiveRequest(environmentProbe, REQUESTER, &reading);

    meshtastic_EnvironmentMetrics stored;
    TEST_ASSERT_TRUE(nodeDB->copyNodeEnvironment(REQUESTER, stored));
    TEST_ASSERT_EQUAL_FLOAT(30.0f, stored.temperature);
}

// An empty power metrics request leaves the last stored measurement packet untouched.
void test_empty_power_request_keeps_stored_measurement()
{
    meshtastic_Telemetry seed;
    powerReading(seed, 12.4f);
    receiveRequest(powerProbe, REQUESTER, &seed, 0x1001);
    TEST_ASSERT_NOT_NULL(powerProbe->storedPacket());
    TEST_ASSERT_EQUAL_UINT32(0x1001, powerProbe->storedPacket()->id);

    meshtastic_Telemetry request;
    blank(request, meshtastic_Telemetry_power_metrics_tag);
    receiveRequest(powerProbe, REQUESTER, &request, 0x1002);
    TEST_ASSERT_NOT_NULL(powerProbe->storedPacket());
    TEST_ASSERT_EQUAL_UINT32(0x1001, powerProbe->storedPacket()->id);
}

// A power telemetry message that carries a reading replaces the stored measurement packet.
void test_power_reading_is_stored()
{
    meshtastic_Telemetry seed;
    powerReading(seed, 12.4f);
    receiveRequest(powerProbe, REQUESTER, &seed, 0x1001);

    meshtastic_Telemetry reading;
    powerReading(reading, 13.8f);
    receiveRequest(powerProbe, REQUESTER, &reading, 0x1003);
    TEST_ASSERT_NOT_NULL(powerProbe->storedPacket());
    TEST_ASSERT_EQUAL_UINT32(0x1003, powerProbe->storedPacket()->id);
}

// An empty air quality request leaves the last stored measurement packet untouched.
void test_empty_air_quality_request_keeps_stored_measurement()
{
    meshtastic_Telemetry seed;
    airQualityReading(seed, 42);
    receiveRequest(airQualityProbe, REQUESTER, &seed, 0x2001);
    TEST_ASSERT_NOT_NULL(airQualityProbe->storedPacket());
    TEST_ASSERT_EQUAL_UINT32(0x2001, airQualityProbe->storedPacket()->id);

    meshtastic_Telemetry request;
    blank(request, meshtastic_Telemetry_air_quality_metrics_tag);
    receiveRequest(airQualityProbe, REQUESTER, &request, 0x2002);
    TEST_ASSERT_NOT_NULL(airQualityProbe->storedPacket());
    TEST_ASSERT_EQUAL_UINT32(0x2001, airQualityProbe->storedPacket()->id);
}

// An air quality telemetry message that carries a reading replaces the stored measurement packet.
void test_air_quality_reading_is_stored()
{
    meshtastic_Telemetry seed;
    airQualityReading(seed, 42);
    receiveRequest(airQualityProbe, REQUESTER, &seed, 0x2001);

    meshtastic_Telemetry reading;
    airQualityReading(reading, 17);
    receiveRequest(airQualityProbe, REQUESTER, &reading, 0x2003);
    TEST_ASSERT_NOT_NULL(airQualityProbe->storedPacket());
    TEST_ASSERT_EQUAL_UINT32(0x2003, airQualityProbe->storedPacket()->id);
}

void test_new_favorite_reuses_cached_mesh_reading()
{
    auto *node = nodeDB->getOrCreateMeshNode(REQUESTER);
    telemetryscreen::Readings readings;
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.from = REQUESTER;
    packet.id = 0x3001;
    readings.storeRemote(packet);
    uint32_t atMs;
    TEST_ASSERT_NULL(readings.shown(telemetryscreen::Source::FavoriteNodesOnly, atMs));
    nodeInfoLiteSetBit(node, NODEINFO_BITFIELD_IS_FAVORITE_MASK, true);
    TEST_ASSERT_EQUAL_UINT32(0x3001, readings.shown(telemetryscreen::Source::FavoriteNodesOnly, atMs)->id);
}

void test_removed_favorite_falls_back_to_cached_favorite()
{
    constexpr NodeNum OTHER = 0x33333333;
    auto *first = nodeDB->getOrCreateMeshNode(REQUESTER);
    nodeInfoLiteSetBit(first, NODEINFO_BITFIELD_IS_FAVORITE_MASK, true);
    nodeDB->getOrCreateMeshNode(OTHER);
    telemetryscreen::Readings readings;
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.from = REQUESTER;
    packet.id = 0x3001;
    readings.storeRemote(packet);
    packet.from = OTHER;
    packet.id = 0x3002;
    readings.storeRemote(packet);
    auto *second = nodeDB->getMeshNode(OTHER);
    nodeInfoLiteSetBit(second, NODEINFO_BITFIELD_IS_FAVORITE_MASK, true);
    uint32_t atMs;
    TEST_ASSERT_EQUAL_UINT32(0x3002, readings.shown(telemetryscreen::Source::FavoriteNodesOnly, atMs)->id);
    nodeInfoLiteSetBit(second, NODEINFO_BITFIELD_IS_FAVORITE_MASK, false);
    TEST_ASSERT_EQUAL_UINT32(0x3001, readings.shown(telemetryscreen::Source::FavoriteNodesOnly, atMs)->id);
    nodeInfoLiteSetBit(nodeDB->getMeshNode(REQUESTER), NODEINFO_BITFIELD_IS_FAVORITE_MASK, false);
    TEST_ASSERT_NULL(readings.shown(telemetryscreen::Source::FavoriteNodesOnly, atMs));
}

void test_local_refresh_keeps_the_selected_remote_source()
{
    using telemetryscreen::Source;
    telemetryscreen::Readings readings;
    TEST_ASSERT_TRUE(readings.isShowingLocal(Source::LocalSensor));
    TEST_ASSERT_TRUE(readings.isShowingLocal(Source::Mesh));
    TEST_ASSERT_FALSE(readings.isShowingLocal(Source::FavoriteNodesOnly));
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.from = LOCAL_NODE;
    readings.storeLocal(packet);
    TEST_ASSERT_TRUE(readings.isShowingLocal(Source::Mesh));
    packet.from = REQUESTER;
    readings.storeRemote(packet);
    TEST_ASSERT_FALSE(readings.isShowingLocal(Source::Mesh));
    TEST_ASSERT_TRUE(readings.isShowingLocal(Source::LocalSensor));
    packet.from = LOCAL_NODE;
    readings.storeLocal(packet);
    TEST_ASSERT_TRUE(readings.isShowingLocal(Source::Mesh));
}

void test_pages_start_at_zero_and_reset_immediately()
{
    Time::setTestMillis(8000);
    telemetryscreen::Pages pages;
    TEST_ASSERT_EQUAL(0, pages.current(3));
    Time::advanceTestMillis(3999);
    TEST_ASSERT_EQUAL(0, pages.current(3));
    Time::advanceTestMillis(1);
    TEST_ASSERT_EQUAL(1, pages.current(3));
    pages.reset();
    TEST_ASSERT_EQUAL(0, pages.current(3));
    Time::advanceTestMillis(3999);
    TEST_ASSERT_EQUAL(0, pages.current(3));
}

void test_pages_wrap_and_keep_modules_independent()
{
    Time::setTestMillis(UINT32_MAX - 1000);
    telemetryscreen::Pages environment, airQuality;
    TEST_ASSERT_EQUAL(0, environment.current(3));
    Time::advanceTestMillis(4000);
    TEST_ASSERT_EQUAL(1, environment.current(3));
    TEST_ASSERT_EQUAL(0, airQuality.current(3));
    Time::advanceTestMillis(4000);
    TEST_ASSERT_EQUAL(2, environment.current(3));
    TEST_ASSERT_EQUAL(1, airQuality.current(3));
    TEST_ASSERT_EQUAL(0, environment.current(1));
    TEST_ASSERT_EQUAL(0, environment.current(0));
    TEST_ASSERT_EQUAL(0, environment.current(3));
}

void test_clearing_local_keeps_remote_readings()
{
    using telemetryscreen::Source;
    telemetryscreen::Readings readings;
    auto *node = nodeDB->getOrCreateMeshNode(REQUESTER);
    nodeInfoLiteSetBit(node, NODEINFO_BITFIELD_IS_FAVORITE_MASK, true);
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.from = REQUESTER;
    packet.id = 0x4001;
    readings.storeRemote(packet);
    packet.from = LOCAL_NODE;
    readings.storeLocal(packet);
    readings.clearLocal();
    uint32_t atMs;
    TEST_ASSERT_NULL(readings.shown(Source::LocalSensor, atMs));
    TEST_ASSERT_EQUAL(0, atMs);
    TEST_ASSERT_EQUAL_UINT32(0x4001, readings.shown(Source::Mesh, atMs)->id);
    TEST_ASSERT_EQUAL_UINT32(0x4001, readings.shown(Source::FavoriteNodesOnly, atMs)->id);
    readings.clearLocal(); // Repeated failed samples must be safe.
    readings.storeLocal(packet);
    TEST_ASSERT_NOT_NULL(readings.shown(Source::LocalSensor, atMs));
}

void test_eink_pages_use_long_dwell_and_report_changes()
{
    Time::setTestMillis(UINT32_MAX - 1000);
    telemetryscreen::Pages pages;
    bool changed;
    TEST_ASSERT_EQUAL(0, pages.current(3, 30000, &changed));
    TEST_ASSERT_TRUE(changed);
    Time::advanceTestMillis(29999);
    TEST_ASSERT_EQUAL(0, pages.current(3, 30000, &changed));
    TEST_ASSERT_FALSE(changed);
    Time::advanceTestMillis(1);
    TEST_ASSERT_EQUAL(1, pages.current(3, 30000, &changed));
    TEST_ASSERT_TRUE(changed);
    Time::advanceTestMillis(90000);
    TEST_ASSERT_EQUAL(2, pages.current(3, 30000, &changed));
    TEST_ASSERT_TRUE(changed);
    TEST_ASSERT_EQUAL(2, pages.current(3, 30000, &changed));
    TEST_ASSERT_FALSE(changed);
    pages.reset();
    TEST_ASSERT_EQUAL(0, pages.current(1, 30000, &changed));
    TEST_ASSERT_TRUE(changed);
    Time::advanceTestMillis(30000);
    TEST_ASSERT_EQUAL(0, pages.current(1, 30000, &changed));
    TEST_ASSERT_FALSE(changed);
}

void test_local_refresh_recovers_without_overriding_new_remote()
{
    using telemetryscreen::Source;
    telemetryscreen::Readings readings;
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.from = REQUESTER;
    readings.storeRemote(packet);
    packet.from = LOCAL_NODE;
    readings.storeLocal(packet);
    readings.clearLocal();
    TEST_ASSERT_TRUE(readings.isShowingLocal(Source::Mesh));
    readings.storeLocal(packet);
    uint32_t atMs;
    TEST_ASSERT_EQUAL_UINT32(LOCAL_NODE, readings.shown(Source::Mesh, atMs)->from);
    readings.clearLocal();
    packet.from = REQUESTER;
    readings.storeRemote(packet);
    TEST_ASSERT_FALSE(readings.isShowingLocal(Source::Mesh));
    TEST_ASSERT_TRUE(readings.isShowingLocal(Source::LocalSensor));
    TEST_ASSERT_FALSE(readings.isShowingLocal(Source::FavoriteNodesOnly));
}

void test_air_quality_sampling_failure_clears_only_local()
{
    auto &readings = airQualityProbe->cachedReadings();
    meshtastic_MeshPacket packet = meshtastic_MeshPacket_init_zero;
    packet.from = REQUESTER;
    readings.storeRemote(packet);
    packet.from = LOCAL_NODE;
    readings.storeLocal(packet);
    meshtastic_Telemetry sample = meshtastic_Telemetry_init_zero;
    // No initialized sensors can provide a valid sample in this test fixture.
    TEST_ASSERT_FALSE(airQualityProbe->getAirQualityTelemetry(&sample));
    uint32_t atMs;
    TEST_ASSERT_NULL(readings.shown(telemetryscreen::Source::LocalSensor, atMs));
    TEST_ASSERT_EQUAL_UINT32(REQUESTER, readings.shown(telemetryscreen::Source::Mesh, atMs)->from);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_local_refresh_recovers_without_overriding_new_remote);
    RUN_TEST(test_air_quality_sampling_failure_clears_only_local);
    RUN_TEST(test_clearing_local_keeps_remote_readings);
    RUN_TEST(test_eink_pages_use_long_dwell_and_report_changes);
    RUN_TEST(test_pages_start_at_zero_and_reset_immediately);
    RUN_TEST(test_pages_wrap_and_keep_modules_independent);
    RUN_TEST(test_local_refresh_keeps_the_selected_remote_source);
    RUN_TEST(test_new_favorite_reuses_cached_mesh_reading);
    RUN_TEST(test_removed_favorite_falls_back_to_cached_favorite);
    RUN_TEST(test_empty_request_keeps_stored_metrics);
    RUN_TEST(test_request_with_reading_is_stored);
    RUN_TEST(test_reading_with_only_voltage_is_stored);
    RUN_TEST(test_empty_environment_request_keeps_stored_metrics);
    RUN_TEST(test_environment_reading_is_stored);
    RUN_TEST(test_empty_power_request_keeps_stored_measurement);
    RUN_TEST(test_power_reading_is_stored);
    RUN_TEST(test_empty_air_quality_request_keeps_stored_measurement);
    RUN_TEST(test_air_quality_reading_is_stored);
    exit(UNITY_END());
}

void loop() {}
