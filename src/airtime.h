#pragma once

#include "MeshRadio.h"
#include "concurrency/Lock.h"
#include "concurrency/LockGuard.h"
#include "concurrency/OSThread.h"
#include "configuration.h"
#include <Arduino.h>
#include <functional>

/*
  AirTime records how long the radio was busy and turns that into the two
  percentages the transmit gates and DeviceMetrics use.

  INPUTS - four events change this class's state:

    logAirtime(TX_LOG, ms)      one per completed transmission, ours and relayed
    logAirtime(RX_LOG, ms)      one per well-formed reception. The interface is
                                promiscuous: this counts packets not addressed
                                to us, and every duplicate relay copy.
    logAirtime(RX_ALL_LOG, ms)  one per reception that could NOT be parsed -
                                failed CRC, truncated, region unset, collision
    reportRadioUtilization()    a remote radio's own two percentages (a
                                transparent-mode device); while fresh they
                                replace this node's readings, see below
    elapsed time                Time::getUptimeSecs(), read by syncNow() on
                                every public entry point. The only input that
                                removes airtime.

  RX_LOG and RX_ALL_LOG are DISJOINT, and a reception logs AT MOST one of them.
  RX_ALL_LOG is unparseable airtime, not a superset of RX_LOG, so the total is
  TX + RX + RX_ALL - but it under-counts: five drop paths log neither. A packet
  with from == 0 returns unlogged from handleReceiveInterrupt(), unlike every
  neighbouring drop, and SimRadio drops a collision during transmission plus
  three allocation failures. Pre-existing; see the TODO below.

  OUTPUTS:

    channelUtilizationPercent()  % of the last 60s busy, all three types
    smoothedChannelUtilizationPercent()
                                 the same, behind a ~21 min EMA folded per bucket
    utilizationTXPercent()       % of the last hour we transmitted
    isTxAllowedChannelUtil()     gate on the former, 40% or 25% "polite"
    isRoutineBroadcastAllowed()  may a periodic broadcast (NodeInfo, telemetry,
                                 NeighborInfo...) go out. Routine traffic may
                                 spend only the FIRST HALF of the hour's duty
                                 cycle; the second half is kept for the user's
                                 own packets and for relaying. Gated on the
                                 preset's widest frame, since the caller has no
                                 packet yet.
    wouldExceedDutyCycle()       admission: would the hour's TX plus a proposed
                                 packet's airtime cross a limit. Router::send()
                                 gates every packet on it, so the packet that
                                 would cross the line is the one refused.
    getSilentMinutes()           minutes until the TX figure, plus an optional
                                 proposed packet, clears a limit. Feeds a log
                                 line and a client notification; it gates nothing.
    airtimeReport()              8 x 1h of raw ms per type, for the HTTP report
    getSecondsSinceBoot()        the clock the buckets are keyed to

  The three thresholds are hard-coded members with no config binding.

  STORAGE - two orderings, easily confused:

    channelUtilization[], utilizationTX[]
        Modular rings indexed by absolute uptime phase, (secs / p) % N. The
        index is NOT an age; the oldest bucket is (current + 1) % N. Crossing
        into a bucket zeroes it.

    airtimes.period{TX,RX,RX_ALL}[]
        Shift-ordered, slot 0 newest, index IS age in hours. Slot 0 is a partial
        hour; normalise it by getSecondsSinceBoot() % getSecondsPerPeriod().

  The percentages measure wall time, not time awake. A light-sleeping node still
  hears traffic, and reporting over observed time would make two nodes'
  broadcast readings incomparable.

  channelUtilization spans 60s but reaches the mesh at >= 1h cadence, so remote
  readings are a snapshot rather than an average. Its contention-window consumer
  moves in 20-percentage-point steps, map(chanutil, 0, 100, CWmin, CWmax), so
  small errors never reach the backoff.

  Rotation happens on access, not on the scheduler tick: every public method
  calls syncNow() first and runOnce() only guarantees once a second. A
  scheduler-driven window stops advancing during light sleep. Enforced by
  test_channel_utilization_is_independent_of_scheduler_rate.

  Accuracy: the four defects this block used to list - the ring-phase walk in
  getSilentMinutes(), whole-packet attribution to the completing bucket, the
  quantised denominator and its sawtooth - are fixed, and test_airtime_accuracy
  measures what is left against an exact oracle. What remains is burst aliasing
  at 6 x 10 s, which narrower channel buckets would halve.
*/

#define CHANNEL_UTILIZATION_PERIODS 6
// EMA weight per crossed 10 s bucket: 1/128 is a time constant of about 21 minutes, so one busy
// or quiet minute cannot move the smoothed figure far.
#define CHANNEL_UTILIZATION_EMA_DIVISOR 128
#define SECONDS_PER_PERIOD 3600
#define PERIODS_TO_LOG 8
#define MINUTES_IN_HOUR 60
#define SECONDS_IN_MINUTE 60
#define MS_IN_HOUR (MINUTES_IN_HOUR * SECONDS_IN_MINUTE * 1000)
// Bucket widths of the two modular rings, in ms. Named because the split write needs them and
// because narrowing the channel window later is a change to one of these and nothing else.
#define CHANUTIL_PERIOD_MS 10000
#define TXUTIL_PERIOD_MS 60000
// One slot more than the window is wide. The extra slot holds the bucket that is only PARTLY
// expired, so the window can cover exactly the N periods its denominator claims instead of
// (N-1) + however far we are into the current one. The denominator keeps the WINDOW count, never
// the slot count - that asymmetry is the whole mechanism.
#define CHANNEL_UTILIZATION_SLOTS (CHANNEL_UTILIZATION_PERIODS + 1)
#define TXUTIL_SLOTS (MINUTES_IN_HOUR + 1)

enum reportTypes { TX_LOG, RX_LOG, RX_ALL_LOG };

// Arms AirTime's nested-take check. Sound only where the lock is not a real lock: the check runs
// before the take, because a nested take blocks forever and a later check would never run - so
// under preemption it would false-positive on legitimate contention and race on its own write.
// Portduino is where it earns its keep anyway; there Lock::lock() is empty, so a nested take
// succeeds silently and nothing else would notice. On an on-target test build the nesting it
// catches shows up as a hang instead. Test builds only: nothing in this tree defines DEBUG or
// NDEBUG, so either spelling would ship an abort() to every board, and nrf52_promicro_diy_tcxo
// has no flash for it.
#if defined(PIO_UNIT_TESTING) && !defined(HAS_FREE_RTOS)
#define AIRTIME_REENTRY_CHECK
#endif

// Serialised behind `lock` because two FreeRTOS tasks genuinely reach this class at once on nRF52.
// NRF52Bluetooth registers its ToRadio write callback with defer == false, so a phone's packet runs
// PhoneAPI::handleToRadio -> MeshService::sendToMesh -> Router::send on the Bluefruit BLE task,
// which reads utilizationTXPercent() and getSilentMinutes() while loopTask may be inside
// logAirtime() from a reception. That is an unsynchronised read-modify-write of utilizationTX[] and
// secSinceBoot against a summing read. ESP32 hands BLE work to the main task and does not have it.
//
// Two mechanisms keep it serialised:
//
//   - a lock-free inner core (Windows) holds all state and all logic. It has no lock member, and
//     must never reach one through the global `airTime` - `airTime->anyPublicMethod()` from inside
//     a Windows method would take a second Held and hang, because concurrency::Lock is a
//     non-recursive binary semaphore taken with portMAX_DELAY. Nothing does this today; the
//     AIRTIME_REENTRY_CHECK assert is the backstop, and it only builds on host test builds.
//   - a private Held token takes the lock in its constructor and is the only thing that satisfies a
//     core method's `const Held &`, so the lock cannot be forgotten.
//
// Every public method takes the lock exactly once and delegates, with two exceptions: the two
// constexpr accessors below touch no state and take none, and isRoutineBroadcastAllowed() takes it
// zero or one times, depending on whether the duty-cycle branch is entered at all. Nothing inside
// locks - the gates call the core rather than the public accessors.
//
// A new write-path helper belongs to Windows or is a free function, never a method on AirTime: an
// AirTime method locks, and logAirtime() would call it while already holding the lock.
class AirTime : private concurrency::OSThread
{

  public:
    AirTime();

    void logAirtime(reportTypes reportType, uint32_t airtime_ms);
    float channelUtilizationPercent();
    /// channelUtilizationPercent() behind an EMA advanced by elapsed time, for a caller that must
    /// judge load from a trend rather than from one 60-second window.
    float smoothedChannelUtilizationPercent();
    float utilizationTXPercent();

    /// Compatibility shim: no caller in the tree, kept for out-of-tree ones.
    void airtimeRotatePeriod();
    /// Constants, not state: no lock, and usable where a constant expression is required so a
    /// caller's buffer and the count it passes to airtimeReport() cannot drift apart.
    static constexpr uint8_t getPeriodsToLog() { return PERIODS_TO_LOG; }
    static constexpr uint32_t getSecondsPerPeriod() { return SECONDS_PER_PERIOD; }
    uint32_t getSecondsSinceBoot();
    /// Copies `count` buckets into `out`, newest first. Copies rather than returning the array so a
    /// caller cannot hold a handle to buckets that every other entry point rotates underneath it.
    /// False if `out` is null, `count` exceeds the log depth, or the report type is unknown.
    bool airtimeReport(reportTypes reportType, uint32_t *out, size_t count);
    /// True if the hour's TX airtime plus `proposedMs` more would exceed `dutyCycle`. The complement
    /// of getSilentMinutes() == 0 for the same arguments.
    bool wouldExceedDutyCycle(uint32_t proposedMs, float dutyCycle);
    /// Minutes of silence until the hour's TX airtime, plus a packet of `proposedMs` sent at the end
    /// of it, would sit at `dutyCycle` or below.
    uint8_t getSilentMinutes(float dutyCycle, uint32_t proposedMs = 0);
    bool isTxAllowedChannelUtil(bool polite = false);
    /// Whether a periodic broadcast may go out: the preset's widest frame must fit inside the
    /// routine share of the hour's duty cycle. User packets and relays are gated in Router::send().
    bool isRoutineBroadcastAllowed();

    /// A radio that measures its own airtime (a transparent-mode device) reports it here. For
    /// RADIO_REPORT_MAX_AGE_SECS after each report it replaces both percentages computed from this node's own log.
    void reportRadioUtilization(float channelUtilPercent, float txUtilPercent);
    /// Forget the last report, e.g. when that radio goes away; this node's own log applies again at once.
    void clearRadioUtilization();
    static constexpr uint32_t RADIO_REPORT_MAX_AGE_SECS = 180;

  private:
    concurrency::Lock lock;

#ifdef AIRTIME_REENTRY_CHECK
    // Set for the lifetime of a Held and checked before the lock is taken, so a nested take is
    // reported rather than hung at. See the macro's definition for why it is host-only.
    bool reentryFlag = false;
#endif

    /// Takes `lock` for its lifetime and doubles as proof that it is held. Only AirTime can
    /// construct one, so a core method taking `const Held &` cannot be called without the lock.
    /// A bare LockGuard would not do: it proves only that *some* lock is held.
    class Held
    {
      public:
        explicit Held(AirTime *a) : owner(armReentryCheck(a)), guard(&a->lock) {}
        ~Held();
        Held(const Held &) = delete;
        Held &operator=(const Held &) = delete;

      private:
        static AirTime *armReentryCheck(AirTime *a);
        AirTime *owner; // declared first, so its initialiser runs before the lock is taken
        concurrency::LockGuard guard;
    };

    /// All state, all logic, no lock. Cannot take one, so cannot nest.
    struct Windows {
        bool firstTime = true;
        // Time::getUptimeSecs() as of the last syncNow(). The windows rotate by the gap since, so
        // they stay correct across a paused scheduler.
        uint32_t secSinceBoot = 0;

        // Modular rings: index is absolute phase, (uptime secs / period) % N, never age.
        uint32_t channelUtilization[CHANNEL_UTILIZATION_SLOTS] = {0}; // 6 x 10s window, 7 slots

        // EMA over channelUtilization, folded in syncNow() once per crossed 10 s bucket so its
        // time constant follows elapsed time rather than how often a caller happens to ask.
        float channelUtilAvg = 0.0f;
        bool hasChannelUtilSample = false;
        uint32_t utilizationTX[TXUTIL_SLOTS] = {0}; // 60 x 60s window, 61 slots, our TX only

        // The last reportRadioUtilization(): the radio saw failed receptions and refused frames this log cannot.
        bool hasRadioReport = false;
        uint32_t radioReportSecs = 0; // secSinceBoot when it arrived
        float radioChannelUtil = 0.0f;
        float radioTxUtil = 0.0f;
        bool radioReportFresh(const Held &) const;
        bool radioReportFreshAt(uint32_t secs, const Held &) const;

        // Hour crossings rotated but not yet traced. The core cannot log its own rotations: it
        // only ever runs under the lock, and DEBUG_PORT.log() blocks on a UART write. runOnce()
        // drains this and logs after releasing, so the trace costs the lock nothing.
        uint32_t rotationsPendingLog = 0;

        // Sub-second remainder of the last sync, 0..999. Kept beside the seconds snapshot so
        // nothing downstream needs 64-bit arithmetic on a path that runs per send attempt.
        uint16_t msInSec = 0;

        // Shift-ordered, unlike the rings above: slot 0 is the newest hour and the index is age.
        struct airtimeStruct {
            uint32_t periodTX[PERIODS_TO_LOG] = {0};     // AirTime transmitted
            uint32_t periodRX[PERIODS_TO_LOG] = {0};     // AirTime received and repeated (valid mesh packets)
            uint32_t periodRX_ALL[PERIODS_TO_LOG] = {0}; // AirTime received regardless of validity. May be noise.
        } airtimes;

        void logAirtime(reportTypes reportType, uint32_t airtime_ms, const Held &);
        float channelUtilizationPercent(const Held &);
        /// The bucket sum, or a fresh radio report in its place, so the EMA syncNow() folds follows the
        /// radio too. syncNow() cannot reach it through channelUtilizationPercent(), which would re-enter it.
        float channelUtilizationPercentRaw(const Held &);
        /// This node's own bucket sum, ignoring any radio report.
        float localChannelUtilizationPercent(const Held &);
        float smoothedChannelUtilizationPercent(const Held &);
        /// Fold `steps` readings of `sample` into channelUtilAvg. Power by squaring, so a
        /// multi-day sleep decays by the time elapsed in at most 32 multiplications.
        void foldChannelUtil(float sample, uint32_t steps, const Held &);
        /// The ring sum in whole ms. Exact where the percentage is not, and the basis for
        /// getSilentMinutes()'s budget arithmetic.
        uint32_t utilizationTXMsec(const Held &);
        float utilizationTXPercent(const Held &);
        bool airtimeReport(reportTypes reportType, uint32_t *out, size_t count, const Held &);
        bool wouldExceedDutyCycle(uint32_t proposedMs, float dutyCycle, const Held &);
        uint8_t getSilentMinutes(float dutyCycle, uint32_t proposedMs, const Held &);
        uint8_t getPeriodUtilMinute(const Held &);
        uint8_t getPeriodUtilHour(const Held &);
        /// Milliseconds into the current `periodSecs` bucket. Sub-second resolution matters: at
        /// second granularity with 10 s buckets the interpolation weight moves in 0.1 steps, which
        /// leaves a 0.67 pp step per second at a 40% reading.
        uint32_t phaseMs(uint32_t periodSecs) const;
        // Advance rolling airtime windows from monotonic uptime, not from runOnce() calls.
        void syncNow(const Held &);
    } w;

    uint8_t max_channel_util_percent = 40;
    uint8_t polite_channel_util_percent = 25;
    // Routine broadcasts may spend this much of the hour's duty cycle; the rest is the user's.
    uint8_t routine_broadcast_share_percent = 50;

  protected:
    virtual int32_t runOnce() override;
};

extern AirTime *airTime;
