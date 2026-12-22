/**
 * Unit tests for the status-message broadcast after a config change:
 * AdminModule::handleSetModuleConfig (statusmessage case) -> StatusMessageModule::reschedule() -> runOnce().
 *
 * Why: StatusMessageModule broadcasts on a 12 h timer, and nothing else tells anyone the status changed.
 * A status set by remote admin therefore reached neither the mesh nor the client connected to the node
 * itself (its own broadcast was not cc'd to the phone) until that timer fired or the client reconnected.
 *
 * Regressions these catch if relaxed:
 *  - the admin handler stops rescheduling, so a change waits out the 12 h interval again
 *  - the broadcast stops being cc'd to the phone, so the node's own app keeps the old status
 *  - a cleared status is never broadcast, so other nodes keep showing the old one
 *  - re-saving an unchanged status triggers a needless broadcast
 *  - a refused send (duty cycle, no interface) drops the change, so a clear is never sent
 *  - a save from the nRF52 BLE callback during a broadcast is lost for 12 h, or, when that broadcast is
 *    refused, waits out the 5 min retry instead of its own 30 s delay
 */

#include "TestUtil.h"
#include <unity.h>

#if defined(ARCH_PORTDUINO)
#define STATUS_TEST_ENTRY extern "C"
#else
#define STATUS_TEST_ENTRY
#endif

#if !MESHTASTIC_EXCLUDE_STATUS

#include "MeshService.h"
#include "NodeDB.h"
#include "RadioInterface.h"
#include "airtime.h"
#include "modules/AdminModule.h"
#include "modules/StatusMessageModule.h"
#include "support/AdminModuleTestShim.h"
#include "support/MockMeshService.h"
#include <cstring>
#include <functional>
#include <memory>
#include <pb_decode.h>
#include <vector>

class StatusMessageModuleTestShim : public StatusMessageModule
{
  public:
    using StatusMessageModule::runOnce;
    unsigned long threadInterval() const { return static_cast<const StatusMessageModule &>(*this).interval; }
};

namespace
{

constexpr NodeNum kLocalNode = 0xAAAA0001;
constexpr unsigned long kTwelveHoursMs = 1000UL * 12 * 60 * 60;

// Captures every packet handed to send() instead of transmitting. A real send queues the packet for TX
// and sendToMesh() copies it for the phone afterwards, so hold it until releaseHeld().
class MockRouter : public Router
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        if (onSend)
            onSend();
        if (nextResult != ERRNO_OK) {
            // Router::send() frees the packet when it refuses it (e.g. over the duty-cycle limit)
            packetPool.release(p);
            return nextResult;
        }
        sentPackets.push_back(*p);
        held.push_back(p);
        return ERRNO_OK;
    }
    void enqueueReceivedMessage(meshtastic_MeshPacket *p) override { packetPool.release(p); }
    void releaseHeld()
    {
        for (meshtastic_MeshPacket *p : held)
            packetPool.release(p);
        held.clear();
    }

    std::vector<meshtastic_MeshPacket> sentPackets;
    std::vector<meshtastic_MeshPacket *> held;
    ErrorCode nextResult = ERRNO_OK;
    // Runs inside send(), standing in for a BLE write that lands while runOnce() is still on the stack
    std::function<void()> onSend;
};

// Router::sendLocal() NAKs a broadcast when no interface is attached, so attach one that never transmits.
class StubRadioInterface : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override
    {
        (void)totalPacketLen;
        (void)received;
        return 0;
    }
};

AirTime *testAirTime = nullptr;
MockMeshService *mockSvc = nullptr;
MockRouter *mockRouter = nullptr;
AdminModuleTestShim *testAdmin = nullptr;

void resetConfig(const char *status)
{
    moduleConfig = meshtastic_LocalModuleConfig_init_zero;
    config = meshtastic_LocalConfig_init_zero;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.use_preset = true;
    config.lora.modem_preset = meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
    config.lora.override_duty_cycle = true;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    myNodeInfo.my_node_num = kLocalNode;
    initRegion();
    channelFile.channels_count = 1;
    channelFile.channels[0] = meshtastic_Channel_init_zero;
    channelFile.channels[0].has_settings = true;
    channelFile.channels[0].role = meshtastic_Channel_Role_PRIMARY;
    channels.onConfigChanged();
    if (status) {
        moduleConfig.has_statusmessage = true;
        strncpy(moduleConfig.statusmessage.node_status, status, sizeof(moduleConfig.statusmessage.node_status) - 1);
    }
}

void adminSetStatus(const char *status)
{
    meshtastic_ModuleConfig mc = meshtastic_ModuleConfig_init_zero;
    mc.which_payload_variant = meshtastic_ModuleConfig_statusmessage_tag;
    strncpy(mc.payload_variant.statusmessage.node_status, status, sizeof(mc.payload_variant.statusmessage.node_status) - 1);
    testAdmin->handleSetModuleConfig(mc);
}

meshtastic_StatusMessage decodeStatus(const meshtastic_MeshPacket &p)
{
    meshtastic_StatusMessage s = meshtastic_StatusMessage_init_zero;
    TEST_ASSERT_EQUAL(meshtastic_PortNum_NODE_STATUS_APP, p.decoded.portnum);
    TEST_ASSERT_TRUE(pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, meshtastic_StatusMessage_fields, &s));
    return s;
}

} // namespace

void setUp(void)
{
    testAirTime = new AirTime();
    airTime = testAirTime;
    mockSvc = new MockMeshService();
    service = mockSvc;
    mockRouter = new MockRouter();
    resetConfig(nullptr); // RadioInterface's constructor reads the region initRegion() sets
    mockRouter->addInterface(std::unique_ptr<RadioInterface>(new StubRadioInterface()));
    router = mockRouter;
    testAdmin = new AdminModuleTestShim();
    testAdmin->deferSaves(); // no disk writes or reboot from the setter
}

void tearDown(void)
{
    statusMessageModule = nullptr;
    delete testAdmin;
    testAdmin = nullptr;
    meshtastic_MeshPacket *p;
    while ((p = mockSvc->getForPhone()) != nullptr)
        mockSvc->releaseToPool(p);
    // sendToMesh() queues a QueueStatus for the phone on every send; nothing dequeues it in tests
    meshtastic_QueueStatus *qs;
    while ((qs = mockSvc->getQueueStatusForPhone()) != nullptr)
        mockSvc->releaseQueueStatusToPool(qs);
    service = nullptr;
    delete mockSvc;
    mockSvc = nullptr;
    router = nullptr;
    mockRouter->releaseHeld();
    delete mockRouter;
    mockRouter = nullptr;
    airTime = nullptr;
    delete testAirTime;
    testAirTime = nullptr;
}

/**
 * A status set by admin on a node that booted without one must be broadcast after the short coalescing
 * delay, not the 12 h interval, and the broadcast must also reach the node's own phone client. After that
 * one send the module must fall back to the 12 h interval, or it rebroadcasts every 30 s forever.
 * Killed by: dropping reschedule() from the admin handler (interval stays 12 h); passing ccToPhone=false
 * in runOnce (phone queue empty); returning the short delay after the send.
 */
static void test_StatusMessage_adminChange_broadcastsSoonToMeshAndPhone(void)
{
    resetConfig(nullptr);
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;
    TEST_ASSERT_EQUAL_UINT32(kTwelveHoursMs, module.threadInterval());

    adminSetStatus("Poll test");
    TEST_ASSERT_EQUAL_UINT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, module.threadInterval());

    TEST_ASSERT_EQUAL_UINT32(kTwelveHoursMs, module.runOnce());
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_HEX32(NODENUM_BROADCAST, mockRouter->sentPackets[0].to);
    TEST_ASSERT_EQUAL_STRING("Poll test", decodeStatus(mockRouter->sentPackets[0]).status);

    meshtastic_MeshPacket *toPhone = mockSvc->getForPhone();
    TEST_ASSERT_NOT_NULL_MESSAGE(toPhone, "own status broadcast must be cc'd to the phone");
    TEST_ASSERT_EQUAL_STRING("Poll test", decodeStatus(*toPhone).status);
    mockSvc->releaseToPool(toPhone);
}

/**
 * Clearing the status must broadcast an empty status exactly once, so receivers drop the old one; the
 * periodic run that follows must stay silent, as it always has for an unset status.
 * Killed by: not sending when the configured status is empty (nothing sent); not clearing the pending
 * flag after the send (second run sends again).
 */
static void test_StatusMessage_adminClear_broadcastsEmptyStatusOnce(void)
{
    resetConfig("Old status");
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;

    adminSetStatus("");
    module.runOnce();
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("", decodeStatus(mockRouter->sentPackets[0]).status);

    module.runOnce();
    TEST_ASSERT_EQUAL_MESSAGE(1, mockRouter->sentPackets.size(), "an unset status is only broadcast once, as a clear");
}

/**
 * Re-saving the status already configured (clients send the whole section on every save) must not
 * schedule an extra broadcast: the interval set at boot (2 min with a status) is left alone.
 * Killed by: rescheduling on every save regardless of change (interval drops to the coalescing delay).
 */
static void test_StatusMessage_adminUnchanged_doesNotReschedule(void)
{
    resetConfig("Same");
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;
    const unsigned long bootInterval = module.threadInterval();
    TEST_ASSERT_NOT_EQUAL(MESHMODULE_MIN_BROADCAST_DELAY_MS, bootInterval);

    adminSetStatus("Same");
    TEST_ASSERT_EQUAL_UINT32(bootInterval, module.threadInterval());
}

/**
 * When the mesh refuses the broadcast (over the duty-cycle limit, or no radio interface), a clear must
 * stay pending and be retried; it is the only time an empty status is ever sent, and the 12 h periodic
 * run stays silent for an unset status. The phone gets no copy of a refused send, so the retry is also
 * what finally updates it.
 * Killed by: clearing the pending flag before the send is accepted (second run sends nothing); ignoring
 * the send result (first run returns the 12 h interval).
 */
static void test_StatusMessage_refusedClear_staysPendingAndRetries(void)
{
    resetConfig("Old status");
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;

    adminSetStatus("");
    mockRouter->nextResult = meshtastic_Routing_Error_DUTY_CYCLE_LIMIT;
    TEST_ASSERT_EQUAL_INT32(StatusMessageModule::kSendRetryMs, module.runOnce());
    TEST_ASSERT_EQUAL(0, mockRouter->sentPackets.size());
    TEST_ASSERT_NULL_MESSAGE(mockSvc->getForPhone(), "a refused send must not reach the phone");

    mockRouter->nextResult = ERRNO_OK;
    TEST_ASSERT_EQUAL_INT32(StatusMessageModule::kBroadcastIntervalMs, module.runOnce());
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("", decodeStatus(mockRouter->sentPackets[0]).status);
}

/**
 * On nRF52 a BLE write runs AdminModule in the BLE callback, so a status save can land while runOnce()
 * is mid-broadcast. That save's reschedule() must survive: run() applies runOnce()'s return value, so
 * returning the 12 h interval would overwrite the save's 30 s deadline, and the newer status would wait
 * up to 12 h.
 * Killed by: returning the 12 h interval unconditionally; clearing the pending flag after the send
 * instead of before reading the config.
 */
static void test_StatusMessage_saveDuringBroadcast_staysScheduled(void)
{
    resetConfig(nullptr);
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;

    adminSetStatus("First");
    bool saved = false;
    mockRouter->onSend = [&saved] {
        if (saved)
            return;
        saved = true;
        adminSetStatus("Second");
    };
    TEST_ASSERT_EQUAL_INT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, module.runOnce());
    TEST_ASSERT_EQUAL_STRING("First", decodeStatus(mockRouter->sentPackets[0]).status);

    module.runOnce();
    mockRouter->onSend = nullptr;
    TEST_ASSERT_EQUAL(2, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("Second", decodeStatus(mockRouter->sentPackets[1]).status);
}

/**
 * The same mid-broadcast save, but the send it lands in is refused. The refusal's 5 min retry delay is
 * for the older change; returning it would push the new save's 30 s deadline back to 5 min.
 * Killed by: returning kSendRetryMs for every refused pending send.
 */
static void test_StatusMessage_saveDuringRefusedBroadcast_keepsItsDelay(void)
{
    resetConfig(nullptr);
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;

    adminSetStatus("First");
    mockRouter->nextResult = meshtastic_Routing_Error_DUTY_CYCLE_LIMIT;
    mockRouter->onSend = [] { adminSetStatus("Second"); };
    TEST_ASSERT_EQUAL_INT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, module.runOnce());
    TEST_ASSERT_EQUAL(0, mockRouter->sentPackets.size());

    mockRouter->onSend = nullptr;
    mockRouter->nextResult = ERRNO_OK;
    TEST_ASSERT_EQUAL_INT32(StatusMessageModule::kBroadcastIntervalMs, module.runOnce());
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("Second", decodeStatus(mockRouter->sentPackets[0]).status);
}

STATUS_TEST_ENTRY void setup()
{
    delay(10);
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_StatusMessage_adminChange_broadcastsSoonToMeshAndPhone);
    RUN_TEST(test_StatusMessage_adminClear_broadcastsEmptyStatusOnce);
    RUN_TEST(test_StatusMessage_adminUnchanged_doesNotReschedule);
    RUN_TEST(test_StatusMessage_refusedClear_staysPendingAndRetries);
    RUN_TEST(test_StatusMessage_saveDuringBroadcast_staysScheduled);
    RUN_TEST(test_StatusMessage_saveDuringRefusedBroadcast_keepsItsDelay);
    exit(UNITY_END());
}

STATUS_TEST_ENTRY void loop() {}

#else // MESHTASTIC_EXCLUDE_STATUS

void setUp(void) {}
void tearDown(void) {}

STATUS_TEST_ENTRY void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}

STATUS_TEST_ENTRY void loop() {}

#endif
