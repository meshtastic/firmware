#include "TestUtil.h"
#include "modules/Telemetry/BaseTelemetryModule.h"
#include "modules/Telemetry/TelemetryBatch.h"
#include "modules/Telemetry/TelemetryHistoryModule.h"
#include "modules/Telemetry/TelemetryScheduler.h"
#include "modules/Telemetry/TelemetrySensorPower.h"
#include "modules/Telemetry/TelemetryStore.h"
#include <unity.h>
#include <vector>

// Under test:
//  - TelemetryScheduler (src/modules/Telemetry/TelemetryScheduler.h): when a telemetry module reads,
//    stores and publishes. Stored readings follow the module's read interval; a connected phone adds
//    reads at its own cadence that are not stored; the mesh publishes on its own interval and backs
//    off when it is due but nothing goes out. Its stamps survive a deep sleep through Retained.
//  - prepareSensorsForRead() / sleepSensorsUntilNextRead() / sensorWakeLeadMs()
//    (src/modules/Telemetry/TelemetrySensorPower.h): a sensor that can sleep is woken its own
//    wakeUpTimeMs() ahead of the read, the read waits for the slowest one, and after the read a
//    sensor is slept only if it can warm up again before the next read.
//  - encodeTelemetryBatch() (src/modules/Telemetry/TelemetryBatch.h): SENSOR batches take the oldest
//    readings the channel has not had, carry time or the gap since the previous reading, and shrink
//    until the encoding fits.
//  - BaseTelemetryModule::sharedSleepBudgetMs(): a power-saving SENSOR sleeps only while every
//    registered module is idle, until the earliest one needs the node.
//
// Regressions guarded: reads drifting by the warm-up each cycle, or happening on a cold sensor;
// phone cadence filling the store and multiplying mesh/MQTT traffic; a sensor slept when it cannot
// warm up in time (it would never produce a reading); a busy loop while airtime blocks the mesh;
// deltaSecs lost or doubled across deep sleep; one module putting the node to sleep through another
// module's read.

static constexpr uint32_t READ_MS = 360000U;  // 6 min
static constexpr uint32_t PHONE_MS = 60000U;  // 1 min
static constexpr uint32_t MESH_MS = 1800000U; // 30 min

static TelemetryCadence cadence(uint32_t mqttMs = 0)
{
    return {READ_MS, PHONE_MS, MESH_MS, mqttMs};
}

// SENSOR reading more often than it publishes: readings go out in batches
static TelemetryCadence batchedCadence()
{
    TelemetryCadence c = cadence();
    c.batchReadings = true;
    return c;
}

// Power-saving SENSOR: the publishes ride on the read wake-ups
static TelemetryCadence sleepyCadence()
{
    TelemetryCadence c = {READ_MS, PHONE_MS, MESH_MS, MESH_MS};
    c.publishOnReads = true;
    return c;
}

// ------------------------------------------------------------------ read cadence

static void test_scheduler_readFollowsReadInterval()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true);
    TEST_ASSERT_EQUAL_UINT32(READ_MS - 1000U, s.msUntilRead(2000U, cadence(), false));
    TEST_ASSERT_EQUAL_UINT32(0, s.msUntilRead(1000U + READ_MS, cadence(), false));
}

// The phone cadence only counts while a client is connected, and those reads are not stored.
static void test_scheduler_phoneAddsUnstoredReadsWhileConnected()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true);
    const uint32_t now = 1000U + PHONE_MS;
    TEST_ASSERT_EQUAL_UINT32(0, s.msUntilRead(now, cadence(), true));
    TEST_ASSERT_FALSE(s.readIsStored(now, cadence()));
    TEST_ASSERT_EQUAL_UINT32(READ_MS - PHONE_MS, s.msUntilRead(now, cadence(), false));

    s.onRead(now, false, true);
    // A phone read moves the phone cadence, not the stored one
    TEST_ASSERT_EQUAL_UINT32(PHONE_MS, s.msUntilRead(now, cadence(), true));
    TEST_ASSERT_EQUAL_UINT32(READ_MS - PHONE_MS, s.msUntilRead(now, cadence(), false));
}

// With a phone connected the stored read still lands on its own deadline, not on the next phone tick
static void test_scheduler_storedReadKeepsItsDeadlineUnderPhoneCadence()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true);
    s.onRead(1000U + READ_MS - 5000U, false, true); // phone read 5 s before the stored deadline
    TEST_ASSERT_EQUAL_UINT32(5000U, s.msUntilRead(1000U + READ_MS - 5000U, cadence(), true));
    TEST_ASSERT_TRUE(s.readIsStored(1000U + READ_MS, cadence()));
}

// A failed stored read still moves the cadence (no retry storm) but not the deltaSecs anchor
static void test_scheduler_failedReadKeepsDeltaAnchor()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true);
    s.onRead(1000U + READ_MS, true, false);
    TEST_ASSERT_EQUAL_UINT32(READ_MS, s.msUntilRead(1000U + READ_MS, cadence(), false));
    TEST_ASSERT_EQUAL_UINT32(2 * READ_MS / 1000U, s.deltaSecs(1000U + 2 * READ_MS));
}

static void test_scheduler_deltaUnknownBeforeFirstStoredReading()
{
    TelemetryScheduler s;
    TEST_ASSERT_EQUAL_UINT32(0, s.deltaSecs(5000U));
    s.onRead(5000U, false, true); // phone-only reads do not anchor it
    TEST_ASSERT_EQUAL_UINT32(0, s.deltaSecs(65000U));
}

// A read that finishes late keeps the next deadline on the grid; deltaSecs still reports the real gap
static void test_scheduler_storedReadsStayOnGrid()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true, READ_MS);
    const uint32_t late = 1000U + READ_MS + 2500U; // 2.5 s late (warm-up, I2C)
    // The module stamps the reading with deltaSecs() before recording it
    TEST_ASSERT_EQUAL_UINT32(READ_MS / 1000U + 2U, s.deltaSecs(late));
    s.onRead(late, true, true, READ_MS);
    TEST_ASSERT_EQUAL_UINT32(READ_MS - 2500U, s.msUntilRead(late, cadence(), false));
}

// More than an interval late (e.g. after a long sleep or a blocked node): restart the grid from now
static void test_scheduler_veryLateReadRestartsGrid()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true, READ_MS);
    const uint32_t late = 1000U + 2 * READ_MS + 5000U;
    s.onRead(late, true, true, READ_MS);
    TEST_ASSERT_EQUAL_UINT32(READ_MS, s.msUntilRead(late, cadence(), false));
}

// A module starting its grid joins another module's phase, so both read in the same wake-up
static void test_scheduler_restartedGridJoinsAnchorPhase()
{
    TelemetryScheduler env, aq;
    env.onRead(28000U, true, true, READ_MS);
    aq.onRead(45000U, true, true, READ_MS, env.lastStoredMs);
    TEST_ASSERT_EQUAL_UINT32(env.msUntilRead(50000U, cadence(), false), aq.msUntilRead(50000U, cadence(), false));
    // The shortened first gap is reported as it was
    const uint32_t next = 28000U + READ_MS + 3000U;
    TEST_ASSERT_EQUAL_UINT32((next - 45000U) / 1000U, aq.deltaSecs(next));
    // and the grid stays in phase
    aq.onRead(next, true, true, READ_MS, env.lastStoredMs);
    TEST_ASSERT_EQUAL_UINT32(28000U + READ_MS, aq.lastStoredMs);
}

// A late read restarts on the anchor's grid too, not from whenever it happened
static void test_scheduler_veryLateReadRejoinsAnchor()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true, READ_MS);
    const uint32_t late = 1000U + 2 * READ_MS + 5000U;
    s.onRead(late, true, true, READ_MS, 20000U);
    // the anchor's slot before the late read; the next one comes 14 s later
    TEST_ASSERT_EQUAL_UINT32(20000U + READ_MS, s.lastStoredMs);
    TEST_ASSERT_EQUAL_UINT32(14000U, s.msUntilRead(late, cadence(), false));
}

// The mesh holds for a stored read due within MESH_ALIGN_MS, so the batch carries the newest reading
static void test_scheduler_meshWaitsForImminentRead()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true, READ_MS);
    const uint32_t now = 1000U + READ_MS - 2000U;
    TEST_ASSERT_TRUE(s.storedReadSoon(now, batchedCadence()));
    TEST_ASSERT_FALSE(s.storedReadSoon(1000U + READ_MS - TelemetryScheduler::MESH_ALIGN_MS - 1U, batchedCadence()));
    TEST_ASSERT_FALSE(s.storedReadSoon(1000U + READ_MS, batchedCadence())); // due now: the read runs first anyway
    // Not batching, the mesh never waits
    TEST_ASSERT_FALSE(s.storedReadSoon(now, cadence()));
    // A one-minute read interval: right after a read the next is not "soon", or the mesh would never go
    TelemetryCadence fast = batchedCadence();
    fast.readMs = 60000U;
    TelemetryScheduler f;
    f.onRead(1000U, true, true, fast.readMs);
    TEST_ASSERT_FALSE(f.storedReadSoon(1001U, fast));
    TEST_ASSERT_TRUE(f.storedReadSoon(1000U + 50000U, fast));
    // A mesh already due waits for that read instead of reporting 0 ms (no 1 s polling meanwhile)
    TEST_ASSERT_EQUAL_UINT32(2000U, s.msUntilNextAction(now, batchedCadence(), false, 0U, 0U));
}

// A stamp taken at millis() == 0 must not read as "never"
static void test_scheduler_readAtTimeZeroStillCounts()
{
    TelemetryScheduler s;
    s.onRead(0U, true, true);
    TEST_ASSERT_NOT_EQUAL(0, s.msUntilRead(1000U, cadence(), false));
}

static void test_scheduler_survivesMillisRollover()
{
    TelemetryScheduler s;
    const uint32_t last = UINT32_MAX - 29999U;
    s.onRead(last, true, true);
    TEST_ASSERT_EQUAL_UINT32(READ_MS - 70000U, s.msUntilRead(40000U, cadence(), false));
    TEST_ASSERT_EQUAL_UINT32(70U, s.deltaSecs(40000U));
}

// ------------------------------------------------------------------ mesh

// Due but blocked by airtime: wait MESH_RETRY_MS instead of retrying every poll
static void test_scheduler_meshBacksOffWhenNothingWentOut()
{
    TelemetryScheduler s;
    const uint32_t now = 1000U + MESH_MS;
    s.onMeshSkipped(now, TelemetryScheduler::MESH_RETRY_MS);
    TEST_ASSERT_FALSE(s.meshDue(now + 1000U, 1000U, cadence()));
    TEST_ASSERT_EQUAL_UINT32(TelemetryScheduler::MESH_RETRY_MS, s.msUntilMesh(now, 1000U, MESH_MS));
    TEST_ASSERT_TRUE(s.meshDue(now + TelemetryScheduler::MESH_RETRY_MS, 1000U, cadence()));
    s.onMeshSent(now);
    TEST_ASSERT_TRUE(s.meshDue(now, 1000U, cadence()));
}

// Due with nothing new: wait for the next stored reading, not a 60 s poll that would keep waking a
// power-saving SENSOR whose read interval is longer than its mesh interval
static void test_scheduler_meshEmptyWaitsForNextStoredReading()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true);
    const uint32_t now = 1000U + 60000U;
    TEST_ASSERT_EQUAL_UINT32(READ_MS - 60000U, s.meshRetryWhenEmpty(now, cadence()));
    s.onMeshSkipped(now, s.meshRetryWhenEmpty(now, cadence()));
    TEST_ASSERT_FALSE(s.meshDue(now + READ_MS - 60001U, 0U, cadence()));
    TEST_ASSERT_TRUE(s.meshDue(now + READ_MS - 60000U, 0U, cadence()));
    // Never shorter than the airtime retry
    TEST_ASSERT_EQUAL_UINT32(TelemetryScheduler::MESH_RETRY_MS, s.meshRetryWhenEmpty(1000U + READ_MS - 1000U, cadence()));
}

// ------------------------------------------------------------------ next action

static void test_scheduler_nextActionSubtractsWarmUpLead()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true);
    // mesh sent just now, so the read is next: wake 30 s early for the sensor
    TEST_ASSERT_EQUAL_UINT32(READ_MS - 30000U, s.msUntilNextAction(1000U, cadence(), false, 1000U, 30000U));
    // lead longer than the wait: due now
    TEST_ASSERT_EQUAL_UINT32(0, s.msUntilNextAction(1000U + READ_MS - 10000U, cadence(), false, 1000U, 30000U));
}

static void test_scheduler_nextActionTakesEarliestOfReadMeshMqtt()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true);
    s.onMqttPublished(1000U);
    // mesh due in 60 s beats the read
    const uint32_t lastMesh = 1000U + 60000U - MESH_MS;
    TEST_ASSERT_EQUAL_UINT32(60000U, s.msUntilNextAction(1000U, cadence(), false, lastMesh, 0U));
    // mqtt every 2 min beats a mesh sent just now
    TEST_ASSERT_EQUAL_UINT32(120000U, s.msUntilNextAction(1000U, cadence(120000U), false, 1000U, 0U));
}

// Power saving: only reads wake the node; a publish due before the next read waits for it, and one
// due within PUBLISH_SLACK_MS of a read wake-up goes out in it
static void test_scheduler_publishesRideOnReadsWhenSleepy()
{
    TelemetryScheduler s;
    s.onRead(1000U, true, true, READ_MS);
    s.onMqttPublished(1000U);
    const uint32_t lastMesh = 1000U + 60000U - MESH_MS; // mesh due in 60 s
    TEST_ASSERT_EQUAL_UINT32(READ_MS - 30000U, s.msUntilNextAction(1000U, sleepyCadence(), false, lastMesh, 30000U));

    // Wake-ups drift: a publish a few seconds short of due goes with this read, not the next one
    const uint32_t read5 = 1000U + 5 * READ_MS;
    TEST_ASSERT_TRUE(s.meshDue(read5, 3000U, sleepyCadence()));
    TEST_ASSERT_FALSE(s.meshDue(read5, 3000U, cadence()));
    TEST_ASSERT_TRUE(s.mqttDue(read5 - 2000U, sleepyCadence()));
    TEST_ASSERT_FALSE(s.mqttDue(read5 - 2000U - TelemetryScheduler::PUBLISH_SLACK_MS, sleepyCadence()));
}

// The publish slack never shortens an airtime retry: a rejected send waits its full backoff
static void test_scheduler_slackDoesNotShortenRetry()
{
    TelemetryScheduler s;
    const uint32_t now = 1000U + MESH_MS;
    s.onMeshSkipped(now, TelemetryScheduler::MESH_RETRY_MS);
    TEST_ASSERT_FALSE(s.meshDue(now + 1000U, 1000U, sleepyCadence()));
    TEST_ASSERT_FALSE(s.meshDue(now + TelemetryScheduler::MESH_RETRY_MS - 1U, 1000U, sleepyCadence()));
    TEST_ASSERT_TRUE(s.meshDue(now + TelemetryScheduler::MESH_RETRY_MS, 1000U, sleepyCadence()));
}

// ------------------------------------------------------------------ deep sleep retention

// The cadence and deltaSecs carry across a sleep that restarts millis() from 0
static void test_scheduler_retainedAcrossDeepSleep()
{
    TelemetryScheduler before;
    before.onRead(100000U, true, true);
    before.onMqttPublished(100000U);
    before.onMeshSent(100000U);

    TelemetryScheduler::Retained r = {};
    before.saveForSleep(r, 110000U, 0U);

    // 300 s measured between the save and the restore, whatever the planned sleep was
    TelemetryScheduler after;
    const uint32_t bootNow = 2000U;
    TEST_ASSERT_TRUE(after.restoreAfterSleep(r, bootNow, 300000U));
    // 10 s awake + 300 s away since the read
    TEST_ASSERT_EQUAL_UINT32(310U, after.deltaSecs(bootNow));
    TEST_ASSERT_EQUAL_UINT32(READ_MS - 310000U, after.msUntilRead(bootNow, cadence(), false));
    // The last mesh send too: TransmitHistory may only have a boot-relative stamp for it
    TEST_ASSERT_EQUAL_UINT32(310000U, bootNow - after.lastMeshMs(0U));
    TEST_ASSERT_EQUAL_UINT32(MESH_MS - 310000U, after.msUntilMesh(bootNow, after.lastMeshMs(0U), MESH_MS));
    // Consumed: a later cold boot cannot replay it
    TelemetryScheduler again;
    TEST_ASSERT_FALSE(again.restoreAfterSleep(r, bootNow, 300000U));
}

// The caller's stamp (TransmitHistory) is taken once at a cold boot and then ages across the deep sleeps. Read again
// on each wake, a boot-relative stamp looks like "just sent" every time on a node without a clock: the mesh never
// came due. After a restore, a never-sent mesh is due rather than falling back to that stamp.
static void test_scheduler_meshStampOwnedAfterColdBootAndRestore()
{
    TelemetryScheduler s;
    s.adoptLastMeshMs(15000U); // "sent just now" at 15 s uptime
    TelemetryScheduler::Retained r = {};
    s.saveForSleep(r, 20000U, 0U);
    TelemetryScheduler after;
    TEST_ASSERT_TRUE(after.restoreAfterSleep(r, 15000U, MESH_MS));
    TEST_ASSERT_TRUE(after.meshDue(15000U, after.lastMeshMs(15000U), cadence()));

    // Restored with no mesh send yet (a soft reset that looks like a wake): due now, whatever the caller says
    TelemetryScheduler never;
    TelemetryScheduler::Retained rn = {};
    never.saveForSleep(rn, 20000U, 0U);
    TelemetryScheduler woken;
    TEST_ASSERT_TRUE(woken.restoreAfterSleep(rn, 15000U, READ_MS));
    TEST_ASSERT_EQUAL_UINT32(0U, woken.lastMeshMs(15000U));
    TEST_ASSERT_TRUE(woken.meshDue(15000U, woken.lastMeshMs(15000U), cadence()));

    // Without either, the caller's stamp still counts
    TelemetryScheduler cold;
    TEST_ASSERT_EQUAL_UINT32(15000U, cold.lastMeshMs(15000U));
}

// Autofit only ever lengthens the read interval; at one reading per packet the batch is a single reading
static void test_scheduler_autofitLengthensReadInterval()
{
    TelemetryCadence c = cadence();
    c.batchReadings = true;
    applyTelemetryAutofit(c, 0U);
    TEST_ASSERT_EQUAL_UINT32(READ_MS, c.readMs);
    applyTelemetryAutofit(c, 300000U);
    TEST_ASSERT_EQUAL_UINT32(READ_MS, c.readMs);
    applyTelemetryAutofit(c, 600000U);
    TEST_ASSERT_EQUAL_UINT32(600000U, c.readMs);
    TEST_ASSERT_TRUE(c.batchReadings);
    applyTelemetryAutofit(c, MESH_MS);
    TEST_ASSERT_EQUAL_UINT32(MESH_MS, c.readMs);
    TEST_ASSERT_FALSE(c.batchReadings);
}

static void test_scheduler_retainedNeverStaysNever()
{
    TelemetryScheduler before;
    TelemetryScheduler::Retained r = {};
    before.saveForSleep(r, 5000U, 0U);
    TelemetryScheduler after;
    TEST_ASSERT_TRUE(after.restoreAfterSleep(r, 1000U, 60000U));
    TEST_ASSERT_EQUAL_UINT32(0, after.msUntilRead(1000U, cadence(), false));
    TEST_ASSERT_EQUAL_UINT32(0, after.deltaSecs(1000U));
}

// ------------------------------------------------------------------ sensor warm-up and sleep

struct FakeSensor {
    const char *sensorName = "fake";
    bool sleepy = true;
    bool active = false;
    int32_t warmUpMs = 30000;
    int32_t pendingMs = 0;
    int wakes = 0, sleeps = 0;
    bool idleWhenReady = false; // models a cleaning cycle that ends with the sensor idle
    uint8_t failedWakes = 0;

    bool canSleep() { return sleepy; }
    bool isActive() { return active; }
    int32_t wakeUpTimeMs() { return warmUpMs; }
    int32_t pendingForReadyMs()
    {
        if (active && pendingMs == 0 && idleWhenReady) {
            idleWhenReady = false;
            active = false;
        }
        return active ? pendingMs : 0;
    }
    uint32_t wakeUp()
    {
        active = true;
        pendingMs = warmUpMs;
        wakes++;
        return warmUpMs;
    }
    void sleep()
    {
        active = false;
        sleeps++;
    }
};

static void test_sensors_wokenOnlyWithinTheirLead()
{
    FakeSensor slow, fast;
    fast.warmUpMs = 5000;
    std::vector<FakeSensor *> sensors = {&slow, &fast};

    // 60 s before the read: nobody yet, come back when the slow one is due
    TEST_ASSERT_EQUAL_UINT32(30000U, prepareSensorsForRead(sensors, 60000U));
    TEST_ASSERT_EQUAL_INT(0, slow.wakes);

    // 30 s before: the slow one wakes, the fast one waits another 25 s
    TEST_ASSERT_EQUAL_UINT32(25000U, prepareSensorsForRead(sensors, 30000U));
    TEST_ASSERT_EQUAL_INT(1, slow.wakes);
    TEST_ASSERT_EQUAL_INT(0, fast.wakes);

    TEST_ASSERT_EQUAL_UINT32(5000U, prepareSensorsForRead(sensors, 5000U));
    TEST_ASSERT_EQUAL_INT(1, fast.wakes);
}

// At the read, wait for the slowest sensor that is still warming up
static void test_sensors_readWaitsForSlowest()
{
    FakeSensor a, b;
    std::vector<FakeSensor *> sensors = {&a, &b};
    a.active = b.active = true;
    a.pendingMs = 3000;
    b.pendingMs = 8000;
    TEST_ASSERT_EQUAL_UINT32(8000U, prepareSensorsForRead(sensors, 0U));
    a.pendingMs = b.pendingMs = 0;
    TEST_ASSERT_EQUAL_UINT32(0U, prepareSensorsForRead(sensors, 0U));
}

// Woken late (e.g. right after boot): the read waits out the whole warm-up, never reads cold
static void test_sensors_lateWakeWaitsFullWarmUp()
{
    FakeSensor a;
    std::vector<FakeSensor *> sensors = {&a};
    TEST_ASSERT_EQUAL_UINT32(30000U, prepareSensorsForRead(sensors, 0U));
    TEST_ASSERT_EQUAL_INT(1, a.wakes);
}

// A sensor that drops to idle when its readiness is polled (SEN5X after fan cleaning) is woken
// again and waited for, instead of being read while stopped
static void test_sensors_rewokenWhenIdleAfterMaintenance()
{
    FakeSensor a;
    a.active = true;
    a.pendingMs = 0;
    a.idleWhenReady = true;
    std::vector<FakeSensor *> sensors = {&a};
    TEST_ASSERT_EQUAL_UINT32(30000U, prepareSensorsForRead(sensors, 0U));
    TEST_ASSERT_TRUE(a.active);
    TEST_ASSERT_EQUAL_INT(1, a.wakes);
}

static void test_sensors_withoutSleepSupportUntouched()
{
    FakeSensor a;
    a.sleepy = false;
    a.active = true;
    std::vector<FakeSensor *> sensors = {&a};
    TEST_ASSERT_EQUAL_UINT32(0U, prepareSensorsForRead(sensors, 0U));
    sleepSensorsUntilNextRead(sensors, 600000U);
    TEST_ASSERT_EQUAL_INT(0, a.wakes);
    TEST_ASSERT_EQUAL_INT(0, a.sleeps);
    TEST_ASSERT_EQUAL_UINT32(0U, sensorWakeLeadMs(sensors));
}

// Slept only when it can warm up again before the next read
static void test_sensors_sleptOnlyWhenNextReadOutlastsWarmUp()
{
    FakeSensor a;
    a.active = true;
    std::vector<FakeSensor *> sensors = {&a};
    sleepSensorsUntilNextRead(sensors, 30000U); // equal: would not be ready in time
    TEST_ASSERT_EQUAL_INT(0, a.sleeps);
    sleepSensorsUntilNextRead(sensors, 30001U);
    TEST_ASSERT_EQUAL_INT(1, a.sleeps);
}

static void test_sensors_leadIsSlowestSleepingSensor()
{
    FakeSensor a, b, awake;
    b.warmUpMs = 45000;
    awake.warmUpMs = 90000;
    awake.active = true; // already warm, needs no lead
    std::vector<FakeSensor *> sensors = {&a, &b, &awake};
    TEST_ASSERT_EQUAL_UINT32(45000U, sensorWakeLeadMs(sensors));
}

// ------------------------------------------------------------------ batch encoding

static meshtastic_AirQualityMetrics aq(uint32_t pm25)
{
    meshtastic_AirQualityMetrics m = meshtastic_AirQualityMetrics_init_zero;
    m.has_pm25_standard = true;
    m.pm25_standard = pm25;
    return m;
}

static bool decodeBatch(const uint8_t *buf, size_t size, meshtastic_TelemetryRecordHistory &out)
{
    out = meshtastic_TelemetryRecordHistory_init_zero;
    return pb_decode_from_bytes(buf, size, &meshtastic_TelemetryRecordHistory_msg, &out);
}

static void test_batch_takesUnpublishedOldestFirstWithTimeOrDelta()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(8);
    store.push(aq(1), 0, 0);            // no clock, first reading: neither
    store.push(aq(2), 0, 360);          // no clock: gap
    store.push(aq(3), 1700000000, 360); // clock valid: time, and the gap back to the untimed one
    store.markPublished(0, TELEMETRY_PUBLISHED_MESH);

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(2, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    TEST_ASSERT_EQUAL_UINT16(1, idx[0]);
    TEST_ASSERT_EQUAL_UINT16(2, idx[1]);

    meshtastic_TelemetryRecordHistory h;
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));
    TEST_ASSERT_EQUAL(2, h.readings_count);
    TEST_ASSERT_EQUAL_UINT32(2, h.readings[0].telemetry_variant.air_quality_metrics.pm25_standard);
    TEST_ASSERT_FALSE(h.readings[0].has_time);
    TEST_ASSERT_TRUE(h.readings[0].has_delta_secs);
    TEST_ASSERT_EQUAL_UINT32(360, h.readings[0].delta_secs);
    TEST_ASSERT_TRUE(h.readings[1].has_time);
    TEST_ASSERT_TRUE(h.readings[1].has_delta_secs);
    TEST_ASSERT_EQUAL_UINT32(360, h.readings[1].delta_secs);

    // The other channels still see all three
    TEST_ASSERT_EQUAL_UINT16(3, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MQTT, 10, buf, sizeof(buf), size, idx));
}

// A reading the mesh fallback carried stays queued for the broker, but the fallback does not send it again
static void test_batch_meshFallbackLeavesReadingForBroker()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(4);
    store.push(aq(1), 1700000000);
    store.push(aq(2), 1700000360);
    store.markPublished(0, TELEMETRY_PUBLISHED_MESH);

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(1, store.spanFromOldestUnpublished(TELEMETRY_PUBLISHED_MQTT_OR_MESH));
    // A newer reading sent on its own does not move the oldest unsent one away from being overwritten
    store.push(aq(3), 1700000720);
    store.markPublished(2, TELEMETRY_PUBLISHED_MESH);
    TEST_ASSERT_EQUAL_UINT16(2, store.spanFromOldestUnpublished(TELEMETRY_PUBLISHED_MQTT_OR_MESH));
    TEST_ASSERT_EQUAL_UINT16(1, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MQTT_OR_MESH, 10, buf, sizeof(buf), size, idx));
    TEST_ASSERT_EQUAL_UINT16(1, idx[0]);
    TEST_ASSERT_EQUAL_UINT16(3, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MQTT, 10, buf, sizeof(buf), size, idx));
}

// A RAM store that numbers its readings like the file store does, with chosen sequence numbers.
struct NumberedStore : RamTelemetryStore<meshtastic_AirQualityMetrics> {
    std::vector<uint32_t> seqs;
    NumberedStore() : RamTelemetryStore<meshtastic_AirQualityMetrics>(8) {}
    void pushSeq(uint32_t pm, uint32_t seq)
    {
        push(aq(pm), 1700000000 + seq, 360);
        seqs.push_back(seq);
    }
    bool at(uint16_t i, TelemetryReading<meshtastic_AirQualityMetrics> &out) override
    {
        if (!RamTelemetryStore<meshtastic_AirQualityMetrics>::at(i, out))
            return false;
        out.seq = seqs[i];
        return true;
    }
};

// first_seq is the oldest reading's store sequence, modulo 16384; the others follow it by position.
static void test_batch_firstSeqWrapsAtModulus()
{
    NumberedStore store;
    store.pushSeq(1, 16383);
    store.pushSeq(2, 16384);
    store.pushSeq(3, 16385);

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(3, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    meshtastic_TelemetryRecordHistory h;
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));
    TEST_ASSERT_TRUE(h.has_first_seq);
    TEST_ASSERT_EQUAL_UINT32(16383, h.first_seq);
}

// Numbering by position needs consecutive readings: a batch stops at a gap, the rest go in the next one.
static void test_batch_stopsAtSeqGap()
{
    NumberedStore store;
    store.pushSeq(1, 5);
    store.pushSeq(2, 6);
    store.pushSeq(3, 8);

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(2, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    meshtastic_TelemetryRecordHistory h;
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));
    TEST_ASSERT_EQUAL_UINT32(5, h.first_seq);

    store.markPublished(idx, 2, TELEMETRY_PUBLISHED_MESH);
    TEST_ASSERT_EQUAL_UINT16(1, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));
    TEST_ASSERT_EQUAL_UINT32(8, h.first_seq);
}

// A store that does not number its readings (RAM fallback) sends no first_seq.
static void test_batch_noFirstSeqWithoutNumbering()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(8);
    store.push(aq(1), 1700000000, 360);

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(1, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    meshtastic_TelemetryRecordHistory h;
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));
    TEST_ASSERT_FALSE(h.has_first_seq);
}

// A receiver passes on only the newest reading of a batch (readings are oldest first), with its own time
static void test_batch_newestRecordBecomesTelemetry()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(8);
    store.push(aq(1), 1700000000, 360);
    store.push(aq(2), 1700000360, 360);

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(2, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    meshtastic_TelemetryRecordHistory h;
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));

    meshtastic_Telemetry t;
    TEST_ASSERT_TRUE(telemetryFromNewestRecord(h, 1800000000, t));
    TEST_ASSERT_EQUAL(meshtastic_Telemetry_air_quality_metrics_tag, t.which_variant);
    TEST_ASSERT_EQUAL_UINT32(aq(2).pm25_standard, t.variant.air_quality_metrics.pm25_standard);
    TEST_ASSERT_EQUAL_UINT32(1700000360, t.time);
}

// An untimed newest reading is dated at reception; an empty batch gives nothing
static void test_batch_untimedNewestRecordTakesRxTime()
{
    meshtastic_TelemetryRecordHistory h = meshtastic_TelemetryRecordHistory_init_zero;
    meshtastic_Telemetry t;
    TEST_ASSERT_FALSE(telemetryFromNewestRecord(h, 1800000000, t));

    h.readings_count = 1;
    setTelemetryRecordMetrics(h.readings[0], aq(3));
    h.readings[0].has_delta_secs = true;
    h.readings[0].delta_secs = 360;
    TEST_ASSERT_TRUE(telemetryFromNewestRecord(h, 1800000000, t));
    TEST_ASSERT_EQUAL_UINT32(1800000000, t.time);
}

// A clockless node that gets a clock mid-batch: [A(delta), B(delta), C(time)] can only be dated back from C
// if C also carries the gap from B. Later timed readings need no gap.
static void test_batch_firstTimedAfterUntimedKeepsDelta()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(8);
    store.push(aq(1), 0, 360);
    store.push(aq(2), 1700000000, 360);
    store.push(aq(3), 1700000360, 360);
    store.markPublished(0, TELEMETRY_PUBLISHED_MESH); // the untimed one went in an earlier batch

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(2, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));

    meshtastic_TelemetryRecordHistory h;
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));
    TEST_ASSERT_TRUE(h.readings[0].has_time);
    TEST_ASSERT_TRUE(h.readings[0].has_delta_secs);
    TEST_ASSERT_EQUAL_UINT32(360, h.readings[0].delta_secs);
    TEST_ASSERT_TRUE(h.readings[1].has_time);
    TEST_ASSERT_FALSE(h.readings[1].has_delta_secs);
}

// Readings stored before the clock was valid get their capture time once there is one.
static void test_dating_fillsMissingTimesFromGaps()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(8);
    TelemetryReading<meshtastic_AirQualityMetrics> r;
    store.push(aq(1), 0, 0);
    store.push(aq(2), 0, 600);
    store.push(aq(3), 0, 590);

    TelemetryDating<meshtastic_AirQualityMetrics> noClock(store, 0);
    store.at(0, r);
    TEST_ASSERT_EQUAL_UINT32(0, noClock.timeOf(0, r));

    TelemetryDating<meshtastic_AirQualityMetrics> clock(store, 1700002000);
    const uint32_t expected[] = {1700000810, 1700001410, 1700002000};
    for (uint16_t i = 0; i < 3; i++) {
        store.at(i, r);
        TEST_ASSERT_EQUAL_UINT32(expected[i], clock.timeOf(i, r));
    }

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    meshtastic_TelemetryRecordHistory h;
    encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MQTT, 1, buf, sizeof(buf), size, idx, 1700002000);
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));
    TEST_ASSERT_EQUAL_UINT32(expected[0], h.readings[0].time);

    store.push(aq(4), 1700003000, 0); // after a gap of unknown length nothing dates them
    TelemetryDating<meshtastic_AirQualityMetrics> broken(store, 1700003000);
    store.at(2, r);
    TEST_ASSERT_EQUAL_UINT32(0, broken.timeOf(2, r));
}

// A slot that cannot be read ends the batch: a delta across it would misdate the readings before it.
struct HoleStore : RamTelemetryStore<meshtastic_AirQualityMetrics> {
    uint16_t hole;
    explicit HoleStore(uint16_t h) : RamTelemetryStore<meshtastic_AirQualityMetrics>(8), hole(h) {}
    bool at(uint16_t i, TelemetryReading<meshtastic_AirQualityMetrics> &out) override
    {
        return i != hole && RamTelemetryStore<meshtastic_AirQualityMetrics>::at(i, out);
    }
};

static void test_batch_stopsAtUnreadableSlot()
{
    HoleStore store(1);
    store.push(aq(1), 0, 360);
    store.push(aq(2), 0, 360);
    store.push(aq(3), 1700000000, 360);

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(1, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    store.markPublished(0, TELEMETRY_PUBLISHED_MESH);
    // The next batch starts past the hole, so it does not stall
    TEST_ASSERT_EQUAL_UINT16(1, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    TEST_ASSERT_EQUAL_UINT16(2, idx[0]);
}

// A reading sent already ends the batch too: the next one's delta spans it.
static void test_batch_stopsAtSentReading()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(8);
    store.push(aq(1), 0, 360);
    store.push(aq(2), 0, 360);
    store.push(aq(3), 0, 360);
    store.markPublished(1, TELEMETRY_PUBLISHED_MESH);

    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(1, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx));
    TEST_ASSERT_EQUAL_UINT16(0, idx[0]);
}

static void test_batch_capsAtMaxReadings()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(8);
    for (uint32_t i = 0; i < 6; i++)
        store.push(aq(i), 0, 360);
    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TEST_ASSERT_EQUAL_UINT16(4, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 4, buf, sizeof(buf), size, idx));
    TEST_ASSERT_EQUAL_UINT16(3, idx[3]);
}

// Too big for the buffer: drop the newest until it fits, they go in the next batch
static void test_batch_shrinksToFit()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(8);
    for (uint32_t i = 0; i < 6; i++)
        store.push(aq(1000 + i), 1700000000 + i, 0);
    uint8_t buf[40];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    const uint16_t taken = encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 10, buf, sizeof(buf), size, idx);
    TEST_ASSERT_TRUE(taken > 0 && taken < 6);
    TEST_ASSERT_TRUE(size <= sizeof(buf));
    meshtastic_TelemetryRecordHistory h;
    TEST_ASSERT_TRUE(decodeBatch(buf, size, h));
    TEST_ASSERT_EQUAL(taken, h.readings_count);
    TEST_ASSERT_EQUAL_UINT32(1000, h.readings[0].telemetry_variant.air_quality_metrics.pm25_standard);
}

// What one reading adds to a batch is exactly what a one-reading batch encodes to
static void test_batch_recordBytesMatchEncoding()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(4);
    store.push(aq(1234), 1700000000, 0);
    store.push(aq(5), 0, 360);
    uint8_t buf[meshtastic_Constants_DATA_PAYLOAD_LEN];
    uint16_t idx[TELEMETRY_MAX_READINGS_PER_BATCH];
    size_t size = 0;
    TelemetryReading<meshtastic_AirQualityMetrics> r;
    TEST_ASSERT_TRUE(store.at(0, r));
    TEST_ASSERT_EQUAL_UINT16(1, encodeTelemetryBatch(store, TELEMETRY_PUBLISHED_MESH, 1, buf, sizeof(buf), size, idx));
    TEST_ASSERT_EQUAL(size, telemetryRecordBytes(r));
    TEST_ASSERT_EQUAL(size, largestRecentTelemetryRecordBytes(store, 2));
}

// 10% size margin, at most a mesh packet's cap and one short of the store; a larger record lengthens the read interval to whole
// seconds
static void test_batch_autofitReadInterval()
{
    TEST_ASSERT_EQUAL_UINT16(5, telemetryReadingsThatFit(37, 229)); // PMSA003I-class
    TEST_ASSERT_EQUAL_UINT16(3, telemetryReadingsThatFit(63, 229)); // SEN5X with PN
    TEST_ASSERT_EQUAL_UINT16(10, telemetryReadingsThatFit(14, 229));
    TEST_ASSERT_EQUAL_UINT16(0, telemetryReadingsThatFit(0, 229));
    // A store of 8 (nRF52) keeps one slot spare: 8 would fit the packet, 7 go per interval
    TEST_ASSERT_EQUAL_UINT16(7, telemetryReadingsThatFit(25, 229, 8));
    TEST_ASSERT_EQUAL_UINT16(5, telemetryReadingsThatFit(37, 229, 64));

    TEST_ASSERT_EQUAL_UINT32(360000U, telemetryAutofitReadMs(360000U, 1800000U, 5));
    TEST_ASSERT_EQUAL_UINT32(600000U, telemetryAutofitReadMs(360000U, 1800000U, 3));
    TEST_ASSERT_EQUAL_UINT32(400000U, telemetryAutofitReadMs(360000U, 3600000U, 9));
    TEST_ASSERT_EQUAL_UINT32(258000U, telemetryAutofitReadMs(200000U, 1800000U, 7));
    TEST_ASSERT_EQUAL_UINT32(360000U, telemetryAutofitReadMs(360000U, 1800000U, 0));
    TEST_ASSERT_EQUAL_UINT32(1800000U, telemetryAutofitReadMs(1800000U, 1800000U, 1));
}

// After a reboot, readings without a time can't be placed: dropped for every consumer
static void test_store_dropTimelessMarksOnlyReadingsWithoutTime()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> store(4);
    store.push(aq(10), 1000U);
    store.push(aq(20), 0U, 60U);
    store.push(aq(30), 0U, 60U);
    store.push(aq(40), 1180U);
    store.markPublished(2, TELEMETRY_PUBLISHED_MESH);

    // Only the timeless reading the mesh had not had counts; both end up taken by every consumer
    TEST_ASSERT_EQUAL_UINT16(1, dropTimelessTelemetryReadings(store));
    const uint8_t all = TELEMETRY_PUBLISHED_MESH | TELEMETRY_PUBLISHED_PHONE | TELEMETRY_PUBLISHED_MQTT;
    TelemetryReading<meshtastic_AirQualityMetrics> r;
    TEST_ASSERT_TRUE(store.at(0, r));
    TEST_ASSERT_EQUAL_UINT8(0, r.publishedMask);
    TEST_ASSERT_TRUE(store.at(1, r));
    TEST_ASSERT_EQUAL_UINT8(all, r.publishedMask);
    TEST_ASSERT_TRUE(store.at(2, r));
    TEST_ASSERT_EQUAL_UINT8(all, r.publishedMask);
    TEST_ASSERT_TRUE(store.at(3, r));
    TEST_ASSERT_EQUAL_UINT8(0, r.publishedMask);
    TEST_ASSERT_EQUAL_UINT16(0, dropTimelessTelemetryReadings(store));
}

// Falling back to another store keeps every readable reading, in order, with what each channel has had
static void test_store_copyKeepsReadingsAndMasks()
{
    RamTelemetryStore<meshtastic_AirQualityMetrics> from(4), to(4);
    from.push(aq(10), 1000U);
    from.push(aq(20), 0U, 60U);
    from.push(aq(30), 1120U);
    from.markPublished(0, TELEMETRY_PUBLISHED_MESH);
    from.markPublished(1, TELEMETRY_PUBLISHED_MQTT);

    TEST_ASSERT_EQUAL_UINT16(3, copyTelemetryReadings(from, to));
    TEST_ASSERT_EQUAL_UINT16(3, to.size());
    TelemetryReading<meshtastic_AirQualityMetrics> r;
    TEST_ASSERT_TRUE(to.at(0, r));
    TEST_ASSERT_EQUAL_UINT32(10U, r.metrics.pm25_standard);
    TEST_ASSERT_EQUAL_UINT32(1000U, r.time);
    TEST_ASSERT_EQUAL_UINT8(TELEMETRY_PUBLISHED_MESH, r.publishedMask);
    TEST_ASSERT_TRUE(to.at(1, r));
    TEST_ASSERT_EQUAL_UINT32(60U, r.deltaSecs);
    TEST_ASSERT_EQUAL_UINT8(TELEMETRY_PUBLISHED_MQTT, r.publishedMask);
    TEST_ASSERT_TRUE(to.at(2, r));
    TEST_ASSERT_EQUAL_UINT8(0, r.publishedMask);

    // A smaller store keeps the newest, masks still on the right readings
    RamTelemetryStore<meshtastic_AirQualityMetrics> small(2);
    copyTelemetryReadings(from, small);
    TEST_ASSERT_TRUE(small.at(0, r));
    TEST_ASSERT_EQUAL_UINT32(20U, r.metrics.pm25_standard);
    TEST_ASSERT_EQUAL_UINT8(TELEMETRY_PUBLISHED_MQTT, r.publishedMask);

    // Past an unreadable reading the next delta is unknown, not measured from the reading before the hole
    HoleStore holed(1);
    holed.push(aq(1), 0U, 60U);
    holed.push(aq(2), 0U, 60U);
    holed.push(aq(3), 0U, 60U);
    RamTelemetryStore<meshtastic_AirQualityMetrics> after(4);
    TEST_ASSERT_EQUAL_UINT16(2, copyTelemetryReadings(holed, after));
    TEST_ASSERT_TRUE(after.at(1, r));
    TEST_ASSERT_EQUAL_UINT32(0U, r.deltaSecs);
}

// ------------------------------------------------------------------ shared deep sleep

class FakeModule : public BaseTelemetryModule
{
  public:
    uint32_t neededMs = UINT32_MAX;
    bool busy = false;

    FakeModule() { registerForSharedSleep(); }
    uint32_t msUntilNeededAwake() override { return neededMs; }
    bool isTelemetryBusy() override { return busy; }
    static uint32_t budget() { return sharedSleepBudgetMs(); }
};

static void test_sleep_budgetIsEarliestModuleMinusBootMargin()
{
    FakeModule env, aqm;
    env.neededMs = 600000U;
    aqm.neededMs = 330000U;
    TEST_ASSERT_EQUAL_UINT32(330000U - TELEMETRY_BOOT_MARGIN_MS, FakeModule::budget());
}

static void test_sleep_busyModuleKeepsNodeAwake()
{
    FakeModule env, aqm;
    env.neededMs = 600000U;
    aqm.neededMs = 600000U;
    aqm.busy = true;
    TEST_ASSERT_EQUAL_UINT32(0, FakeModule::budget());
}

static void test_sleep_imminentWorkGivesNoBudget()
{
    FakeModule m;
    m.neededMs = TELEMETRY_BOOT_MARGIN_MS - 1U;
    TEST_ASSERT_EQUAL_UINT32(0, FakeModule::budget());
}

// A destroyed module stops taking part
static void test_sleep_unregisteredOnDestruction()
{
    FakeModule keep;
    keep.neededMs = 600000U;
    {
        FakeModule gone;
        gone.neededMs = 60000U;
        TEST_ASSERT_EQUAL_UINT32(60000U - TELEMETRY_BOOT_MARGIN_MS, FakeModule::budget());
    }
    TEST_ASSERT_EQUAL_UINT32(600000U - TELEMETRY_BOOT_MARGIN_MS, FakeModule::budget());
}

// Infrastructure roles never decode a received batch, a SENSOR only with a telemetry screen, clients always
static void test_history_unpacksOnlyWhereReadingsAreUsed()
{
    const auto savedRole = config.device.role;
    const auto savedTelemetry = moduleConfig.telemetry;
    moduleConfig.telemetry = meshtastic_ModuleConfig_TelemetryConfig_init_zero;

    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    TEST_ASSERT_TRUE(TelemetryHistoryModule::unpacksBatches());
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    TEST_ASSERT_FALSE(TelemetryHistoryModule::unpacksBatches());
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER_LATE;
    TEST_ASSERT_FALSE(TelemetryHistoryModule::unpacksBatches());
    config.device.role = meshtastic_Config_DeviceConfig_Role_SENSOR;
    TEST_ASSERT_FALSE(TelemetryHistoryModule::unpacksBatches());
    moduleConfig.telemetry.air_quality_screen_enabled = true;
    TEST_ASSERT_TRUE(TelemetryHistoryModule::unpacksBatches());
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    TEST_ASSERT_FALSE(TelemetryHistoryModule::unpacksBatches());

    config.device.role = savedRole;
    moduleConfig.telemetry = savedTelemetry;
}

void setUp(void) {}
void tearDown(void) {}

extern "C" {
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_scheduler_readFollowsReadInterval);
    RUN_TEST(test_scheduler_phoneAddsUnstoredReadsWhileConnected);
    RUN_TEST(test_scheduler_storedReadKeepsItsDeadlineUnderPhoneCadence);
    RUN_TEST(test_scheduler_failedReadKeepsDeltaAnchor);
    RUN_TEST(test_scheduler_deltaUnknownBeforeFirstStoredReading);
    RUN_TEST(test_scheduler_storedReadsStayOnGrid);
    RUN_TEST(test_scheduler_veryLateReadRestartsGrid);
    RUN_TEST(test_scheduler_restartedGridJoinsAnchorPhase);
    RUN_TEST(test_scheduler_veryLateReadRejoinsAnchor);
    RUN_TEST(test_scheduler_meshWaitsForImminentRead);
    RUN_TEST(test_scheduler_readAtTimeZeroStillCounts);
    RUN_TEST(test_scheduler_survivesMillisRollover);
    RUN_TEST(test_scheduler_meshBacksOffWhenNothingWentOut);
    RUN_TEST(test_scheduler_meshEmptyWaitsForNextStoredReading);
    RUN_TEST(test_scheduler_nextActionSubtractsWarmUpLead);
    RUN_TEST(test_scheduler_nextActionTakesEarliestOfReadMeshMqtt);
    RUN_TEST(test_scheduler_publishesRideOnReadsWhenSleepy);
    RUN_TEST(test_scheduler_slackDoesNotShortenRetry);
    RUN_TEST(test_scheduler_retainedAcrossDeepSleep);
    RUN_TEST(test_scheduler_retainedNeverStaysNever);
    RUN_TEST(test_scheduler_autofitLengthensReadInterval);
    RUN_TEST(test_scheduler_meshStampOwnedAfterColdBootAndRestore);
    RUN_TEST(test_sensors_wokenOnlyWithinTheirLead);
    RUN_TEST(test_sensors_readWaitsForSlowest);
    RUN_TEST(test_sensors_lateWakeWaitsFullWarmUp);
    RUN_TEST(test_sensors_rewokenWhenIdleAfterMaintenance);
    RUN_TEST(test_sensors_withoutSleepSupportUntouched);
    RUN_TEST(test_sensors_sleptOnlyWhenNextReadOutlastsWarmUp);
    RUN_TEST(test_sensors_leadIsSlowestSleepingSensor);
    RUN_TEST(test_history_unpacksOnlyWhereReadingsAreUsed);
    RUN_TEST(test_batch_takesUnpublishedOldestFirstWithTimeOrDelta);
    RUN_TEST(test_batch_firstTimedAfterUntimedKeepsDelta);
    RUN_TEST(test_dating_fillsMissingTimesFromGaps);
    RUN_TEST(test_batch_stopsAtUnreadableSlot);
    RUN_TEST(test_batch_meshFallbackLeavesReadingForBroker);
    RUN_TEST(test_batch_stopsAtSentReading);
    RUN_TEST(test_batch_capsAtMaxReadings);
    RUN_TEST(test_batch_shrinksToFit);
    RUN_TEST(test_batch_recordBytesMatchEncoding);
    RUN_TEST(test_batch_autofitReadInterval);
    RUN_TEST(test_store_copyKeepsReadingsAndMasks);
    RUN_TEST(test_store_dropTimelessMarksOnlyReadingsWithoutTime);
    RUN_TEST(test_sleep_budgetIsEarliestModuleMinusBootMargin);
    RUN_TEST(test_sleep_busyModuleKeepsNodeAwake);
    RUN_TEST(test_sleep_imminentWorkGivesNoBudget);
    RUN_TEST(test_sleep_unregisteredOnDestruction);
    RUN_TEST(test_batch_firstSeqWrapsAtModulus);
    RUN_TEST(test_batch_stopsAtSeqGap);
    RUN_TEST(test_batch_noFirstSeqWithoutNumbering);
    RUN_TEST(test_batch_newestRecordBecomesTelemetry);
    RUN_TEST(test_batch_untimedNewestRecordTakesRxTime);
    exit(UNITY_END());
}

void loop() {}
}
