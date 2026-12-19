// Unit tests for src/airtime.{h,cpp} - AirTime::syncNow() and its rolling windows.
//
// syncNow() replaced a per-second runOnce() tick with monotonic-uptime bucket rotation so windows
// stay correct across light sleep. It now takes its seconds from Time::getUptimeSecs(), which is a
// pure read of a carry the main loop publishes via Time::serviceMonotonic(); these tests exercise
// the rotation/decay math on top of that, including across the 32-bit millis() wrap. The wrap cases
// therefore step the clock the way the main loop does - advance, then publish.
#include "Arduino.h"
#include "MeshRadio.h"
#include "NodeDB.h"
#include "Router.h"
#include "TestUtil.h"
#include "UptimeClock.h"
#include "airtime.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <unity.h>

static meshtastic_Config_LoRaConfig_RegionCode savedRegion;
static meshtastic_Config_DeviceConfig_Role savedRole;
static bool savedOverrideDutyCycle;

void setUp(void)
{
    // Absolute uptime assertions (e.g. getSecondsSinceBoot()) must not inherit wraps counted by
    // an earlier case that moved the test clock backwards via setTestMillis().
    Time::resetMonotonicForTests();
    savedRegion = config.lora.region;
    savedRole = config.device.role;
    savedOverrideDutyCycle = config.lora.override_duty_cycle;
}
void tearDown(void)
{
    Time::useRealClock(); // don't leak the fake clock into other suites
    // Restore the duty-cycle globals here, not at the end of a test body: an assertion aborts the
    // body via longjmp and would leak the region into every later case. initRegion() on the way
    // out, because getEffectiveDutyCycle() dereferences myRegion.
    config.lora.region = savedRegion;
    config.device.role = savedRole;
    config.lora.override_duty_cycle = savedOverrideDutyCycle;
    initRegion();
    router = nullptr; // the widest-frame case installs one; an aborted body must not leak it
}

// --- first sync / immediate writes ---

void test_logAirtime_writes_into_current_bucket_immediately()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(TX_LOG, 100);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(100, report[0]);
}

void test_getSecondsSinceBoot_tracks_elapsed_time()
{
    Time::setTestMillis(0);
    AirTime a;

    TEST_ASSERT_EQUAL_UINT32(0, a.getSecondsSinceBoot());
    Time::advanceTestMillis(5000);
    TEST_ASSERT_EQUAL_UINT32(5, a.getSecondsSinceBoot());
}

// --- hourly period rotation ---

void test_period_rotates_after_one_hour()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 500);

    Time::advanceTestMillis(3600u * 1000u); // exactly one SECONDS_PER_PERIOD

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(0, report[0]);   // new period starts empty
    TEST_ASSERT_EQUAL_UINT32(500, report[1]); // old period shifted back one slot
}

// The property runOnce() alone could never exercise: several hours pass in a single sync (e.g. the
// device was light-sleeping), so the rotation has to walk forward more than one period at once.
void test_period_rotates_once_per_hour_crossed_while_asleep()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 200);

    Time::advanceTestMillis(3u * 3600u * 1000u); // 3 hours in one jump

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(200, report[3]);
    TEST_ASSERT_EQUAL_UINT32(0, report[0]);
    TEST_ASSERT_EQUAL_UINT32(0, report[1]);
    TEST_ASSERT_EQUAL_UINT32(0, report[2]);
}

// More periods elapse than there are slots to rotate through: the whole history is stale, not just
// the oldest slot, so it must be wiped rather than rotated PERIODS_TO_LOG times.
void test_period_history_clears_when_asleep_longer_than_the_whole_log()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 999);

    Time::advanceTestMillis(9u * 3600u * 1000u); // 9 hours > PERIODS_TO_LOG (8)

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    for (uint8_t i = 0; i < a.getPeriodsToLog(); i++) {
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, report[i], "stale history must be cleared, not rotated in");
    }
}

// --- channel utilization: rolling 60s window ---

void test_channel_utilization_reflects_recent_airtime()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(RX_LOG, 6000); // 6s of airtime inside the 60s window

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, a.channelUtilizationPercent());
}

void test_channel_utilization_decays_once_the_60s_window_passes()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(RX_LOG, 6000);

    Time::advanceTestMillis(70u * 1000u); // longer than the 60s rolling window

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, a.channelUtilizationPercent());
}

// channelUtilizationPercent() is a 60-second window, so one reading says almost nothing about
// load: a consumer that samples it every few minutes sees only the minute before each sample.
// The smoothed figure folds that window into an EMA once per crossed 10 s bucket, so it advances
// with real elapsed time rather than with how often somebody asks.

void test_smoothed_channel_utilization_starts_from_the_raw_window()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(RX_LOG, 30000); // 30 s of a 60 s window

    // Nothing has been folded yet. Reporting 0 here would read as an idle channel rather than as
    // "no history", so the raw window stands in until the first bucket crossing.
    TEST_ASSERT_FLOAT_WITHIN(0.01f, a.channelUtilizationPercent(), a.smoothedChannelUtilizationPercent());
}

void test_smoothed_channel_utilization_lags_a_sudden_spike()
{
    // Past a full window before the burst: a 30 s frame completing at uptime 10 s overlapped boot,
    // and only the part after boot is inside any window this node can account for.
    Time::setTestMillis(120u * 1000u);
    AirTime a;
    a.smoothedChannelUtilizationPercent(); // seed from an idle window

    Time::advanceTestMillis(10u * 1000u);
    Time::serviceMonotonic();
    a.logAirtime(RX_LOG, 30000);

    Time::advanceTestMillis(10u * 1000u);
    Time::serviceMonotonic();

    const float raw = a.channelUtilizationPercent();
    const float smoothed = a.smoothedChannelUtilizationPercent();
    TEST_ASSERT_TRUE_MESSAGE(raw > 40.0f, "a 30 s burst should show up strongly in the 60 s window");
    TEST_ASSERT_TRUE_MESSAGE(smoothed < raw, "one busy bucket must not drag the smoothed figure with it");
}

void test_smoothed_channel_utilization_converges_on_a_sustained_level()
{
    Time::setTestMillis(0);
    AirTime a;
    a.smoothedChannelUtilizationPercent();

    // Hold the channel at a steady load for well past the ~21 min time constant, refilling each
    // 10 s bucket as it is cleared, and the smoothed figure should walk up to meet the window.
    for (uint32_t tick = 0; tick < 400; tick++) {
        Time::advanceTestMillis(10u * 1000u);
        Time::serviceMonotonic();
        a.logAirtime(RX_LOG, 5000); // 5 s busy in every 10 s bucket -> 50%
        a.smoothedChannelUtilizationPercent();
    }

    const float raw = a.channelUtilizationPercent();
    const float smoothed = a.smoothedChannelUtilizationPercent();
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(5.0f, raw, smoothed, "sustained load should converge on the raw window");
}

// The raw window is already required to be independent of how often the scheduler runs (see
// test_channel_utilization_is_independent_of_scheduler_rate, and the rotation-on-access contract in
// src/airtime.h). The smoothed figure inherits that requirement: folding one reading for a whole
// delayed sync instead of one per crossed bucket would make the EMA a function of call frequency,
// so two identical nodes would disagree purely because one of them slept.
void test_smoothed_channel_utilization_is_independent_of_sync_rate()
{
    Time::setTestMillis(0);
    AirTime stepped;
    AirTime delayed;

    // Identical airtime history: one burst, then a full window of silence. Only the rate at which
    // each instance is asked for the figure differs.
    stepped.logAirtime(RX_LOG, 30000);
    delayed.logAirtime(RX_LOG, 30000);

    for (uint32_t bucket = 0; bucket < CHANNEL_UTILIZATION_PERIODS; bucket++) {
        Time::advanceTestMillis(10u * 1000u);
        Time::serviceMonotonic();
        stepped.smoothedChannelUtilizationPercent(); // sampled every bucket
    }

    const float steppedPct = stepped.smoothedChannelUtilizationPercent();
    const float delayedPct = delayed.smoothedChannelUtilizationPercent(); // asked once, at the end

    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, steppedPct, delayedPct,
                                     "the smoothed figure must not depend on how often it is sampled");
}

void test_smoothed_channel_utilization_decays_across_a_long_sleep()
{
    Time::setTestMillis(0);
    AirTime a;

    for (uint32_t tick = 0; tick < 400; tick++) {
        Time::advanceTestMillis(10u * 1000u);
        Time::serviceMonotonic();
        a.logAirtime(RX_LOG, 5000);
        a.smoothedChannelUtilizationPercent();
    }
    const float busy = a.smoothedChannelUtilizationPercent();
    TEST_ASSERT_TRUE(busy > 10.0f);

    // A sleep longer than the whole window clears every bucket. The fold is capped at one window
    // of steps, so the figure drops sharply without being reset outright.
    Time::advanceTestMillis(10u * 60u * 1000u);
    Time::serviceMonotonic();

    const float afterSleep = a.smoothedChannelUtilizationPercent();
    TEST_ASSERT_EQUAL_FLOAT(0.0f, a.channelUtilizationPercent());
    TEST_ASSERT_TRUE_MESSAGE(afterSleep < busy, "a long idle gap must pull the smoothed figure down");
}

void test_isTxAllowedChannelUtil_blocks_once_over_threshold()
{
    // Past a full window: airtime longer than one bucket needs somewhere to spread, and nothing can
    // have been on air before uptime 0.
    Time::setTestMillis(120u * 1000u);
    AirTime a;

    TEST_ASSERT_TRUE(a.isTxAllowedChannelUtil()); // nothing logged yet

    a.logAirtime(RX_LOG, 25000); // 25s / 60s = 41.7%, over the 40% default max
    TEST_ASSERT_FALSE(a.isTxAllowedChannelUtil());
}

// --- TX utilization: rolling 60-minute window ---

void test_tx_utilization_decays_once_the_60_minute_window_passes()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 60000); // 1 minute of TX airtime

    TEST_ASSERT_TRUE(a.utilizationTXPercent() > 0.0f);

    Time::advanceTestMillis(61u * 60u * 1000u); // longer than the 60-minute rolling window

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, a.utilizationTXPercent());
}

// --- the headline property: syncNow() must survive the 32-bit millis() wrap ---

void test_syncNow_survives_millis_wrap()
{
    const uint32_t beforeWrap = 4294967000u; // 296ms before the wrap, on a whole-second boundary
    Time::setTestMillis(beforeWrap);
    Time::serviceMonotonic(); // the main loop's publish, which is what carries the wrap
    AirTime a;

    TEST_ASSERT_EQUAL_UINT32(4294967u, a.getSecondsSinceBoot());

    Time::advanceTestMillis(1000); // crosses the wrap
    Time::serviceMonotonic();
    TEST_ASSERT_EQUAL_UINT32(4294968u, a.getSecondsSinceBoot());
}

// A bucket logged just before the wrap must still be the one that rotates out after it - pinning
// the same property test_period_rotates_after_one_hour checks, but across the wrap boundary.
void test_period_rotation_survives_millis_wrap()
{
    const uint32_t beforeWrap = 0xFFFFFFFFu - (3600u * 1000u) + 1; // one hour minus 1ms before the wrap
    Time::setTestMillis(beforeWrap);
    Time::serviceMonotonic();
    AirTime a;
    a.logAirtime(TX_LOG, 777);

    Time::advanceTestMillis(3600u * 1000u); // wraps partway through
    Time::serviceMonotonic();

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(0, report[0]);
    TEST_ASSERT_EQUAL_UINT32(777, report[1]);
}

// --- report routing: which array each type feeds ---
//
// Asserted through the public API, not the bucket arrays: those are private.

void test_tx_log_feeds_tx_report_and_tx_utilization()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(TX_LOG, 6000);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(6000, report[0]);
    // TX is the only type that reaches all three stores.
    TEST_ASSERT_TRUE(a.utilizationTXPercent() > 0.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, a.channelUtilizationPercent());
}

// Duty cycle is about our own transmissions. Counting received airtime here would throttle a node
// for other people's traffic.
void test_rx_log_feeds_rx_report_but_not_tx_utilization()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(RX_LOG, 6000);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(RX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(6000, report[0]);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, a.utilizationTXPercent());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, a.channelUtilizationPercent());
}

void test_rx_all_log_feeds_only_the_noise_report()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(RX_ALL_LOG, 6000);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(RX_ALL_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(6000, report[0]);

    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(0, report[0]);
    TEST_ASSERT_TRUE(a.airtimeReport(RX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(0, report[0]);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, a.utilizationTXPercent());
}

// The shared property: channel utilisation counts all airtime, ours and other people's.
void test_every_report_type_feeds_channel_utilization()
{
    const reportTypes types[] = {TX_LOG, RX_LOG, RX_ALL_LOG};
    for (uint8_t i = 0; i < 3; i++) {
        Time::resetMonotonicForTests();
        Time::setTestMillis(0);
        AirTime a;

        a.logAirtime(types[i], 6000);

        TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 10.0f, a.channelUtilizationPercent(),
                                         "every report type must reach channelUtilization");
    }
}

void test_report_types_do_not_cross_contaminate()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(TX_LOG, 111);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(RX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(0, report[0]);
    TEST_ASSERT_TRUE(a.airtimeReport(RX_ALL_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(0, report[0]);
}

// --- airtimeReport() contract ---

void test_airtimeReport_rejects_a_null_buffer()
{
    Time::setTestMillis(0);
    AirTime a;

    TEST_ASSERT_FALSE(a.airtimeReport(TX_LOG, nullptr, PERIODS_TO_LOG));
}

void test_airtimeReport_rejects_a_count_above_the_log_depth()
{
    Time::setTestMillis(0);
    AirTime a;

    uint32_t report[PERIODS_TO_LOG + 1] = {0};
    TEST_ASSERT_FALSE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG + 1));
}

void test_airtimeReport_accepts_a_partial_count()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 42);

    const uint32_t sentinel = 0xDEADBEEFu;
    uint32_t report[PERIODS_TO_LOG];
    for (uint8_t i = 0; i < PERIODS_TO_LOG; i++)
        report[i] = sentinel;

    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, 2));

    TEST_ASSERT_EQUAL_UINT32(42, report[0]);
    TEST_ASSERT_EQUAL_UINT32(0, report[1]);
    for (uint8_t i = 2; i < PERIODS_TO_LOG; i++)
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(sentinel, report[i], "a partial count must not write past it");
}

void test_airtimeReport_rejects_an_unknown_report_type()
{
    Time::setTestMillis(0);
    AirTime a;

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_FALSE(a.airtimeReport(static_cast<reportTypes>(99), report, PERIODS_TO_LOG));
}

// The regression guard for the copy-out: if anyone reintroduces the array-returning form, the
// caller's buffer starts tracking the live buckets and this fails.
void test_airtimeReport_returns_a_snapshot_not_an_alias()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 100);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(100, report[0]);

    a.logAirtime(TX_LOG, 900);

    TEST_ASSERT_EQUAL_UINT32_MESSAGE(100, report[0], "the copy must not follow the live bucket");
}

// --- storage conventions ---
//
// Two orderings: the report arrays are shift-ordered (slot 0 newest); channelUtilization and
// utilizationTX are modular rings indexed by uptime phase. Reading one as the other is a defect.

void test_report_arrays_are_shift_ordered_slot_zero_newest()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(TX_LOG, 100); // oldest
    Time::advanceTestMillis(3600u * 1000u);
    a.logAirtime(TX_LOG, 200);
    Time::advanceTestMillis(3600u * 1000u);
    a.logAirtime(TX_LOG, 300); // newest

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(300, report[0], "slot 0 is the newest hour");
    TEST_ASSERT_EQUAL_UINT32(200, report[1]);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(100, report[2], "index is age in hours, not ring phase");
}

// Slot 0 covers only the time since the last rotation; treating it as a whole hour under-reports.
// getSecondsSinceBoot() % getSecondsPerPeriod() recovers the elapsed part.
void test_report_slot_zero_is_a_partial_hour()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 100);

    Time::advanceTestMillis(3600u * 1000u); // rotate; slot 0 is now brand new
    Time::advanceTestMillis(120u * 1000u);  // and 120s into its hour
    a.logAirtime(TX_LOG, 250);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(250, report[0], "slot 0 holds only airtime since the boundary");
    TEST_ASSERT_EQUAL_UINT32(100, report[1]);

    const uint32_t elapsedInSlotZero = a.getSecondsSinceBoot() % a.getSecondsPerPeriod();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(120, elapsedInSlotZero, "the partial-hour phase must be recoverable");
}

// --- first sync and seeding ---

// The firstTime branch seeds secSinceBoot from the clock; seeding 0 would rotate 500s of empty
// windows through on first access.
void test_first_sync_seeds_from_current_uptime_not_zero()
{
    Time::setTestMillis(500u * 1000u);
    AirTime a;

    TEST_ASSERT_EQUAL_UINT32(500, a.getSecondsSinceBoot());

    a.logAirtime(RX_LOG, 6000);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 10.0f, a.channelUtilizationPercent(),
                                     "no phantom decay from the pre-construction uptime");
}

void test_first_sync_zeroes_every_window()
{
    Time::setTestMillis(1234u * 1000u);
    AirTime a;

    uint32_t report[PERIODS_TO_LOG] = {0};
    const reportTypes types[] = {TX_LOG, RX_LOG, RX_ALL_LOG};
    for (uint8_t t = 0; t < 3; t++) {
        TEST_ASSERT_TRUE(a.airtimeReport(types[t], report, PERIODS_TO_LOG));
        for (uint8_t i = 0; i < PERIODS_TO_LOG; i++)
            TEST_ASSERT_EQUAL_UINT32(0, report[i]);
    }
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, a.channelUtilizationPercent());
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, a.utilizationTXPercent());
}

void test_late_construction_does_not_backdate_airtime()
{
    Time::setTestMillis(7200u * 1000u); // two hours of uptime before AirTime exists
    AirTime a;

    a.logAirtime(TX_LOG, 400);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(400, report[0], "airtime belongs to the current bucket, not a backdated one");
    for (uint8_t i = 1; i < PERIODS_TO_LOG; i++)
        TEST_ASSERT_EQUAL_UINT32(0, report[i]);
}

// --- sync idempotency ---

void test_repeated_sync_within_one_second_does_not_rotate()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(RX_LOG, 6000);

    Time::advanceTestMillis(500); // sub-second: the nowSecs == secSinceBoot early return
    for (uint8_t i = 0; i < 5; i++) {
        (void)a.channelUtilizationPercent();
        (void)a.getSecondsSinceBoot();
    }

    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, a.channelUtilizationPercent());
}

// Every public entry point syncs. Calling several in the same interval must not compound the
// rotation: two instances see identical wall time and airtime, differing only in how many entry
// points were called.
void test_rotation_is_once_per_second_regardless_of_entry_point()
{
    Time::setTestMillis(0);
    AirTime oneEntryPoint;
    AirTime everyEntryPoint;

    oneEntryPoint.logAirtime(RX_LOG, 6000);
    everyEntryPoint.logAirtime(RX_LOG, 6000);

    Time::advanceTestMillis(20u * 1000u); // two 10s buckets crossed

    uint32_t scratch[PERIODS_TO_LOG] = {0};
    (void)everyEntryPoint.getSecondsSinceBoot();
    (void)everyEntryPoint.utilizationTXPercent();
    everyEntryPoint.airtimeRotatePeriod();
    (void)everyEntryPoint.airtimeReport(TX_LOG, scratch, PERIODS_TO_LOG);
    (void)everyEntryPoint.isTxAllowedChannelUtil();

    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, oneEntryPoint.channelUtilizationPercent(),
                                     everyEntryPoint.channelUtilizationPercent(),
                                     "rotation must be driven by the clock, not by the call count");
}

// Public API: ContentHandler sizes its buffer from getPeriodsToLog().
static_assert(AirTime::getPeriodsToLog() == 8, "airtime log depth changed");
static_assert(AirTime::getSecondsPerPeriod() == 3600, "airtime period length changed");

// ============================================================================
// Window decay, gates, and sleep behaviour. Three kinds of test:
//
//   invariant        - must hold now and forever; any failure is a bug
//   boundary         - pins an off-by-one a refactor would silently move
//   CHARACTERISATION - encodes today's wrong number. Replace it when the defect
//                      it describes is fixed; the tag is greppable.
// ============================================================================

// --- the oracle -------------------------------------------------------------
//
// The definition the buckets approximate: airtime physically on air inside
// (now - window, now]. Assert against this rather than hand-worked constants.
// A packet is stamped with its END time, as completeSending() has it; the
// start is end - airtime.

struct AirtimeEvent {
    uint64_t endMs;
    uint32_t airtimeMs;
};

static float expectedUtilisation(const AirtimeEvent *ev, size_t n, uint64_t nowMs, uint32_t windowMs)
{
    const uint64_t lo = (nowMs > windowMs) ? (nowMs - windowMs) : 0;
    uint64_t busy = 0;
    for (size_t i = 0; i < n; i++) {
        const uint64_t start = (ev[i].airtimeMs < ev[i].endMs) ? (ev[i].endMs - ev[i].airtimeMs) : 0;
        const uint64_t from = start > lo ? start : lo;
        const uint64_t to = ev[i].endMs < nowMs ? ev[i].endMs : nowMs;
        if (to > from)
            busy += (to - from);
    }
    return (float)busy / (float)windowMs * 100.0f;
}

// Steady load helper: logs `msPerSecond` of airtime once a second for `seconds`,
// leaving the clock exactly `seconds` later than it started.
static void logEverySecond(AirTime &a, uint32_t seconds, uint32_t msPerSecond, reportTypes type = RX_LOG)
{
    for (uint32_t i = 0; i < seconds; i++) {
        a.logAirtime(type, msPerSecond);
        Time::advanceTestMillis(1000);
    }
}

static char g_msg[160]; // Unity messages must outlive the assert

// --- hourly period rotation: boundaries the first three tests miss -----------

// The shift loop runs PERIODS_TO_LOG-2 -> 0; an off-by-one resurrects hour-old
// data into slot 0 instead of dropping it.
void test_oldest_period_falls_off_the_end()
{
    Time::setTestMillis(0);
    AirTime a;

    for (uint32_t h = 0; h < PERIODS_TO_LOG; h++) {
        a.logAirtime(TX_LOG, (h + 1) * 100);
        Time::advanceTestMillis(3600u * 1000u);
    }

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    // Slot 0 is the (empty) current hour; 800 was the newest logged, 100 the oldest.
    TEST_ASSERT_EQUAL_UINT32(0, report[0]);
    TEST_ASSERT_EQUAL_UINT32(800, report[1]);
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(200, report[7], "the oldest survivor sits in the last slot");

    Time::advanceTestMillis(3600u * 1000u);
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(300, report[7], "one more hour drops 200 off the end");
    for (uint8_t i = 0; i < PERIODS_TO_LOG; i++)
        TEST_ASSERT_NOT_EQUAL_UINT32_MESSAGE(200, report[i], "dropped data must not wrap back in");
}

void test_period_boundary_is_exact_at_one_hour()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 500);

    Time::advanceTestMillis(3599u * 1000u);
    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(500, report[0], "3599s must not rotate");

    Time::advanceTestMillis(1000);
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, report[0], "3600s rotates exactly once");
    TEST_ASSERT_EQUAL_UINT32(500, report[1]);
}

// The >= is the seam between "rotate N times" and "wipe the lot".
void test_period_clear_boundary_is_exactly_the_log_depth()
{
    {
        Time::setTestMillis(0);
        AirTime shift;
        shift.logAirtime(TX_LOG, 500);
        Time::advanceTestMillis(7u * 3600u * 1000u); // 7 h: shift branch
        uint32_t report[PERIODS_TO_LOG] = {0};
        TEST_ASSERT_TRUE(shift.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(500, report[7], "7h shifts to the last slot");
    }
    {
        Time::resetMonotonicForTests();
        Time::setTestMillis(0);
        AirTime wipe;
        wipe.logAirtime(TX_LOG, 500);
        Time::advanceTestMillis(8u * 3600u * 1000u); // 8 h: memset branch
        uint32_t report[PERIODS_TO_LOG] = {0};
        TEST_ASSERT_TRUE(wipe.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
        for (uint8_t i = 0; i < PERIODS_TO_LOG; i++)
            TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, report[i], "8h wipes rather than rotating");
    }
}

// --- channelUtilization: the 6 x 10 s modular ring --------------------------

// Airtime ages out oldest-first. The ring's index is absolute uptime phase, so
// the oldest bucket is (current + 1) % N, never index N-1 - the same convention
// getSilentMinutes() walks on the other ring. Stated as a property so it holds
// at any geometry.
void test_channel_utilization_ages_out_oldest_first()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(RX_LOG, 6000); // A: 10% of the window
    Time::advanceTestMillis(15u * 1000u);
    a.logAirtime(RX_LOG, 3000); // B: 5%, logged later, must outlive A

    bool sawBOnly = false;
    for (uint32_t t = 16; t <= 120; t++) {
        Time::advanceTestMillis(1000);
        const float pct = a.channelUtilizationPercent();
        // "A alone" would be 10% with B already gone: that is out-of-order ageing.
        TEST_ASSERT_FALSE_MESSAGE(pct > 9.0f && pct < 11.0f && sawBOnly, "A must not outlive B");
        if (pct > 4.0f && pct < 6.0f)
            sawBOnly = true;
    }
    TEST_ASSERT_TRUE_MESSAGE(sawBOnly, "there must be a window where only the newer airtime remains");
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, a.channelUtilizationPercent());
}

void test_channel_utilization_clears_only_the_buckets_crossed()
{
    Time::setTestMillis(0);
    AirTime a;

    // Logged ON each boundary, so every packet but the first was on air in the bucket BEFORE the one
    // current at completion: 2000 lands with 1000 in bucket 0, 3000 in bucket 1, and so on. The
    // first overlapped boot and is credited whole to bucket 0.
    for (uint32_t b = 0; b < 6; b++) {
        a.logAirtime(RX_LOG, (b + 1) * 1000);
        Time::advanceTestMillis(10u * 1000u);
    }
    // t = 60 s. The spare slot still holds the oldest bucket, and at phase 0 all of it is inside
    // the window - so the reading is every millisecond the true trailing 60 s contains.
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, (1000 + 2000 + 3000 + 4000 + 5000 + 6000) / 600.0f, a.channelUtilizationPercent(),
                                     "the window covers exactly its own length");

    Time::advanceTestMillis(20u * 1000u); // crosses two more
    // t = 80 s: the true window is [20 s, 80 s], which excludes the airtime logged at 10 s and 20 s.
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, (4000 + 5000 + 6000) / 600.0f, a.channelUtilizationPercent(),
                                     "20s must clear exactly two buckets, oldest first");
}

void test_channel_utilization_clear_boundary_is_exactly_six_periods()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(RX_LOG, 6000);

    Time::advanceTestMillis(59u * 1000u);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 10.0f, a.channelUtilizationPercent(), "59s: still inside the window");

    // 60 s is the last instant the airtime is wholly inside the window, and the spare slot is what
    // lets the window say so. It then decays across the following bucket rather than vanishing.
    Time::advanceTestMillis(1000);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 10.0f, a.channelUtilizationPercent(), "60s: still exactly covered");

    Time::advanceTestMillis(10u * 1000u);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 0.0f, a.channelUtilizationPercent(), "70s: the slot is reused");
}

void test_channel_utilization_is_zero_when_nothing_logged()
{
    Time::setTestMillis(0);
    AirTime a;
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, a.channelUtilizationPercent());
    Time::advanceTestMillis(3600u * 1000u);
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, a.channelUtilizationPercent());
}

void test_channel_utilization_decays_proportionally_across_light_sleep()
{
    Time::setTestMillis(0);
    AirTime a;
    AirtimeEvent ev[6];
    for (uint32_t b = 0; b < 6; b++) {
        a.logAirtime(RX_LOG, 1000);
        ev[b].endMs = (uint64_t)b * 10000u;
        ev[b].airtimeMs = 1000;
        Time::advanceTestMillis(10u * 1000u);
    }
    const float full = a.channelUtilizationPercent();
    TEST_ASSERT_TRUE(full > 0.0f);

    Time::advanceTestMillis(30u * 1000u); // asleep: not one call for half the window

    const float after = a.channelUtilizationPercent();
    const float truth = expectedUtilisation(ev, 6, 90000, 60000);
    snprintf(g_msg, sizeof(g_msg), "before %.4f%%, after a 30s gap %.4f%%, oracle %.4f%%", full, after, truth);
    TEST_ASSERT_TRUE_MESSAGE(after < full, g_msg);
    // Whole buckets shed, so the survivors are exactly what was still on air in the last 60 s. This
    // was briefly unreachable: splitting a packet across the buckets it occupied exposed a coverage
    // deficit that whole-packet attribution had been masking, and only the spare slot closes it.
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, truth, after, g_msg);
}

// Hold wall time and airtime fixed, vary only how often the class is polled,
// and assert the answer does not move. Fails if rotation moves back into
// runOnce() only.
void test_channel_utilization_is_independent_of_scheduler_rate()
{
    Time::setTestMillis(0);
    AirTime polledOften;
    AirTime polledOnce;

    for (uint32_t s = 0; s < 45; s++) {
        polledOften.logAirtime(RX_LOG, 200);
        polledOnce.logAirtime(RX_LOG, 200);
        Time::advanceTestMillis(1000);
        (void)polledOften.channelUtilizationPercent(); // once a second
    }

    snprintf(g_msg, sizeof(g_msg), "polled 45x: %.4f%%, polled once: %.4f%%", polledOften.channelUtilizationPercent(),
             polledOnce.channelUtilizationPercent());
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, polledOnce.channelUtilizationPercent(), polledOften.channelUtilizationPercent(),
                                     g_msg);
}

// A percentage of a fixed window cannot exceed 100. Holds for every preset
// whose packets fit inside a bucket; LONG_SLOW is characterised below.
void test_channel_utilization_never_exceeds_100_percent()
{
    Time::setTestMillis(0);
    AirTime a;

    float peak = 0.0f;
    for (uint32_t s = 0; s < 200; s++) {
        a.logAirtime(RX_LOG, 1000); // a fully saturated channel: 1000ms of airtime per second
        Time::advanceTestMillis(1000);
        const float pct = a.channelUtilizationPercent();
        if (pct > peak)
            peak = pct;
    }
    snprintf(g_msg, sizeof(g_msg), "peak reading was %.4f%%", peak);
    TEST_ASSERT_TRUE_MESSAGE(peak <= 100.01f, g_msg);
}

void test_channel_utilization_counts_each_packet_once()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(TX_LOG, 1000);
    a.logAirtime(RX_LOG, 2000);
    a.logAirtime(RX_ALL_LOG, 3000);

    // 6000ms of the 60s window, counted once each.
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, a.channelUtilizationPercent());
}

// The window covers exactly the length its denominator claims. The spare slot holds the bucket that
// is only partly expired, and the read counts the fraction of it still inside the window, so
// coverage is (N-1)p + phase + (p - phase) = Np rather than falling short by the phase.
void test_channel_utilization_covers_its_denominator()
{
    Time::setTestMillis(0);
    AirTime a;

    AirtimeEvent ev[61];
    size_t n = 0;
    for (uint32_t s = 0; s < 60; s++) {
        a.logAirtime(RX_LOG, 100);
        ev[n].endMs = (uint64_t)s * 1000;
        ev[n].airtimeMs = 100;
        n++;
        Time::advanceTestMillis(1000);
    }
    // t = 60 000 ms, phase 0: the bucket holding t=0..9 has just been reused.
    const float truth = expectedUtilisation(ev, n, 60000, 60000);
    const float reported = a.channelUtilizationPercent();

    snprintf(g_msg, sizeof(g_msg), "oracle %.4f%%, reported %.4f%% (deficit %.4f pp)", truth, reported, truth - reported);
    TEST_ASSERT_TRUE_MESSAGE(truth > 9.5f, g_msg); // a steady 10% load, less the event on the window edge
    TEST_ASSERT_TRUE_MESSAGE(fabsf(reported - truth) < 0.5f, g_msg);
}

// The same, stated as jitter: under a steady load the reading now holds across the bucket phase
// instead of sweeping with it, because what the current bucket has not yet collected is exactly what
// the expiring one still contributes.
void test_channel_utilization_holds_steady_across_bucket_phase()
{
    Time::setTestMillis(0);
    AirTime a;
    for (uint32_t s = 0; s < 60; s++) {
        a.logAirtime(RX_LOG, 100);
        Time::advanceTestMillis(1000);
    }

    float lo = 1000.0f, hi = 0.0f;
    for (uint32_t s = 0; s < 10; s++) { // one full bucket period of phases
        const float pct = a.channelUtilizationPercent();
        if (pct < lo)
            lo = pct;
        if (pct > hi)
            hi = pct;
        a.logAirtime(RX_LOG, 100);
        Time::advanceTestMillis(1000);
    }

    snprintf(g_msg, sizeof(g_msg), "steady 10%% load reads %.4f%%..%.4f%% across bucket phase", lo, hi);
    TEST_ASSERT_TRUE_MESSAGE(lo > 9.5f, g_msg);      // no longer under-reports at the start of a bucket
    TEST_ASSERT_TRUE_MESSAGE(hi <= 10.05f, g_msg);   // nor over-reports by the end of it
    TEST_ASSERT_TRUE_MESSAGE(hi - lo < 0.5f, g_msg); // the sawtooth is what interpolation removes
}

// A saturated channel is 100.0% occupied, and no window may report more than its own length. Held
// by construction rather than by a clamp: a packet is credited only to the buckets it was actually
// on air in, so a bucket cannot hold more than its own period.
void test_channel_utilization_never_exceeds_100_percent_on_long_slow()
{
    Time::setTestMillis(0);
    AirTime a;

    const uint32_t LONG_SLOW_MAX_MS = 14164;
    float peak = 0.0f;
    for (uint32_t i = 0; i < 40; i++) {
        Time::advanceTestMillis(LONG_SLOW_MAX_MS); // back-to-back: the channel is 100% busy
        a.logAirtime(RX_LOG, LONG_SLOW_MAX_MS);
        const float pct = a.channelUtilizationPercent();
        if (pct > peak)
            peak = pct;
    }

    snprintf(g_msg, sizeof(g_msg), "true occupancy 100%%, peak reading %.4f%%", peak);
    TEST_ASSERT_TRUE_MESSAGE(peak <= 100.0f, g_msg);
}

// --- utilizationTX: the 60 x 60 s modular ring ------------------------------

void test_tx_utilization_ages_out_oldest_first()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(TX_LOG, 60000); // A
    Time::advanceTestMillis(15u * 60u * 1000u);
    a.logAirtime(TX_LOG, 30000); // B, newer and smaller

    bool sawBOnly = false;
    for (uint32_t m = 16; m <= 120; m++) {
        Time::advanceTestMillis(60u * 1000u);
        const float pct = a.utilizationTXPercent();
        const float bOnly = 30000.0f / (60.0f * 60.0f * 1000.0f) * 100.0f;
        TEST_ASSERT_FALSE_MESSAGE(sawBOnly && pct > bOnly * 1.5f, "A must not outlive B");
        if (pct > bOnly * 0.9f && pct < bOnly * 1.1f)
            sawBOnly = true;
    }
    TEST_ASSERT_TRUE_MESSAGE(sawBOnly, "there must be a window where only the newer airtime remains");
}

void test_tx_utilization_clears_only_the_minutes_crossed()
{
    Time::setTestMillis(0);
    AirTime a;
    for (uint32_t m = 0; m < 4; m++) {
        a.logAirtime(TX_LOG, (m + 1) * 1000);
        Time::advanceTestMillis(60u * 1000u);
    }
    const float all = (1000 + 2000 + 3000 + 4000) / (float)MS_IN_HOUR * 100.0f;
    TEST_ASSERT_FLOAT_WITHIN(0.001f, all, a.utilizationTXPercent());

    // t = 60 min. The spare slot still holds minute 0, and at phase 0 all of it is inside the hour,
    // so nothing is lost: every millisecond logged is genuinely within the true trailing hour.
    Time::advanceTestMillis(56u * 60u * 1000u);
    const float withoutFirst = (1000 + 2000 + 3000 + 4000) / (float)MS_IN_HOUR * 100.0f;
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.001f, withoutFirst, a.utilizationTXPercent(),
                                     "only the crossed minute buckets are cleared");
}

void test_tx_utilization_clear_boundary_is_exactly_sixty_minutes()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 36000);

    Time::advanceTestMillis(59u * 60u * 1000u);
    TEST_ASSERT_TRUE_MESSAGE(a.utilizationTXPercent() > 0.0f, "59 min: still inside the hour");

    Time::advanceTestMillis(60u * 1000u);
    TEST_ASSERT_TRUE_MESSAGE(a.utilizationTXPercent() > 0.0f, "60 min: still exactly covered");

    Time::advanceTestMillis(60u * 1000u);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.0001f, 0.0f, a.utilizationTXPercent(), "61 min: the slot is reused");
}

void test_tx_utilization_counts_only_transmissions()
{
    Time::setTestMillis(0);
    AirTime a;

    a.logAirtime(RX_LOG, MS_IN_HOUR / 2);
    a.logAirtime(RX_ALL_LOG, MS_IN_HOUR / 2);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.0001f, 0.0f, a.utilizationTXPercent(),
                                     "received airtime must never reach the duty-cycle figure");

    a.logAirtime(TX_LOG, 36000);
    TEST_ASSERT_TRUE(a.utilizationTXPercent() > 0.0f);
}

// The hour window reports what was actually on air in it. This carried the same deficit as the
// channel window, 10x smaller because N is 60 rather than 6; the spare slot removes both.
void test_tx_utilization_matches_the_truth()
{
    Time::setTestMillis(0);
    AirTime a;
    for (uint32_t m = 0; m < 60; m++) {
        a.logAirtime(TX_LOG, 1000);
        Time::advanceTestMillis(60u * 1000u);
    }
    // 60 000 ms of TX in the hour just elapsed = 1.6667% true.
    const float truth = 60000.0f / (float)MS_IN_HOUR * 100.0f;
    const float reported = a.utilizationTXPercent();

    snprintf(g_msg, sizeof(g_msg), "true %.4f%%, reported %.4f%%", truth, reported);
    TEST_ASSERT_TRUE_MESSAGE(fabsf(reported - truth) < 0.01f, g_msg);
}

// --- TX gates ----------------------------------------------------------------

void test_isTxAllowedChannelUtil_polite_threshold_is_lower()
{
    Time::setTestMillis(120u * 1000u);
    AirTime a;
    a.logAirtime(RX_LOG, 18000); // 30% of the 60s window

    TEST_ASSERT_TRUE_MESSAGE(a.isTxAllowedChannelUtil(false), "30% is under the 40% default");
    TEST_ASSERT_FALSE_MESSAGE(a.isTxAllowedChannelUtil(true), "30% is over the 25% polite limit");
}

// The compare is `< percentage`, so exactly the threshold must block.
void test_isTxAllowedChannelUtil_boundary_is_exclusive()
{
    Time::setTestMillis(120u * 1000u);
    AirTime a;
    a.logAirtime(RX_LOG, 24000); // exactly 40.0%

    TEST_ASSERT_FLOAT_WITHIN(0.001f, 40.0f, a.channelUtilizationPercent());
    TEST_ASSERT_FALSE_MESSAGE(a.isTxAllowedChannelUtil(false), "exactly 40.0% must block, not allow");
}

void test_isRoutineBroadcastAllowed_allows_when_override_is_set()
{
    Time::setTestMillis(0);
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    config.lora.override_duty_cycle = true;
    initRegion();
    AirTime a;
    a.logAirtime(TX_LOG, MS_IN_HOUR); // 100% TX utilisation

    TEST_ASSERT_TRUE(a.isRoutineBroadcastAllowed());
    config.lora.override_duty_cycle = false;
}

void test_isRoutineBroadcastAllowed_allows_when_the_region_is_unlimited()
{
    Time::setTestMillis(0);
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    config.lora.override_duty_cycle = false;
    initRegion();
    AirTime a;
    a.logAirtime(TX_LOG, MS_IN_HOUR);

    TEST_ASSERT_TRUE_MESSAGE(getEffectiveDutyCycle() >= 100.0f, "US has no duty cycle limit");
    TEST_ASSERT_TRUE(a.isRoutineBroadcastAllowed());
}

// Routine broadcasts get the first half of the allowance, not the whole of it.
void test_isRoutineBroadcastAllowed_blocks_at_half_the_duty_cycle()
{
    Time::setTestMillis(0);
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    config.lora.override_duty_cycle = false;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    initRegion();
    const float duty = getEffectiveDutyCycle(); // 2.5% for a non-router on EU_866
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.5f, duty);

    AirTime a;
    // 40% of the allowance: under half, so still allowed.
    a.logAirtime(TX_LOG, (uint32_t)(MS_IN_HOUR * duty / 100.0f * 0.40f));
    TEST_ASSERT_TRUE_MESSAGE(a.isRoutineBroadcastAllowed(), "40% of the allowance is under the routine half");

    // Push past half.
    a.logAirtime(TX_LOG, (uint32_t)(MS_IN_HOUR * duty / 100.0f * 0.30f));
    TEST_ASSERT_FALSE_MESSAGE(a.isRoutineBroadcastAllowed(), "70% of the allowance is over the routine half");
}

// Two thresholds ride on one figure: isRoutineBroadcastAllowed() stops at half the
// duty cycle, while Router::send() admits up to the whole of it. There is a
// band where routine traffic is held back and a user packet still goes - pinning
// it here means an accuracy change has to be evaluated against both.
void test_router_send_gate_uses_the_whole_duty_cycle()
{
    Time::setTestMillis(0);
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    config.lora.override_duty_cycle = false;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    initRegion();
    const float duty = getEffectiveDutyCycle();
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.5f, duty);

    AirTime a;
    a.logAirtime(TX_LOG, (uint32_t)(MS_IN_HOUR * duty / 100.0f * 0.70f));

    TEST_ASSERT_FALSE_MESSAGE(a.isRoutineBroadcastAllowed(), "the routine gate blocks at 70% of the allowance");
    TEST_ASSERT_TRUE_MESSAGE(a.utilizationTXPercent() < duty,
                             "...while the figure is still under the whole duty cycle Router::send() uses");
    TEST_ASSERT_FALSE_MESSAGE(a.wouldExceedDutyCycle(0, duty), "the hard gate still admits at 70% of the allowance");

    const uint32_t allowanceMs = (uint32_t)(MS_IN_HOUR * duty / 100.0f);
    AirTime b;
    b.logAirtime(TX_LOG, allowanceMs);
    TEST_ASSERT_FALSE_MESSAGE(b.wouldExceedDutyCycle(0, duty), "exactly the duty cycle is admitted");
    b.logAirtime(TX_LOG, 1);
    TEST_ASSERT_TRUE_MESSAGE(b.wouldExceedDutyCycle(0, duty), "1 ms over the duty cycle is refused");
}

// A routine broadcaster asks before it has a packet, so the gate admits the preset's widest frame
// in its place. That figure comes from the radio through the global router; with neither, it is 0
// and the gate degrades to the bare figure, which is what every case above exercises.
class WidestFrameRadio : public RadioInterface
{
  public:
    uint32_t widestMs = 0;
    ErrorCode send(meshtastic_MeshPacket *p) override
    {
        packetPool.release(p);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t, bool = false) override { return widestMs; }
};

// Function-local statics: Router's constructor asserts a global lock is not yet allocated, so at
// most one may ever be built in this process.
static WidestFrameRadio *installWidestFrameRadio()
{
    static Router *r = nullptr;
    static WidestFrameRadio *radio = nullptr;
    if (!r) {
        r = new Router();
        radio = new WidestFrameRadio();
        r->addInterface(std::unique_ptr<RadioInterface>(radio));
    }
    router = r;
    return radio;
}

void test_getMaxPacketAirtimeMsec_is_zero_without_a_radio()
{
    router = nullptr;
    TEST_ASSERT_EQUAL_UINT32(0, getMaxPacketAirtimeMsec());
}

void test_isRoutineBroadcastAllowed_admits_the_widest_frame_not_the_bare_figure()
{
    Time::setTestMillis(600u * 1000u);
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    config.lora.override_duty_cycle = false;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    initRegion();
    const uint32_t shareMs = (uint32_t)(MS_IN_HOUR * getEffectiveDutyCycle() / 100.0f * 0.5f); // 45 000 ms

    WidestFrameRadio *radio = installWidestFrameRadio();
    radio->widestMs = 2034; // LONG_FAST
    TEST_ASSERT_EQUAL_UINT32(2034, getMaxPacketAirtimeMsec());

    AirTime a;
    a.logAirtime(TX_LOG, shareMs - 1000); // 1 s of the routine share left

    TEST_ASSERT_TRUE_MESSAGE(a.utilizationTXPercent() < getEffectiveDutyCycle() * 0.5f, "the bare figure is under the share");
    TEST_ASSERT_FALSE_MESSAGE(a.isRoutineBroadcastAllowed(), "...but a LONG_FAST frame would not fit in what is left");

    radio->widestMs = 900;
    TEST_ASSERT_TRUE_MESSAGE(a.isRoutineBroadcastAllowed(), "a frame that fits is admitted");
    radio->widestMs = 1000;
    TEST_ASSERT_TRUE_MESSAGE(a.isRoutineBroadcastAllowed(), "exactly what is left is admitted");
    radio->widestMs = 1001;
    TEST_ASSERT_FALSE_MESSAGE(a.isRoutineBroadcastAllowed(), "one ms more is not");

    router = nullptr;
}

// getEffectiveDutyCycle() special-cases EU_866 by role. Every other region -
// including EU_868, one digit away - takes the generic myRegion->dutyCycle path.
void test_effective_duty_cycle_special_case_is_eu_866_only()
{
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_866;
    initRegion();
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    const float eu866Client = getEffectiveDutyCycle();
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    const float eu866Router = getEffectiveDutyCycle();
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 2.5f, eu866Client);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 10.0f, eu866Router, "EU_866 is role-dependent");

    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    initRegion();
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    const float eu868Client = getEffectiveDutyCycle();
    config.device.role = meshtastic_Config_DeviceConfig_Role_ROUTER;
    const float eu868Router = getEffectiveDutyCycle();
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, eu868Client, eu868Router, "EU_868 must NOT be role-dependent");

    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
}

// --- getSilentMinutes() ------------------------------------------------------
//
// The contract is a promise about the future: after the answer's worth of silence the node may
// transmit, and a minute earlier it may not. Everything below is checked against that promise by
// replaying a scenario and advancing the injected clock - never against a second copy of the walk,
// which would only ever agree with itself.

// Whole-ms time-on-air from the standard LoRa formula at Meshtastic's 16-symbol preamble, 237-byte
// frames except where noted. The first and last lie outside modemPresetToParams(); they bound what
// a bucket can see, from a quantum below a millisecond of resolution to one packet that nearly
// fills a minute. Each profile's load is sized to about 12% of the hour, so it is over both the
// 2.5% and the 10% duty cycle, and never more than 60 s of TX in any one minute.
struct TxProfile {
    const char *name;
    uint32_t packetMs;
    uint16_t packetsPerMinute;
    uint8_t minutes;
};

static const TxProfile kProfiles[] = {
    {"SF5/BW500 16B (sub-preset)", 4, 2700, 40},  // 4.4 ms - 22k packets fill a 2.5% hour
    {"SHORT_TURBO SF7/BW500", 96, 112, 40},       // 95.6 ms
    {"MEDIUM_TURBO SF9/BW500", 300, 36, 40},      // 300.3 ms
    {"LONG_FAST SF11/BW250", 2034, 5, 42},        // 2033.7 ms
    {"TINY_SLOW SF8/BW15.6/CR6", 8341, 4, 13},    // 8340.5 ms
    {"LONG_SLOW SF12/BW125/CR8", 13509, 4, 8},    // 13508.6 ms - 54 s of TX in a 60 s bucket
    {"SF12/BW31.25/CR8 (mythical)", 54034, 1, 8}, // 54034.4 ms - one packet, 90% of a bucket
};
static const size_t kProfileCount = sizeof(kProfiles) / sizeof(kProfiles[0]);

// A scenario is fully described by these numbers, so it rebuilds byte-identically and can be
// measured twice: once for the answer, once for what the answer promised.
struct Scenario {
    uint32_t phaseSecs; // uptime of the first packet, i.e. where in the ring the load lands
    uint32_t packetMs;
    uint16_t packetsPerMinute;
    uint8_t minutes;
};

static Scenario scenarioFor(const TxProfile &p, uint32_t phaseSecs)
{
    return Scenario{phaseSecs, p.packetMs, p.packetsPerMinute, p.minutes};
}

// Leaves the clock in the last minute of the load, which is where a real caller would be.
static void layDownTx(AirTime &a, const Scenario &s)
{
    for (uint8_t m = 0; m < s.minutes; m++) {
        for (uint16_t i = 0; i < s.packetsPerMinute; i++)
            a.logAirtime(TX_LOG, s.packetMs);
        if (m + 1 < s.minutes)
            Time::advanceTestMillis(60u * 1000u);
    }
}

static uint8_t silentMinutesFor(const Scenario &s, float dutyCycle)
{
    Time::resetMonotonicForTests();
    Time::setTestMillis(s.phaseSecs * 1000u);
    AirTime a;
    layDownTx(a, s);
    return a.getSilentMinutes(dutyCycle);
}

// Replays the scenario, lets `minutes` of silence actually elapse, and reports what the gate in
// Router::send() would read at that point.
static float txPercentAfterSilence(const Scenario &s, uint8_t minutes)
{
    Time::resetMonotonicForTests();
    Time::setTestMillis(s.phaseSecs * 1000u);
    AirTime a;
    layDownTx(a, s);
    if (minutes)
        Time::advanceTestMillis((uint32_t)minutes * 60u * 1000u);
    return a.utilizationTXPercent();
}

// Both halves of the promise: enough silence, and no more than enough.
static void assertSilentMinutesIsExact(const Scenario &s, float dutyCycle, const char *what)
{
    const uint8_t m = silentMinutesFor(s, dutyCycle);

    const float atM = txPercentAfterSilence(s, m);
    snprintf(g_msg, sizeof(g_msg), "%s @%us/%.1f%%: after the %u min it asked for, %.5f%% remains", what, s.phaseSecs, dutyCycle,
             m, atM);
    TEST_ASSERT_TRUE_MESSAGE(atM <= dutyCycle, g_msg);

    if (m > 0) {
        const float atPrev = txPercentAfterSilence(s, (uint8_t)(m - 1));
        snprintf(g_msg, sizeof(g_msg), "%s @%us/%.1f%%: %u min already sufficed (%.5f%%), it asked for %u", what, s.phaseSecs,
                 dutyCycle, m - 1, atPrev, m);
        TEST_ASSERT_TRUE_MESSAGE(atPrev > dutyCycle, g_msg);
    }
}

void test_getSilentMinutes_returns_zero_when_under_the_limit()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 1000); // 0.028% of the hour, far below any duty cycle
    TEST_ASSERT_EQUAL_UINT8(0, a.getSilentMinutes(2.5f));
}

// It reads the ring itself, so there is no longer a figure a caller can pass that disagrees with
// the buckets. An empty ring owes no silence, whatever the caller believes.
void test_getSilentMinutes_reads_the_ring_rather_than_a_caller_figure()
{
    Time::setTestMillis(0);
    AirTime a;
    TEST_ASSERT_EQUAL_UINT8(0, a.getSilentMinutes(2.5f));
}

// The defect this replaces: the old walk read utilizationTX from index 59 down, treating the index
// as an age. It is a modular ring indexed by minute phase, so identical traffic used to give
// different answers depending on where in the hour the node happened to be.
void test_getSilentMinutes_is_independent_of_ring_phase()
{
    uint8_t first = 0;
    for (uint32_t phase = 0; phase < 60; phase++) {
        const Scenario s = {phase * 60u + 17u, 2034, 5, 42}; // LONG_FAST
        const uint8_t m = silentMinutesFor(s, 2.5f);
        if (phase == 0)
            first = m;
        snprintf(g_msg, sizeof(g_msg), "minute phase %u answered %u, phase 0 answered %u", phase, m, first);
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(first, m, g_msg);
    }
}

// Within a minute the answer MAY move, by at most one minute, and that is not a defect. A frame is
// credited to the minutes it was actually on air in, so where the traffic sits inside the minute
// genuinely changes which minutes hold it - a 13.5 s frame starting at :52 lands partly in the next
// minute. This asserted exact equality while airtime was credited whole to the completing minute;
// that invariant held only because the attribution was wrong. The bound is the real property.
void test_getSilentMinutes_varies_by_at_most_a_minute_with_the_sub_minute_offset()
{
    uint8_t lo = 255, hi = 0;
    for (uint32_t secs = 0; secs < 60; secs += 7) {
        const Scenario s = {23u * 60u + secs, 13509, 4, 8}; // LONG_SLOW
        const uint8_t m = silentMinutesFor(s, 2.5f);
        lo = std::min(lo, m);
        hi = std::max(hi, m);
    }
    snprintf(g_msg, sizeof(g_msg), "sub-minute offset moved the answer from %u to %u", lo, hi);
    TEST_ASSERT_TRUE_MESSAGE(hi - lo <= 1, g_msg);
}

// The headline sweep: every profile, at phases that cross the ring wrap, against both duty cycles
// a real region imposes. Every case is settled by letting the time actually pass.
void test_getSilentMinutes_is_exact_across_the_preset_spectrum()
{
    static const uint32_t phases[] = {0, 59, 1801, 3600};
    static const float dutyCycles[] = {2.5f, 10.0f};

    for (size_t p = 0; p < kProfileCount; p++)
        for (size_t ph = 0; ph < sizeof(phases) / sizeof(phases[0]); ph++)
            for (size_t d = 0; d < sizeof(dutyCycles) / sizeof(dutyCycles[0]); d++)
                assertSilentMinutesIsExact(scenarioFor(kProfiles[p], phases[ph]), dutyCycles[d], kProfiles[p].name);
}

// Being early is the failure that matters: it tells the user to transmit into a live lockout. The
// sweep above proves exactness at four phases; this states the one-sided half over a finer net.
void test_getSilentMinutes_is_never_early()
{
    for (size_t p = 0; p < kProfileCount; p++) {
        for (uint32_t phase = 0; phase < 3600; phase += 400) {
            const Scenario s = scenarioFor(kProfiles[p], phase);
            const uint8_t m = silentMinutesFor(s, 2.5f);
            const float after = txPercentAfterSilence(s, m);
            snprintf(g_msg, sizeof(g_msg), "%s @%us: answered %u min, still %.5f%% after it", kProfiles[p].name, phase, m, after);
            TEST_ASSERT_TRUE_MESSAGE(after <= 2.5f, g_msg);
        }
    }
}

void test_getSilentMinutes_never_returns_zero_when_over_the_limit()
{
    for (size_t p = 0; p < kProfileCount; p++) {
        for (uint32_t phase = 0; phase < 3600; phase += 331) {
            const Scenario s = scenarioFor(kProfiles[p], phase);

            Time::resetMonotonicForTests();
            Time::setTestMillis(s.phaseSecs * 1000u);
            AirTime a;
            layDownTx(a, s);
            const float pct = a.utilizationTXPercent();
            TEST_ASSERT_TRUE_MESSAGE(pct > 2.5f, "the profile must put the node over the limit");

            const uint8_t m = a.getSilentMinutes(2.5f);
            snprintf(g_msg, sizeof(g_msg), "%s @%us: %.5f%% is over 2.5%% but it asked for no silence", kProfiles[p].name, phase,
                     pct);
            TEST_ASSERT_TRUE_MESSAGE(m > 0, g_msg);
        }
    }
}

// Hand-computed, so a sign error cannot hide behind an oracle that shares it. Twenty LONG_FAST
// frames at uptime 630 s were all on air inside minute 10, and minute 10 is the last to age out, so
// the answer is a full hour - not the 59 the old walk returned. Sized in real packets rather than
// one 120 s burst: no frame is 120 s, and since a packet is now credited to the minutes it actually
// occupied, an unphysical one would simply spread across three of them.
void test_getSilentMinutes_counts_from_the_oldest_bucket()
{
    Time::setTestMillis(630u * 1000u);
    AirTime a;
    for (uint8_t i = 0; i < 20; i++)
        a.logAirtime(TX_LOG, 2034); // 40,680 ms, comfortably over a 1% hour

    TEST_ASSERT_TRUE(a.utilizationTXPercent() > 1.0f);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(60, a.getSilentMinutes(1.0f), "the current minute ages out last");
}

// The extreme the slowest profile exists to reach: one 54 s SF12/BW31.25 frame is 1.5% of the hour
// on its own, and only the minute holding it can clear it. Logged at 1259 s, five seconds before
// the minute ends, so the whole frame sits inside minute 20 rather than straddling into 19.
void test_getSilentMinutes_waits_a_full_hour_when_the_current_bucket_alone_exceeds_the_limit()
{
    Time::setTestMillis(1259u * 1000u);
    AirTime a;
    a.logAirtime(TX_LOG, 54034);
    TEST_ASSERT_TRUE(a.utilizationTXPercent() > 1.0f);
    TEST_ASSERT_EQUAL_UINT8(60, a.getSilentMinutes(1.0f));
}

// It used to read the ring without rotating it, and was right only because its one caller had just
// called utilizationTXPercent(). Nothing here calls anything else first.
void test_getSilentMinutes_syncs_its_own_window()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 200000); // 5.6% of an hour, well over the limit

    Time::advanceTestMillis(61u * 60u * 1000u); // the whole window has aged out

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, a.getSilentMinutes(2.5f), "must rotate the ring itself, not trust the caller");
}

// The same promise across the 49.7-day millis() wrap, stepped the way the main loop steps it.
void test_getSilentMinutes_is_exact_across_the_millis_wrap()
{
    Time::resetMonotonicForTests();
    Time::setTestMillis(0xFFFFFFFFu - (120u * 1000u));
    Time::serviceMonotonic();
    AirTime a;
    for (uint8_t i = 0; i < 42; i++) {
        for (uint8_t k = 0; k < 5; k++)
            a.logAirtime(TX_LOG, 2034); // LONG_FAST, five a minute
        Time::advanceTestMillis(60u * 1000u);
        Time::serviceMonotonic();
    }
    TEST_ASSERT_TRUE_MESSAGE(a.utilizationTXPercent() > 2.5f, "the scenario must actually be over the limit");

    const uint8_t m = a.getSilentMinutes(2.5f);
    Time::advanceTestMillis((uint32_t)m * 60u * 1000u);
    Time::serviceMonotonic();

    const float after = a.utilizationTXPercent();
    snprintf(g_msg, sizeof(g_msg), "across the wrap: asked for %u min, left %.5f%%", m, after);
    TEST_ASSERT_TRUE_MESSAGE(after <= 2.5f, g_msg);
}

// 4 ms packets against a 90,000 ms budget: each is 0.00011% of the hour, and the answer still has
// to be exact. The old float-percent subtraction accumulated rounding over its 60 steps at this
// scale; a sum in whole ms does not.
void test_getSilentMinutes_is_exact_at_sub_millisecond_packet_scale()
{
    const Scenario s = {97u * 60u, 4, 2700, 40};
    assertSilentMinutesIsExact(s, 2.5f, "4 ms quanta");
    assertSilentMinutesIsExact(s, 10.0f, "4 ms quanta");
}

// The answer is the complement of Router::send()'s gate, so a stricter duty cycle can never ask for
// less silence than a looser one on the same ring.
void test_getSilentMinutes_is_monotonic_in_the_duty_cycle()
{
    static const float dutyCycles[] = {0.5f, 1.0f, 2.5f, 5.0f, 10.0f, 20.0f};
    uint8_t prev = 61;
    for (size_t d = 0; d < sizeof(dutyCycles) / sizeof(dutyCycles[0]); d++) {
        const Scenario s = {777, 2034, 5, 42};
        const uint8_t m = silentMinutesFor(s, dutyCycles[d]);
        snprintf(g_msg, sizeof(g_msg), "%.1f%% asked for %u min, the stricter limit asked for %u", dutyCycles[d], m, prev);
        TEST_ASSERT_TRUE_MESSAGE(m <= prev, g_msg);
        prev = m;
    }
}

// --- admission: wouldExceedDutyCycle() and the proposed-packet form of getSilentMinutes() ----
//
// Router::send() used to compare the hour's figure to the limit and let the packet through if it
// was under - so the packet that crossed the line always went out, and only the NEXT one was
// refused. Admission counts the packet's own airtime, so the crossing packet is the refused one.

// 2.5% is a 90 000 ms allowance. With 63 000 ms already spent, exactly 27 000 ms more sits on the
// line and is admitted; one more millisecond is not.
void test_wouldExceedDutyCycle_counts_the_proposed_packet_and_the_boundary_is_inclusive()
{
    Time::setTestMillis(600u * 1000u);
    AirTime a;
    a.logAirtime(TX_LOG, 63000);

    TEST_ASSERT_FALSE_MESSAGE(a.wouldExceedDutyCycle(0, 2.5f), "70% spent, nothing proposed: under");
    TEST_ASSERT_FALSE_MESSAGE(a.wouldExceedDutyCycle(27000, 2.5f), "exactly the remaining allowance is admitted");
    TEST_ASSERT_TRUE_MESSAGE(a.wouldExceedDutyCycle(27001, 2.5f), "one ms past the allowance is refused");
}

// The band the old gate got wrong: the ring alone is under the limit, so the old compare admitted
// the packet and the figure landed over. Now the packet is refused and owes silence.
void test_wouldExceedDutyCycle_refuses_the_packet_that_would_cross_the_line()
{
    Time::setTestMillis(600u * 1000u);
    AirTime a;
    a.logAirtime(TX_LOG, 80000); // 2.22% of the hour: under 2.5%

    TEST_ASSERT_TRUE_MESSAGE(a.utilizationTXPercent() < 2.5f, "the ring alone is under the limit");
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, a.getSilentMinutes(2.5f), "...so with nothing proposed it owes no silence");
    TEST_ASSERT_TRUE_MESSAGE(a.wouldExceedDutyCycle(20000, 2.5f), "but 20 s more would cross it");
    TEST_ASSERT_TRUE_MESSAGE(a.getSilentMinutes(2.5f, 20000) > 0, "...so that packet owes silence");
}

// The two are one decision seen from two sides: silence is owed exactly when admission is refused.
void test_getSilentMinutes_is_zero_exactly_when_wouldExceedDutyCycle_is_false()
{
    static const uint32_t proposals[] = {0, 1, 1000, 20000, 27000, 27001, 60000};
    Time::setTestMillis(600u * 1000u);
    AirTime a;
    a.logAirtime(TX_LOG, 63000);

    for (size_t i = 0; i < sizeof(proposals) / sizeof(proposals[0]); i++) {
        const bool refused = a.wouldExceedDutyCycle(proposals[i], 2.5f);
        const uint8_t owed = a.getSilentMinutes(2.5f, proposals[i]);
        snprintf(g_msg, sizeof(g_msg), "proposing %u ms: refused=%d but owes %u min", proposals[i], refused, owed);
        TEST_ASSERT_TRUE_MESSAGE(refused == (owed > 0), g_msg);
    }
}

// Replays the scenario, lets `minutes` of silence elapse, and asks admission for the packet.
static bool wouldExceedAfterSilence(const Scenario &s, uint8_t minutes, uint32_t proposedMs, float dutyCycle)
{
    Time::resetMonotonicForTests();
    Time::setTestMillis(s.phaseSecs * 1000u);
    AirTime a;
    layDownTx(a, s);
    if (minutes)
        Time::advanceTestMillis((uint32_t)minutes * 60u * 1000u);
    return a.wouldExceedDutyCycle(proposedMs, dutyCycle);
}

// The promise, with a packet attached: after the answer's worth of silence the packet is admitted,
// and a minute earlier it is not. Checked by replay against the gate itself, across the presets,
// each proposing one of its own frames.
void test_getSilentMinutes_with_a_proposed_packet_keeps_its_promise()
{
    for (size_t i = 0; i < kProfileCount; i++) {
        const Scenario s = scenarioFor(kProfiles[i], 777);
        const uint32_t proposed = kProfiles[i].packetMs;

        Time::resetMonotonicForTests();
        Time::setTestMillis(s.phaseSecs * 1000u);
        AirTime a;
        layDownTx(a, s);
        const uint8_t m = a.getSilentMinutes(10.0f, proposed);
        const uint8_t bare = a.getSilentMinutes(10.0f);
        snprintf(g_msg, sizeof(g_msg), "%s: with a frame attached asked %u, bare asked %u", kProfiles[i].name, m, bare);
        TEST_ASSERT_TRUE_MESSAGE(m >= bare, g_msg);

        snprintf(g_msg, sizeof(g_msg), "%s: after the %u min it asked for, its own frame is still refused", kProfiles[i].name, m);
        TEST_ASSERT_FALSE_MESSAGE(wouldExceedAfterSilence(s, m, proposed, 10.0f), g_msg);
        if (m > 0) {
            snprintf(g_msg, sizeof(g_msg), "%s: %u min already sufficed, it asked for %u", kProfiles[i].name, m - 1, m);
            TEST_ASSERT_TRUE_MESSAGE(wouldExceedAfterSilence(s, (uint8_t)(m - 1), proposed, 10.0f), g_msg);
        }
    }
}

// --- clock robustness ---------------------------------------------------------

// A gap longer than the window that also crosses the 49.7-day millis() wrap.
void test_survives_heavy_sleep_across_the_wrap()
{
    const uint32_t beforeWrap = 0xFFFFFFFFu - (30u * 1000u);
    Time::setTestMillis(beforeWrap);
    Time::serviceMonotonic();
    AirTime a;
    a.logAirtime(RX_LOG, 6000);
    TEST_ASSERT_TRUE(a.channelUtilizationPercent() > 0.0f);

    Time::advanceTestMillis(120u * 1000u); // wraps, and outlasts the 60s window
    Time::serviceMonotonic();

    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.01f, 0.0f, a.channelUtilizationPercent(),
                                     "a window that outlasts its span must be empty, wrap or not");
}

void test_multi_day_sleep_clears_every_window()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(TX_LOG, 6000);
    a.logAirtime(RX_LOG, 6000);
    a.logAirtime(RX_ALL_LOG, 6000);

    Time::advanceTestMillis(3u * 24u * 3600u * 1000u); // three days
    Time::serviceMonotonic();

    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, a.channelUtilizationPercent());
    TEST_ASSERT_FLOAT_WITHIN(0.0001f, 0.0f, a.utilizationTXPercent());
    uint32_t report[PERIODS_TO_LOG] = {0};
    const reportTypes types[] = {TX_LOG, RX_LOG, RX_ALL_LOG};
    for (uint8_t t = 0; t < 3; t++) {
        TEST_ASSERT_TRUE(a.airtimeReport(types[t], report, PERIODS_TO_LOG));
        for (uint8_t i = 0; i < PERIODS_TO_LOG; i++)
            TEST_ASSERT_EQUAL_UINT32(0, report[i]);
    }
}

// getUptimeSecs() is monotonic by construction. If it ever stops being, the
// elapsed calculation underflows to a huge value, which trips every >= branch
// and clears the windows. Benign, and pinned so a swap back to bare millis()
// fails loudly rather than corrupting buckets.
void test_backwards_uptime_degrades_safely()
{
    // Step by the wrap, which is the size the regression would actually produce: uptime falls from
    // 4294967s to 0. A smaller backwards step leaves elapsedAirtimePeriods at 0, so the hourly
    // report below is never reached - which is what this case used to miss.
    Time::setTestMillis(UINT32_MAX);
    AirTime a;
    a.logAirtime(TX_LOG, 6000);
    TEST_ASSERT_TRUE(a.channelUtilizationPercent() > 0.0f);

    Time::setTestMillis(0); // the wrap, as a naive millis() clock would present it

    const float pct = a.channelUtilizationPercent();
    snprintf(g_msg, sizeof(g_msg), "channel utilisation after the wrap: %.4f%%", pct);
    TEST_ASSERT_FLOAT_WITHIN_MESSAGE(0.0001f, 0.0f, pct, g_msg);

    uint32_t report[PERIODS_TO_LOG] = {0};
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    for (uint32_t i = 0; i < PERIODS_TO_LOG; i++)
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, report[i], "every hourly bucket clears across the wrap");
}

// --- the lock ----------------------------------------------------------------------------------

// No single public method may take the lock twice: a second Held on the same instance trips the
// re-entry assert. The calls below are sequential and each Held is destroyed before the next, so
// this catches a method re-entering itself, not two methods nesting. That is the regression guard
// for isTxAllowedChannelUtil() regaining its pre-split shape. Two of the methods called take no
// lock at all. Portduino compiles Lock::lock() to an empty body, so the assert is the only check
// that works natively; on hardware the same bug is a deadlock.
// A transparent-mode host gates on its radio's own figures, which count the failed receptions and refused
// frames its own log never sees. They stand for RADIO_REPORT_MAX_AGE_SECS after each report, then this
// node's log applies again; clearing them (the radio went away) restores the log at once.
void test_radio_report_replaces_both_readings_until_stale_or_cleared()
{
    Time::setTestMillis(0);
    AirTime a;
    a.logAirtime(RX_LOG, 6000); // our own log: 10% channel utilisation
    a.reportRadioUtilization(42.0f, 3.5f);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 42.0f, a.channelUtilizationPercent());
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 3.5f, a.utilizationTXPercent());

    Time::advanceTestMillis(AirTime::RADIO_REPORT_MAX_AGE_SECS * 1000u);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 42.0f, a.channelUtilizationPercent());
    Time::advanceTestMillis(1000u);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, a.channelUtilizationPercent()); // our 6 s aged out of the window too
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, a.utilizationTXPercent());

    a.reportRadioUtilization(42.0f, 3.5f);
    a.clearRadioUtilization();
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 0.0f, a.channelUtilizationPercent());
}

// The smoothed trend folds the reported figure too, so a consumer of the trend (hop scaling) sees the radio's
// channel rather than the host's partial view.
void test_smoothed_channel_utilization_follows_a_radio_report()
{
    Time::setTestMillis(0);
    AirTime a;
    (void)a.smoothedChannelUtilizationPercent();
    for (int i = 0; i < 15; i++) { // 150 s: inside the report's lifetime, so refresh it as the poll would
        a.reportRadioUtilization(50.0f, 0.0f);
        Time::advanceTestMillis(10u * 1000u);
    }
    TEST_ASSERT_GREATER_THAN_FLOAT(0.0f, a.smoothedChannelUtilizationPercent());
}

/// The smoothed figure after a radio report at t=0, synced at each of `syncAt` (seconds, ascending).
static float smoothedAfterReport(const uint32_t *syncAt, size_t n)
{
    Time::setTestMillis(0);
    AirTime a;
    a.reportRadioUtilization(50.0f, 0.0f);
    for (size_t i = 0; i < n; i++) {
        Time::setTestMillis(syncAt[i] * 1000u);
        (void)a.smoothedChannelUtilizationPercent();
    }
    return a.smoothedChannelUtilizationPercent();
}

// A radio report folds into the trend by each bucket boundary's own time, not by when the next sync happens:
// one sync at 120 s (twelve crossings, six of them past the emptied window) must land where twelve 10 s syncs do.
void test_radio_report_trend_survives_a_long_gap_between_syncs()
{
    uint32_t every10[12];
    for (uint32_t i = 0; i < 12; i++)
        every10[i] = (i + 1) * 10;
    const uint32_t once[] = {120};
    const float steady = smoothedAfterReport(every10, 12);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, steady, smoothedAfterReport(once, 1));
}

// The report's age limit is judged at each boundary: a sync at 190 s that crosses 180 s and 190 s folds the
// report for 180 s (still fresh then) and not for 190 s, exactly as separate syncs at 180 s and 190 s do.
void test_radio_report_expiry_is_judged_at_each_bucket_boundary()
{
    uint32_t every10[19];
    for (uint32_t i = 0; i < 19; i++)
        every10[i] = (i + 1) * 10;
    uint32_t skip180[18];
    for (uint32_t i = 0; i < 17; i++)
        skip180[i] = (i + 1) * 10;
    skip180[17] = 190;
    TEST_ASSERT_FLOAT_WITHIN(0.001f, smoothedAfterReport(every10, 19), smoothedAfterReport(skip180, 18));
}

void test_no_public_method_takes_the_lock_twice()
{
    Time::setTestMillis(0);
    // EU_868 explicitly, not inherited: isRoutineBroadcastAllowed() constructs a Held only inside its
    // duty-cycle branch, so under the default US region (100%) it would return before locking and
    // this test would not cover it at all.
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868;
    config.lora.override_duty_cycle = false;
    initRegion();

    AirTime a;
    uint32_t report[PERIODS_TO_LOG] = {0};

    a.logAirtime(TX_LOG, 100);
    a.logAirtime(RX_LOG, 100);
    a.logAirtime(RX_ALL_LOG, 100);
    (void)a.channelUtilizationPercent();
    (void)a.utilizationTXPercent();
    a.airtimeRotatePeriod();
    (void)a.getPeriodsToLog();
    (void)a.getSecondsPerPeriod();
    (void)a.getSecondsSinceBoot();
    (void)a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG);
    (void)a.getSilentMinutes(2.5f);
    (void)a.getSilentMinutes(2.5f, 2034);
    (void)a.wouldExceedDutyCycle(2034, 2.5f);
    (void)a.isTxAllowedChannelUtil(false);
    (void)a.isTxAllowedChannelUtil(true);
    (void)a.isRoutineBroadcastAllowed();
    a.reportRadioUtilization(5.0f, 1.0f);
    a.clearRadioUtilization();

    // Reaching here without the assert firing IS the assertion; check the object still works.
    TEST_ASSERT_TRUE(a.airtimeReport(TX_LOG, report, PERIODS_TO_LOG));
    TEST_ASSERT_EQUAL_UINT32(100, report[0]);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_logAirtime_writes_into_current_bucket_immediately);
    RUN_TEST(test_getSecondsSinceBoot_tracks_elapsed_time);
    RUN_TEST(test_period_rotates_after_one_hour);
    RUN_TEST(test_period_rotates_once_per_hour_crossed_while_asleep);
    RUN_TEST(test_period_history_clears_when_asleep_longer_than_the_whole_log);
    RUN_TEST(test_channel_utilization_reflects_recent_airtime);
    RUN_TEST(test_channel_utilization_decays_once_the_60s_window_passes);
    RUN_TEST(test_smoothed_channel_utilization_starts_from_the_raw_window);
    RUN_TEST(test_smoothed_channel_utilization_lags_a_sudden_spike);
    RUN_TEST(test_smoothed_channel_utilization_converges_on_a_sustained_level);
    RUN_TEST(test_smoothed_channel_utilization_is_independent_of_sync_rate);
    RUN_TEST(test_smoothed_channel_utilization_decays_across_a_long_sleep);
    RUN_TEST(test_isTxAllowedChannelUtil_blocks_once_over_threshold);
    RUN_TEST(test_tx_utilization_decays_once_the_60_minute_window_passes);
    RUN_TEST(test_syncNow_survives_millis_wrap);
    RUN_TEST(test_period_rotation_survives_millis_wrap);

    // report routing
    RUN_TEST(test_tx_log_feeds_tx_report_and_tx_utilization);
    RUN_TEST(test_rx_log_feeds_rx_report_but_not_tx_utilization);
    RUN_TEST(test_rx_all_log_feeds_only_the_noise_report);
    RUN_TEST(test_every_report_type_feeds_channel_utilization);
    RUN_TEST(test_report_types_do_not_cross_contaminate);
    // airtimeReport() contract
    RUN_TEST(test_airtimeReport_rejects_a_null_buffer);
    RUN_TEST(test_airtimeReport_rejects_a_count_above_the_log_depth);
    RUN_TEST(test_airtimeReport_accepts_a_partial_count);
    RUN_TEST(test_airtimeReport_rejects_an_unknown_report_type);
    RUN_TEST(test_airtimeReport_returns_a_snapshot_not_an_alias);
    // storage conventions
    RUN_TEST(test_report_arrays_are_shift_ordered_slot_zero_newest);
    RUN_TEST(test_report_slot_zero_is_a_partial_hour);
    // first sync and seeding
    RUN_TEST(test_first_sync_seeds_from_current_uptime_not_zero);
    RUN_TEST(test_first_sync_zeroes_every_window);
    RUN_TEST(test_late_construction_does_not_backdate_airtime);
    // sync idempotency
    RUN_TEST(test_repeated_sync_within_one_second_does_not_rotate);
    RUN_TEST(test_rotation_is_once_per_second_regardless_of_entry_point);

    // --- phase 3: windows, gates, sleep ---
    RUN_TEST(test_oldest_period_falls_off_the_end);
    RUN_TEST(test_period_boundary_is_exact_at_one_hour);
    RUN_TEST(test_period_clear_boundary_is_exactly_the_log_depth);
    RUN_TEST(test_channel_utilization_ages_out_oldest_first);
    RUN_TEST(test_channel_utilization_clears_only_the_buckets_crossed);
    RUN_TEST(test_channel_utilization_clear_boundary_is_exactly_six_periods);
    RUN_TEST(test_channel_utilization_is_zero_when_nothing_logged);
    RUN_TEST(test_channel_utilization_decays_proportionally_across_light_sleep);
    RUN_TEST(test_channel_utilization_is_independent_of_scheduler_rate);
    RUN_TEST(test_channel_utilization_never_exceeds_100_percent);
    RUN_TEST(test_channel_utilization_counts_each_packet_once);
    RUN_TEST(test_channel_utilization_covers_its_denominator);
    RUN_TEST(test_channel_utilization_holds_steady_across_bucket_phase);
    RUN_TEST(test_channel_utilization_never_exceeds_100_percent_on_long_slow);
    RUN_TEST(test_tx_utilization_ages_out_oldest_first);
    RUN_TEST(test_tx_utilization_clears_only_the_minutes_crossed);
    RUN_TEST(test_tx_utilization_clear_boundary_is_exactly_sixty_minutes);
    RUN_TEST(test_tx_utilization_counts_only_transmissions);
    RUN_TEST(test_tx_utilization_matches_the_truth);
    RUN_TEST(test_isTxAllowedChannelUtil_polite_threshold_is_lower);
    RUN_TEST(test_isTxAllowedChannelUtil_boundary_is_exclusive);
    RUN_TEST(test_isRoutineBroadcastAllowed_allows_when_override_is_set);
    RUN_TEST(test_isRoutineBroadcastAllowed_allows_when_the_region_is_unlimited);
    RUN_TEST(test_isRoutineBroadcastAllowed_blocks_at_half_the_duty_cycle);
    RUN_TEST(test_router_send_gate_uses_the_whole_duty_cycle);
    RUN_TEST(test_getMaxPacketAirtimeMsec_is_zero_without_a_radio);
    RUN_TEST(test_isRoutineBroadcastAllowed_admits_the_widest_frame_not_the_bare_figure);
    RUN_TEST(test_effective_duty_cycle_special_case_is_eu_866_only);
    RUN_TEST(test_getSilentMinutes_returns_zero_when_under_the_limit);
    RUN_TEST(test_getSilentMinutes_reads_the_ring_rather_than_a_caller_figure);
    RUN_TEST(test_getSilentMinutes_is_independent_of_ring_phase);
    RUN_TEST(test_getSilentMinutes_varies_by_at_most_a_minute_with_the_sub_minute_offset);
    RUN_TEST(test_getSilentMinutes_is_exact_across_the_preset_spectrum);
    RUN_TEST(test_getSilentMinutes_is_never_early);
    RUN_TEST(test_getSilentMinutes_never_returns_zero_when_over_the_limit);
    RUN_TEST(test_getSilentMinutes_counts_from_the_oldest_bucket);
    RUN_TEST(test_getSilentMinutes_waits_a_full_hour_when_the_current_bucket_alone_exceeds_the_limit);
    RUN_TEST(test_getSilentMinutes_syncs_its_own_window);
    RUN_TEST(test_getSilentMinutes_is_exact_across_the_millis_wrap);
    RUN_TEST(test_getSilentMinutes_is_exact_at_sub_millisecond_packet_scale);
    RUN_TEST(test_getSilentMinutes_is_monotonic_in_the_duty_cycle);
    RUN_TEST(test_wouldExceedDutyCycle_counts_the_proposed_packet_and_the_boundary_is_inclusive);
    RUN_TEST(test_wouldExceedDutyCycle_refuses_the_packet_that_would_cross_the_line);
    RUN_TEST(test_getSilentMinutes_is_zero_exactly_when_wouldExceedDutyCycle_is_false);
    RUN_TEST(test_getSilentMinutes_with_a_proposed_packet_keeps_its_promise);
    RUN_TEST(test_survives_heavy_sleep_across_the_wrap);
    RUN_TEST(test_multi_day_sleep_clears_every_window);
    RUN_TEST(test_backwards_uptime_degrades_safely);
    RUN_TEST(test_no_public_method_takes_the_lock_twice);
    RUN_TEST(test_radio_report_replaces_both_readings_until_stale_or_cleared);
    RUN_TEST(test_smoothed_channel_utilization_follows_a_radio_report);
    RUN_TEST(test_radio_report_trend_survives_a_long_gap_between_syncs);
    RUN_TEST(test_radio_report_expiry_is_judged_at_each_bucket_boundary);
    exit(UNITY_END());
}

void loop() {}
