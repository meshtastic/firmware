// allocReply() of the telemetry modules in src/modules/Telemetry/, and the BaseTelemetryModule helpers it uses to limit
// how often a node answers telemetry requests.
//
// Why: a request costs the asker one packet, but the answer is sent by the node that was asked, over every hop back. A
// well-placed node that many clients ask spends its airtime on answers. So a node answers each kind of metrics at most
// once in three minutes, as PositionModule and NeighborInfoModule do for theirs.
//
// The contract, each part pinned below:
//  - A refused request sets ignoreRequest. Returning NULL alone makes MeshModule::callModules() send a NO_RESPONSE NAK,
//    which costs the airtime the limit is there to save.
//  - Each kind of metrics has its own limit, so reading the battery does not hide the weather.
//  - The limit counts answers, not requests: polling a node must not keep it silent for good.
//  - A SENSOR always answers, on any channel, since its readings are what it is there for. A ROUTER does not: it is the
//    node the limit is meant to protect.
//  - A node's own client is always answered and does not use up the mesh's turn: that answer never goes on air.
//  - A failed sensor read sends no metrics, so it does not start the limit.
//
// Regression guarded: every request answered (#8577), or any of the rules above lost.
//
// Not covered: that a power reply starts the limit, since no power sensor can be read natively, and all of
// HealthTelemetryModule, which is not built for Portduino. Both use the same helpers as the modules tested here.

#include "MeshTypes.h"
#include "TestUtil.h"
#include <cstring>
#include <unity.h>

#include "FSCommon.h"
#include "UptimeClock.h"
#include "airtime.h"
#include "configuration.h"
#include "detect/ScanI2C.h"
#include "mesh/Channels.h"
#include "mesh/NodeDB.h"
#include "mesh/Router.h"
#include "mesh/mesh-pb-constants.h"
#include "modules/Telemetry/AirQualityTelemetry.h"
#include "modules/Telemetry/DeviceTelemetry.h"
#include "modules/Telemetry/EnvironmentTelemetry.h"
#include "modules/Telemetry/PowerTelemetry.h"
#include "support/MockMeshService.h"
#if ARCH_PORTDUINO
#include "platform/portduino/PortduinoGlue.h"
#include <unistd.h>
#endif

namespace
{
constexpr NodeNum LOCAL_NODE = 0x11111111;
constexpr NodeNum REQUESTER = 0x22222222;
constexpr NodeNum OTHER_REQUESTER = 0x33333333;
constexpr ChannelIndex PRIVATE_CHANNEL = 1;
constexpr uint32_t LIMIT_MS = 3 * 60 * 1000;
constexpr uint32_t CLOCK_BASE_MS = 10 * 60 * 1000;

constexpr pb_size_t DEVICE = meshtastic_Telemetry_device_metrics_tag;
constexpr pb_size_t STATS = meshtastic_Telemetry_local_stats_tag;
constexpr pb_size_t ENVIRONMENT = meshtastic_Telemetry_environment_metrics_tag;
constexpr pb_size_t AIR_QUALITY = meshtastic_Telemetry_air_quality_metrics_tag;
constexpr pb_size_t POWER = meshtastic_Telemetry_power_metrics_tag;

enum class Outcome { Answered, Ignored, Nak };

// Runs allocReply() as MeshModule::callModules() does for a want_response request.
template <typename Module> class Probe : public Module
{
  public:
    using Module::lastReplyMs;

    Outcome ask(pb_size_t variant, NodeNum from = REQUESTER, ChannelIndex channel = 0)
    {
        meshtastic_Telemetry request = meshtastic_Telemetry_init_zero;
        request.which_variant = variant;

        meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
        p.from = from;
        p.to = LOCAL_NODE;
        p.id = 0x0BADF00D;
        p.channel = channel;
        p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
        p.decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
        p.decoded.want_response = true;
        p.decoded.payload.size =
            pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_Telemetry_msg, &request);

        this->currentRequest = &p;
        this->ignoreRequest = false;
        meshtastic_MeshPacket *reply = this->allocReply();
        this->currentRequest = nullptr;

        if (!reply)
            return this->ignoreRequest ? Outcome::Ignored : Outcome::Nak;

        meshtastic_Telemetry answer = meshtastic_Telemetry_init_zero;
        TEST_ASSERT_TRUE(
            pb_decode_from_bytes(reply->decoded.payload.bytes, reply->decoded.payload.size, &meshtastic_Telemetry_msg, &answer));
        TEST_ASSERT_EQUAL_UINT_MESSAGE(variant, answer.which_variant, "answered with another kind of metrics");
        packetPool.release(reply);
        return Outcome::Answered;
    }
};

class EnvironmentProbe : public Probe<EnvironmentTelemetryModule>
{
  public:
    using EnvironmentTelemetryModule::i2cScanFinished;
};

class AirQualityProbe : public Probe<AirQualityTelemetryModule>
{
  public:
    using AirQualityTelemetryModule::i2cScanFinished;
};

NodeDB *testNodeDB;
MockMeshService *mockService;
Router *testRouter;
AirTime *testAirTime;
Probe<DeviceTelemetryModule> *device;
EnvironmentProbe *environment;
AirQualityProbe *airQuality;
Probe<PowerTelemetryModule> *power;

#define ASSERT_OUTCOME(expected, actual) TEST_ASSERT_EQUAL_INT(static_cast<int>(expected), static_cast<int>(actual))

// The first answer goes out, a second request waits out the limit, and the one after that is answered.
template <typename P> void assertLimited(P *probe, pb_size_t variant)
{
    ASSERT_OUTCOME(Outcome::Answered, probe->ask(variant));
    Time::advanceTestMillis(LIMIT_MS - 1);
    ASSERT_OUTCOME(Outcome::Ignored, probe->ask(variant));
    Time::advanceTestMillis(1);
    ASSERT_OUTCOME(Outcome::Answered, probe->ask(variant));
}

void addPrivateChannel()
{
    meshtastic_Channel channel = meshtastic_Channel_init_zero;
    channel.index = PRIVATE_CHANNEL;
    channel.role = meshtastic_Channel_Role_SECONDARY;
    channel.has_settings = true;
    strcpy(channel.settings.name, "private");
    channel.settings.psk.size = 32;
    memset(channel.settings.psk.bytes, 0x5A, channel.settings.psk.size);
    channels.setChannel(channel);
    channels.onConfigChanged();
}

#if ARCH_PORTDUINO
// Sensors are kept in per-module lists that outlive the module, so they are set up once for the whole suite. A
// CommandSensor reads on its own thread: ask as the node's own client, which the limit does not touch, until it has.
template <typename P> bool addCommandSensor(P *probe, pb_size_t variant, const char *type)
{
    commandSensorConfig sensor;
    sensor.type = type;
    sensor.command = "echo 21";
    portduino_config.command_sensors.assign(1, sensor);
    ScanI2C noDevices;
    probe->i2cScanFinished(&noDevices);
    portduino_config.command_sensors.clear();

    for (int i = 0; i < 500; i++) {
        if (probe->ask(variant, 0) == Outcome::Answered)
            return true;
        usleep(10 * 1000);
    }
    return false;
}
#endif
} // namespace

void setUp(void)
{
    Time::setTestMillis(CLOCK_BASE_MS);
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    FSCom.remove(nodeDatabaseFileName);
    FSCom.remove("/prefs/warm.dat");
    nodeDatabase.nodes.clear();
    testNodeDB = new NodeDB();
    nodeDB = testNodeDB;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    channels.initDefaults(); // drops the private channel a test may have added
    // Without these the modules skip the sensor scan that addCommandSensor() runs.
    moduleConfig.telemetry.environment_measurement_enabled = true;
    moduleConfig.telemetry.air_quality_enabled = true;
    myNodeInfo.my_node_num = LOCAL_NODE;
    mockService = new MockMeshService();
    service = mockService;
    testRouter = new Router();
    router = testRouter;
    testAirTime = new AirTime();
    airTime = testAirTime;
    device = new Probe<DeviceTelemetryModule>();
    environment = new EnvironmentProbe();
    airQuality = new AirQualityProbe();
    power = new Probe<PowerTelemetryModule>();
}

void tearDown(void)
{
    delete power;
    delete airQuality;
    delete environment;
    delete device;
    airTime = nullptr;
    delete testAirTime;
    router = nullptr;
    delete testRouter;
    service = nullptr;
    delete mockService;
    nodeDB = nullptr;
    delete testNodeDB;
    Time::useRealClock();
}

void test_device_metrics_answered_once_per_interval()
{
    assertLimited(device, DEVICE);
}

void test_local_stats_answered_once_per_interval()
{
    assertLimited(device, STATS);
}

// The limit is on what this node sends, so it does not matter who asks.
void test_limit_is_shared_by_all_requesters()
{
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE, REQUESTER));
    ASSERT_OUTCOME(Outcome::Ignored, device->ask(DEVICE, OTHER_REQUESTER));
}

// Both kinds are answered by DeviceTelemetryModule, so they need separate stamps.
void test_device_metrics_and_local_stats_have_separate_limits()
{
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE));
    ASSERT_OUTCOME(Outcome::Answered, device->ask(STATS));
    ASSERT_OUTCOME(Outcome::Ignored, device->ask(DEVICE));
    ASSERT_OUTCOME(Outcome::Ignored, device->ask(STATS));
}

void test_ignored_requests_do_not_extend_the_limit()
{
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE));
    for (int minute = 1; minute < 3; minute++) {
        Time::advanceTestMillis(60 * 1000);
        ASSERT_OUTCOME(Outcome::Ignored, device->ask(DEVICE));
    }
    Time::advanceTestMillis(60 * 1000);
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE));
}

void test_sensor_role_always_answers()
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_SENSOR;
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE));
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE));
}

// The exemption is for the role alone, so it must hold on a channel other than the default one too.
void test_sensor_role_always_answers_on_a_private_channel()
{
    addPrivateChannel();
    TEST_ASSERT_TRUE(channels.isDefaultChannel(0));
    TEST_ASSERT_FALSE(channels.isDefaultChannel(PRIVATE_CHANNEL));
    config.device.role = meshtastic_Config_DeviceConfig_Role_SENSOR;
    for (pb_size_t variant : {DEVICE, STATS}) {
        ASSERT_OUTCOME(Outcome::Answered, device->ask(variant, REQUESTER, PRIVATE_CHANNEL));
        ASSERT_OUTCOME(Outcome::Answered, device->ask(variant, REQUESTER, PRIVATE_CHANNEL));
        ASSERT_OUTCOME(Outcome::Answered, device->ask(variant, OTHER_REQUESTER, PRIVATE_CHANNEL));
    }
}

void test_router_role_is_limited()
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE));
    ASSERT_OUTCOME(Outcome::Ignored, device->ask(DEVICE));
}

// A client's packets carry from = 0, or the node's own number.
void test_own_client_is_always_answered()
{
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE, REQUESTER));
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE, 0));
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE, LOCAL_NODE));
}

void test_own_client_does_not_use_up_the_mesh_answer()
{
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE, 0));
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE, REQUESTER));
}

// 0 means "no answer yet", so an answer sent on the tick where millis() wraps to 0 must still count.
void test_answer_on_the_clock_wrap_starts_the_limit()
{
    Time::setTestMillis(0);
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE));
    ASSERT_OUTCOME(Outcome::Ignored, device->ask(DEVICE)); // same tick: the stamp is 1 while the clock still reads 0
    Time::advanceTestMillis(1000);
    ASSERT_OUTCOME(Outcome::Ignored, device->ask(DEVICE));
}

// No power sensor can be read natively, so the answer that started the limit is set by hand here.
void test_power_metrics_are_limited()
{
    power->lastReplyMs = CLOCK_BASE_MS;
    Time::advanceTestMillis(LIMIT_MS - 1);
    ASSERT_OUTCOME(Outcome::Ignored, power->ask(POWER));
    Time::advanceTestMillis(1);
    ASSERT_OUTCOME(Outcome::Nak, power->ask(POWER)); // the limit is over, but there is no sensor to answer from
}

void test_failed_read_does_not_start_the_limit()
{
    ASSERT_OUTCOME(Outcome::Nak, power->ask(POWER));
    ASSERT_OUTCOME(Outcome::Nak, power->ask(POWER));
}

// Every telemetry module sees every telemetry request. One that is over its limit must leave a request for another kind
// alone: its ignoreRequest would silence the NAK for a request nobody answers.
void test_limit_does_not_ignore_other_kinds_of_request()
{
    ASSERT_OUTCOME(Outcome::Answered, device->ask(DEVICE));
    ASSERT_OUTCOME(Outcome::Nak, device->ask(POWER));
}

#if ARCH_PORTDUINO
void test_environment_metrics_answered_once_per_interval()
{
    TEST_ASSERT_TRUE_MESSAGE(addCommandSensor(environment, ENVIRONMENT, "temperature"), "no environment reading");
    assertLimited(environment, ENVIRONMENT);
}

void test_air_quality_metrics_answered_once_per_interval()
{
    TEST_ASSERT_TRUE_MESSAGE(addCommandSensor(airQuality, AIR_QUALITY, "pm25_standard"), "no air quality reading");
    assertLimited(airQuality, AIR_QUALITY);
}
#endif

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_device_metrics_answered_once_per_interval);
    RUN_TEST(test_local_stats_answered_once_per_interval);
    RUN_TEST(test_limit_is_shared_by_all_requesters);
    RUN_TEST(test_device_metrics_and_local_stats_have_separate_limits);
    RUN_TEST(test_ignored_requests_do_not_extend_the_limit);
    RUN_TEST(test_sensor_role_always_answers);
    RUN_TEST(test_sensor_role_always_answers_on_a_private_channel);
    RUN_TEST(test_router_role_is_limited);
    RUN_TEST(test_own_client_is_always_answered);
    RUN_TEST(test_own_client_does_not_use_up_the_mesh_answer);
    RUN_TEST(test_answer_on_the_clock_wrap_starts_the_limit);
    RUN_TEST(test_power_metrics_are_limited);
    RUN_TEST(test_failed_read_does_not_start_the_limit);
    RUN_TEST(test_limit_does_not_ignore_other_kinds_of_request);
#if ARCH_PORTDUINO
    RUN_TEST(test_environment_metrics_answered_once_per_interval);
    RUN_TEST(test_air_quality_metrics_answered_once_per_interval);
#endif
    exit(UNITY_END());
}

void loop() {}
