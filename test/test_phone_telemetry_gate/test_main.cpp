// MeshService::hasToPhoneRoomForTelemetry() gates each telemetry module's per-minute client-only reading.
//
// Regression guarded (#12596): the gate was an empty to-phone queue. When two modules' 60 s timers lined up, the
// second found the first one's packet still queued and skipped its reading, every minute, for hours.

#include "MeshService.h"
#include "TestUtil.h"
#include "mesh-pb-constants.h"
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

static void queueTelemetryForPhone()
{
    meshtastic_MeshPacket *p = packetPool.allocZeroed();
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p->decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
    testService->sendToPhone(p);
}

// One module's reading still queued must not block the next module's reading.
void test_one_queued_packet_leaves_room()
{
    queueTelemetryForPhone();
    TEST_ASSERT_FALSE(testService->isToPhoneQueueEmpty());
    TEST_ASSERT_TRUE(testService->hasToPhoneRoomForTelemetry());
}

// With no client draining the queue it fills up: telemetry stops before the last free slot, which stays for mesh
// traffic. Also DeviceTelemetry's second packet (local stats) after its reading at two free slots.
void test_no_room_with_one_slot_left()
{
    for (int i = 0; i < MAX_RX_TOPHONE - 2; i++)
        queueTelemetryForPhone();
    TEST_ASSERT_TRUE(testService->hasToPhoneRoomForTelemetry());
    queueTelemetryForPhone();
    TEST_ASSERT_FALSE(testService->hasToPhoneRoomForTelemetry());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_one_queued_packet_leaves_room);
    RUN_TEST(test_no_room_with_one_slot_left);
    exit(UNITY_END());
}

void loop() {}
