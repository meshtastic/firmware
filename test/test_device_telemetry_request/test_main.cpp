// DeviceTelemetryModule::handleReceivedProtobuf() in src/modules/Telemetry/DeviceTelemetry.cpp stores a received
// DeviceMetrics as the sender's last-known metrics (NodeDB::updateTelemetry()).
//
// Why: a client asks a node for its device metrics with a Telemetry whose device_metrics variant is set and every
// field left out (iOS TelemetryRequest.swift sends DeviceMetrics()). That names what is wanted; it is not a reading.
// A reading carries at least one field, and meshtastic-python's sendTelemetry() puts the requester's own metrics in
// its request, so want_response alone does not tell the two apart.
//
// Regression guarded (#12645): the receiver stored the empty request as the requester's metrics, replacing its real
// reading; the empty entry then reached clients through NodeInfo, which showed battery 0% and airtime 0%.

#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "configuration.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "modules/Telemetry/DeviceTelemetry.h"
#include "support/MockMeshService.h"

namespace
{
constexpr NodeNum LOCAL_NODE = 0x11111111;
constexpr NodeNum REQUESTER = 0x22222222;

class ReceiveProbe : public DeviceTelemetryModule
{
  public:
    using DeviceTelemetryModule::handleReceivedProtobuf;
};

NodeDB *testNodeDB;
MockMeshService *mockService;
ReceiveProbe *probe;

meshtastic_Telemetry reading(uint32_t battery, float airUtilTx)
{
    meshtastic_Telemetry t = meshtastic_Telemetry_init_zero;
    t.which_variant = meshtastic_Telemetry_device_metrics_tag;
    t.variant.device_metrics.has_battery_level = true;
    t.variant.device_metrics.battery_level = battery;
    t.variant.device_metrics.has_air_util_tx = true;
    t.variant.device_metrics.air_util_tx = airUtilTx;
    return t;
}

// Hand the module a decoded request from `from`, as ProtobufModule::handleReceived() does after decoding it.
void receiveRequest(NodeNum from, meshtastic_Telemetry t)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = from;
    p.to = LOCAL_NODE;
    p.id = 0x0BADF00D;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
    p.decoded.want_response = true;
    probe->handleReceivedProtobuf(p, &t);
}
} // namespace

void setUp(void)
{
    config = meshtastic_LocalConfig_init_zero;
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    myNodeInfo.my_node_num = LOCAL_NODE;
    testNodeDB = new NodeDB();
    nodeDB = testNodeDB;
    myNodeInfo.my_node_num = LOCAL_NODE;
    mockService = new MockMeshService();
    service = mockService;
    probe = new ReceiveProbe();
}

void tearDown(void)
{
    delete probe;
    probe = nullptr;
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
    nodeDB->updateTelemetry(REQUESTER, reading(87, 1.5f), RX_SRC_RADIO);

    meshtastic_Telemetry request = meshtastic_Telemetry_init_zero;
    request.which_variant = meshtastic_Telemetry_device_metrics_tag;
    receiveRequest(REQUESTER, request);

    meshtastic_DeviceMetrics stored;
    TEST_ASSERT_TRUE(nodeDB->copyNodeTelemetry(REQUESTER, stored));
    TEST_ASSERT_TRUE(stored.has_battery_level);
    TEST_ASSERT_EQUAL_UINT32(87, stored.battery_level);
    TEST_ASSERT_EQUAL_FLOAT(1.5f, stored.air_util_tx);
}

// A request that carries the requester's own metrics, as meshtastic-python sends it, is still a reading.
void test_request_with_reading_is_stored()
{
    nodeDB->updateTelemetry(REQUESTER, reading(87, 1.5f), RX_SRC_RADIO);

    receiveRequest(REQUESTER, reading(42, 3.25f));

    meshtastic_DeviceMetrics stored;
    TEST_ASSERT_TRUE(nodeDB->copyNodeTelemetry(REQUESTER, stored));
    TEST_ASSERT_EQUAL_UINT32(42, stored.battery_level);
    TEST_ASSERT_EQUAL_FLOAT(3.25f, stored.air_util_tx);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_empty_request_keeps_stored_metrics);
    RUN_TEST(test_request_with_reading_is_stored);
    exit(UNITY_END());
}

void loop() {}
