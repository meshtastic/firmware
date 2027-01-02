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
 *  - a node with LoRa TX off retries a change every 5 min, publishing it to MQTT again each time
 *  - a status refused with TX off, or with no region set, stays unsent for up to 12 h after TX is turned on
 *  - a periodic broadcast that falls in a busy hour is skipped for 12 h
 *  - a save from the nRF52 BLE callback during a broadcast is lost for 12 h, or, when that broadcast is
 *    refused, waits out the 5 min retry instead of its own 30 s delay
 *  - the same save lands after runOnce() returned but before run() applies its delay, which overwrites the
 *    save's 30 s deadline
 *  - the same save lands while the status is being copied, and a mix of both texts is broadcast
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
    // The interval the scheduler works to, after the main loop's poll has picked up any save
    unsigned long threadInterval()
    {
        StatusMessageModule::tillRun(millis());
        return static_cast<const StatusMessageModule &>(*this).interval;
    }
    unsigned long msUntilRun() { return StatusMessageModule::tillRun(millis()); }

    // One main loop pass with the timer due: poll, run, apply the returned delay
    void runDue()
    {
        StatusMessageModule::tillRun(millis());
        StatusMessageModule::run();
    }
    // The same pass, but with a save landing between the poll and runOnce()
    void runWithoutPoll() { StatusMessageModule::run(); }

    // Called as run() is about to apply runOnce()'s return value
    std::function<void()> beforeSetInterval;

  private:
    void setInterval(unsigned long ms) override
    {
        if (beforeSetInterval)
            beforeSetInterval();
        StatusMessageModule::setInterval(ms);
    }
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

    module.runDue();
    TEST_ASSERT_EQUAL_UINT32(kTwelveHoursMs, module.threadInterval());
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
    module.runDue();
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("", decodeStatus(mockRouter->sentPackets[0]).status);

    module.runDue();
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
    module.runDue();
    TEST_ASSERT_EQUAL_UINT32(StatusMessageModule::kSendRetryMs, module.threadInterval());
    TEST_ASSERT_EQUAL(0, mockRouter->sentPackets.size());
    TEST_ASSERT_NULL_MESSAGE(mockSvc->getForPhone(), "a refused send must not reach the phone");

    mockRouter->nextResult = ERRNO_OK;
    module.runDue();
    TEST_ASSERT_EQUAL_UINT32(StatusMessageModule::kBroadcastIntervalMs, module.threadInterval());
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("", decodeStatus(mockRouter->sentPackets[0]).status);
}

/**
 * With LoRa TX off, Router::send() has already given MQTT and UDP their copy when the radio refuses the
 * packet with ERRNO_DISABLED. Retrying after 5 min would publish the same status there again, for as long
 * as TX stays off, so the change waits for the 12 h run. It must stay pending: for a clear, that run is
 * the only one that would still send it once TX is back on.
 * Killed by: treating ERRNO_DISABLED like any other refusal (5 min interval); dropping the pending flag on
 * it (second run sends nothing).
 */
static void test_StatusMessage_txDisabled_waitsForThePeriodicRun(void)
{
    resetConfig("Old status");
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;

    adminSetStatus("");
    mockRouter->nextResult = ERRNO_DISABLED;
    module.runDue();
    TEST_ASSERT_EQUAL_UINT32(kTwelveHoursMs, module.threadInterval());

    mockRouter->nextResult = ERRNO_OK;
    module.runDue();
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("", decodeStatus(mockRouter->sentPackets[0]).status);
}

/**
 * TX can be turned on, and the region set, without a reboot. A status that the radio refused until then must go
 * out soon after, not with the 12 h run: on a new node the status may well be saved before the region. This
 * holds for a change as well as for the periodic broadcast of a status saved before the last boot. Without
 * anything refused, a change of the radio settings must not trigger a broadcast.
 * Killed by: not observing configChanged (12 h interval); keeping only a change pending (the periodic one
 * waits 12 h); rescheduling with nothing pending (last interval drops to 30 s).
 */
static void test_StatusMessage_txTurnedOn_sendsWhatWasRefused(void)
{
    for (const bool change : {true, false}) {
        resetConfig(change ? "Old status" : "New status");
        StatusMessageModuleTestShim module;
        statusMessageModule = &module;
        mockRouter->releaseHeld();
        mockRouter->sentPackets.clear();

        if (change)
            adminSetStatus("New status");
        mockRouter->nextResult = ERRNO_DISABLED;
        module.runDue();
        TEST_ASSERT_EQUAL_UINT32(kTwelveHoursMs, module.threadInterval());

        mockRouter->nextResult = ERRNO_OK;
        mockSvc->configChanged.notifyObservers(NULL);
        TEST_ASSERT_EQUAL_UINT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, module.threadInterval());
        module.runDue();
        TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
        TEST_ASSERT_EQUAL_STRING("New status", decodeStatus(mockRouter->sentPackets[0]).status);

        mockSvc->configChanged.notifyObservers(NULL);
        TEST_ASSERT_EQUAL_UINT32(kTwelveHoursMs, module.threadInterval());
        statusMessageModule = nullptr;
    }
}

/**
 * The airtime check stops at half the duty cycle, below the router's own limit, so a periodic broadcast can
 * be held back in a busy hour with no change pending. The budget is a rolling hour: it must be tried again
 * soon, not 12 h later.
 * Killed by: retrying only when a change is pending (12 h interval); dropping the airtime check (a packet
 * goes out in the busy hour).
 */
static void test_StatusMessage_busyHour_retriesPeriodicBroadcast(void)
{
    resetConfig("On air");
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;

    config.lora.override_duty_cycle = false;
    testAirTime->logAirtime(TX_LOG, MS_IN_HOUR * 6 / 100); // 6%: over half of EU_868's 10%
    module.runDue();
    TEST_ASSERT_EQUAL(0, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_UINT32(StatusMessageModule::kSendRetryMs, module.threadInterval());

    config.lora.override_duty_cycle = true; // stands in for the hour rolling on
    module.runDue();
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("On air", decodeStatus(mockRouter->sentPackets[0]).status);
    TEST_ASSERT_EQUAL_UINT32(kTwelveHoursMs, module.threadInterval());
}

/**
 * On nRF52 a BLE write runs AdminModule in the BLE callback, so a status save can land while runOnce()
 * is mid-broadcast. That save's reschedule() must survive: run() applies runOnce()'s return value, which
 * would overwrite a 30 s deadline set by the save itself, and the newer status would wait up to 12 h.
 * Killed by: setting the deadline in reschedule() instead of tillRun(); clearing statusChanged in runOnce()
 * after the send.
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
    module.runDue();
    TEST_ASSERT_EQUAL_UINT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, module.threadInterval());
    TEST_ASSERT_EQUAL_STRING("First", decodeStatus(mockRouter->sentPackets[0]).status);

    module.runDue();
    mockRouter->onSend = nullptr;
    TEST_ASSERT_EQUAL(2, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("Second", decodeStatus(mockRouter->sentPackets[1]).status);
}

/**
 * The same mid-broadcast save, but the send it lands in is refused. The refusal's 5 min retry delay is
 * for the older change; returning it would push the new save's 30 s deadline back to 5 min.
 * Killed by: setting the deadline in reschedule() instead of tillRun().
 */
static void test_StatusMessage_saveDuringRefusedBroadcast_keepsItsDelay(void)
{
    resetConfig(nullptr);
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;

    adminSetStatus("First");
    mockRouter->nextResult = meshtastic_Routing_Error_DUTY_CYCLE_LIMIT;
    mockRouter->onSend = [] { adminSetStatus("Second"); };
    module.runDue();
    TEST_ASSERT_EQUAL_UINT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, module.threadInterval());
    TEST_ASSERT_EQUAL(0, mockRouter->sentPackets.size());

    mockRouter->onSend = nullptr;
    mockRouter->nextResult = ERRNO_OK;
    module.runDue();
    TEST_ASSERT_EQUAL_UINT32(StatusMessageModule::kBroadcastIntervalMs, module.threadInterval());
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("Second", decodeStatus(mockRouter->sentPackets[0]).status);
}

/**
 * The save lands after runOnce() has returned and before run() applies its delay, for both an accepted and
 * a refused send. Nothing in runOnce() can see such a save, so its 30 s deadline must not depend on it.
 * Killed by: setting the deadline in reschedule() instead of tillRun() (run() overwrites it with 12 h or
 * 5 min).
 */
static void test_StatusMessage_saveAsRunAppliesDelay_keepsItsDelay(void)
{
    for (ErrorCode result : {(ErrorCode)ERRNO_OK, (ErrorCode)meshtastic_Routing_Error_DUTY_CYCLE_LIMIT}) {
        resetConfig(nullptr);
        mockRouter->sentPackets.clear();
        StatusMessageModuleTestShim module;
        statusMessageModule = &module;

        adminSetStatus("First");
        mockRouter->nextResult = result;
        int saves = 0;
        module.beforeSetInterval = [&saves] {
            saves++;
            adminSetStatus("Second");
        };
        module.runDue();
        module.beforeSetInterval = nullptr;
        TEST_ASSERT_EQUAL(1, saves);
        TEST_ASSERT_EQUAL_UINT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, module.threadInterval());
        TEST_ASSERT_UINT32_WITHIN(1000, MESHMODULE_MIN_BROADCAST_DELAY_MS, module.msUntilRun());

        mockRouter->nextResult = ERRNO_OK;
        module.runDue();
        TEST_ASSERT_EQUAL_STRING("Second", decodeStatus(mockRouter->sentPackets.back()).status);
        TEST_ASSERT_EQUAL_UINT32(kTwelveHoursMs, module.threadInterval());
    }
}

/**
 * A save that lands while runOnce() copies the status can leave a mix of the old and new text in the copy.
 * The native build can't interrupt the copy, so this covers what runOnce() can see afterwards: a save the
 * poll has not picked up yet. That run must send nothing, and the new status must follow after 30 s.
 * Killed by: dropping the statusChanged check after the copy (a packet goes out at once).
 */
static void test_StatusMessage_saveDuringCopy_sendsOnlyTheNewStatus(void)
{
    resetConfig("Old status");
    StatusMessageModuleTestShim module;
    statusMessageModule = &module;

    adminSetStatus("New status");
    module.runWithoutPoll();
    TEST_ASSERT_EQUAL(0, mockRouter->sentPackets.size());
    TEST_ASSERT_NULL(mockSvc->getForPhone());
    TEST_ASSERT_EQUAL_UINT32(MESHMODULE_MIN_BROADCAST_DELAY_MS, module.threadInterval());

    module.runDue();
    TEST_ASSERT_EQUAL(1, mockRouter->sentPackets.size());
    TEST_ASSERT_EQUAL_STRING("New status", decodeStatus(mockRouter->sentPackets[0]).status);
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
    RUN_TEST(test_StatusMessage_txDisabled_waitsForThePeriodicRun);
    RUN_TEST(test_StatusMessage_txTurnedOn_sendsWhatWasRefused);
    RUN_TEST(test_StatusMessage_busyHour_retriesPeriodicBroadcast);
    RUN_TEST(test_StatusMessage_saveDuringBroadcast_staysScheduled);
    RUN_TEST(test_StatusMessage_saveDuringRefusedBroadcast_keepsItsDelay);
    RUN_TEST(test_StatusMessage_saveAsRunAppliesDelay_keepsItsDelay);
    RUN_TEST(test_StatusMessage_saveDuringCopy_sendsOnlyTheNewStatus);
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
