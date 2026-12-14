// MeshService::hasToPhoneRoomForTelemetry() gates each telemetry module's per-minute client-only reading.
//
// Regression guarded (#12596): the gate was an empty to-phone queue. When two modules' 60 s timers lined up, the
// second found the first one's packet still queued and skipped its reading, every minute, for hours.
// Also guarded: a node with no client must not fill its queue with its own readings, which would drop the mesh
// traffic it receives for the client (positions, NodeInfo, other nodes' telemetry) once the queue is full.

#include "MeshService.h"
#include "TestUtil.h"
#include "mesh-pb-constants.h"
#include "platform/portduino/PortduinoGlue.h"
#include <Arduino.h>
#include <unity.h>

static MeshService *testService;

void setUp(void)
{
    testService = new MeshService();
}

void tearDown(void)
{
    while (meshtastic_MeshPacket *p = testService->getForPhone())
        packetPool.release(p);
    delete testService;
    testService = nullptr;
}

static void queueForPhone(meshtastic_PortNum portnum)
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded.portnum = portnum;
    testService->sendToPhone(p);
}

// One module's reading still queued must not block the next module's reading.
void test_one_queued_packet_leaves_room()
{
    queueForPhone(meshtastic_PortNum_TELEMETRY_APP);
    TEST_ASSERT_FALSE(testService->isToPhoneQueueEmpty());
    TEST_ASSERT_TRUE(testService->hasToPhoneRoomForTelemetry());
}

// Readings stop once TOPHONE_TELEMETRY_MAX_QUEUED packets are waiting, whatever they are.
void test_no_room_at_the_queued_cap()
{
    for (int i = 0; i < MeshService::TOPHONE_TELEMETRY_MAX_QUEUED - 1; i++)
        queueForPhone(meshtastic_PortNum_TELEMETRY_APP);
    TEST_ASSERT_TRUE(testService->hasToPhoneRoomForTelemetry());
    queueForPhone(meshtastic_PortNum_POSITION_APP);
    TEST_ASSERT_FALSE(testService->hasToPhoneRoomForTelemetry());
}

// No client draining the queue: four modules try a reading every minute for 30 minutes. At most the cap of them
// wait, and mesh packets received meanwhile still fit instead of being dropped.
void test_undrained_queue_keeps_room_for_mesh_traffic()
{
    int ownReadings = 0;
    for (int minute = 0; minute < 30; minute++) {
        for (int module = 0; module < 4; module++) {
            if (testService->hasToPhoneRoomForTelemetry()) {
                queueForPhone(meshtastic_PortNum_TELEMETRY_APP);
                ownReadings++;
            }
        }
    }
    TEST_ASSERT_EQUAL_INT(MeshService::TOPHONE_TELEMETRY_MAX_QUEUED, ownReadings);

    const int meshPackets = MAX_RX_TOPHONE - MeshService::TOPHONE_TELEMETRY_MAX_QUEUED;
    for (int i = 0; i < meshPackets; i++)
        queueForPhone(meshtastic_PortNum_POSITION_APP);

    int telemetry = 0, positions = 0;
    while (meshtastic_MeshPacket *p = testService->getForPhone()) {
        if (p->decoded.portnum == meshtastic_PortNum_TELEMETRY_APP)
            telemetry++;
        else if (p->decoded.portnum == meshtastic_PortNum_POSITION_APP)
            positions++;
        packetPool.release(p);
    }
    TEST_ASSERT_EQUAL_INT(MeshService::TOPHONE_TELEMETRY_MAX_QUEUED, telemetry);
    TEST_ASSERT_EQUAL_INT(meshPackets, positions);
}

// A to-phone queue no larger than the cap (Portduino's General.MaxMessageQueue) still keeps its last slot for mesh
// traffic: a position received after the readings is queued, not dropped.
void test_small_queue_keeps_last_slot_for_mesh_traffic()
{
    delete testService;
    const int savedMax = portduino_config.maxtophone;
    portduino_config.maxtophone = MeshService::TOPHONE_TELEMETRY_MAX_QUEUED;
    testService = new MeshService();
    portduino_config.maxtophone = savedMax;

    int ownReadings = 0;
    for (int module = 0; module < 4; module++) {
        if (testService->hasToPhoneRoomForTelemetry()) {
            queueForPhone(meshtastic_PortNum_TELEMETRY_APP);
            ownReadings++;
        }
    }
    TEST_ASSERT_EQUAL_INT(MeshService::TOPHONE_TELEMETRY_MAX_QUEUED - 1, ownReadings);

    queueForPhone(meshtastic_PortNum_POSITION_APP);
    int positions = 0;
    while (meshtastic_MeshPacket *p = testService->getForPhone()) {
        if (p->decoded.portnum == meshtastic_PortNum_POSITION_APP)
            positions++;
        packetPool.release(p);
    }
    TEST_ASSERT_EQUAL_INT(1, positions);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_one_queued_packet_leaves_room);
    RUN_TEST(test_no_room_at_the_queued_cap);
    RUN_TEST(test_undrained_queue_keeps_room_for_mesh_traffic);
    RUN_TEST(test_small_queue_keeps_last_slot_for_mesh_traffic);
    exit(UNITY_END());
}

void loop() {}
