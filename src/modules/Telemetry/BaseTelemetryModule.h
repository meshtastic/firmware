#pragma once

#include "DebugConfiguration.h"
#include "NodeDB.h"
#include "TelemetryScheduler.h"
#include "TelemetryStore.h"
#include "configuration.h"
#include "sleep.h"
#include <memory>

/// Where each module keeps its schedule across a deep sleep
enum TelemetrySleepSlot : uint8_t {
    TELEMETRY_SLEEP_SLOT_ENVIRONMENT,
    TELEMETRY_SLEEP_SLOT_AIR_QUALITY,
    TELEMETRY_SLEEP_SLOT_POWER,
    TELEMETRY_SLEEP_SLOT_HEALTH,
    TELEMETRY_SLEEP_SLOTS
};

class BaseTelemetryModule
{
  public:
    BaseTelemetryModule() { addReadingReceiver(this); }
    virtual ~BaseTelemetryModule()
    {
        unregisterForSharedSleep();
        removeReadingReceiver(this);
    }

    /// A reading another node sent in a batch, given to every telemetry module as if it had come alone
    static void deliverBatchedReading(const meshtastic_MeshPacket &mp, meshtastic_Telemetry &t);

  protected:
    bool isSensorOrRouterRole() const
    {
        return config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR ||
               config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER ||
               config.device.role == meshtastic_Config_DeviceConfig_Role_ROUTER_LATE;
    }

    /// True for a SENSOR role node with power saving enabled, the only combination that deep
    /// sleeps between telemetry broadcasts
    bool isPowerSavingSensor() const
    {
        return config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR && config.power.is_power_saving;
    }

    /**
     * Call while a deep sleep is pending (sleepOnNextExecution): the telemetry packet queued by
     * sendTelemetry() goes out asynchronously, and sleeping while it is still queued or on air
     * truncates the transmission. Returns true if the caller should reschedule in
     * PREFLIGHT_SLEEP_RETRY_MS and check again. Bounded by MAX_PREFLIGHT_SLEEP_DEFERRALS so a
     * busy mesh can't keep the node awake forever. Reset preflightSleepDeferrals to 0 whenever
     * sleepOnNextExecution is armed.
     */
    bool shouldDeferDeepSleep()
    {
        if (doPreflightSleep(true) || preflightSleepDeferrals >= MAX_PREFLIGHT_SLEEP_DEFERRALS)
            return false;
        preflightSleepDeferrals++;
        LOG_DEBUG("Radio busy, defer deep sleep");
        return true;
    }

    // While sleepOnNextExecution is pending, counts how often the deep sleep was postponed
    // because doPreflightSleep() vetoed it (e.g. radio still transmitting)
    uint32_t preflightSleepDeferrals = 0;

    // Deep sleep shared by the modules that read on their own cadence: a power-saving SENSOR sleeps
    // only while every one of them is idle, and wakes for whichever needs it first.

    /// ms until this module next needs the node awake, its sensor warm-up included; UINT32_MAX = never
    virtual uint32_t msUntilNeededAwake() { return UINT32_MAX; }
    /// True while a warm-up, read or publish is under way
    virtual bool isTelemetryBusy() { return false; }
    /// Last chance to keep state across a deep sleep of sleepMs
    virtual void onTelemetryDeepSleep(uint32_t sleepMs) {}
    /// A stamp on this module's stored-read grid, 0 = no grid yet
    virtual uint32_t readGridStampMs() const { return 0; }
    /// Has sensors to read on its schedule
    virtual bool readsSensors() { return false; }

    void registerForSharedSleep();
    void unregisterForSharedSleep();

    /// ms the node can deep sleep now, 0 if a registered module is busy or needs it too soon
    static uint32_t sharedSleepBudgetMs();

    /// Deep sleep for the shared budget. Returns only when the budget is too short to be worth it.
    static void enterSharedDeepSleep();

    /// Another module's grid stamp, for a module (re)starting its grid to read in the same wake-up; 0 = none
    static uint32_t sharedReadAnchorMs(const BaseTelemetryModule *self);
    /// Another sleep participant has sensors to read, and so keeps the node on a sleep schedule
    static bool otherReadsSensors(const BaseTelemetryModule *self);

    /// A module published to the mesh since boot (each deep sleep ends in a reboot): the NodeDB is saved before sleeping
    static void noteSentToMesh() { sentToMeshThisWake = true; }

    /// From onTelemetryDeepSleep(): keep the schedule for the wake-up
    static void saveScheduleForSleep(TelemetrySleepSlot slot, const TelemetryScheduler &schedule);
    /// At init: true if this boot is the wake-up from a telemetry deep sleep and the schedule carried on
    static bool restoreScheduleAfterSleep(TelemetrySleepSlot slot, TelemetryScheduler &schedule);

#ifdef ARCH_ESP32
    /// A few readings in memory that survives deep sleep, but no other reset
    template <typename T> static TelemetryStore<T> *openRetainedStore();
#endif

    /**
     * Store a reading. A store that refuses it twice (filesystem full or failing) is replaced by RAM for the
     * rest of this boot, keeping what it could still read. A deep sleep loses what RAM holds; the next boot
     * opens the file store again.
     */
    template <typename T>
    static bool storeWithRamFallback(std::unique_ptr<TelemetryStore<T>> &store, uint16_t ramSlots, const T &metrics,
                                     uint32_t time, uint32_t deltaSecs, const char *tag)
    {
        if (store->push(metrics, time, deltaSecs))
            return true;
        // A failed slot write leaves the rest of a file store working
        if (store->capacity() > 0 && store->push(metrics, time, deltaSecs))
            return true;
        LOG_ERROR("%s history: store refused a reading, continue in RAM", tag);
        auto *ram = new (std::nothrow) RamTelemetryStore<T>(ramSlots);
        if (!ram || ram->capacity() == 0) {
            delete ram; // no room for readings: keep what the old store can still give
            return false;
        }
        const uint16_t kept = copyTelemetryReadings(*store, *ram);
        LOG_INFO("%s history: %u readings kept", tag, (unsigned)kept);
        (void)kept;
        store.reset(ram);
        return store->push(metrics, time, deltaSecs);
    }

    /// Handle another node's reading as a received Telemetry packet; each module keeps only its own kind
    virtual void handleBatchedReading(const meshtastic_MeshPacket &mp, meshtastic_Telemetry &t) {}

  private:
    static void addReadingReceiver(BaseTelemetryModule *m);
    static void removeReadingReceiver(BaseTelemetryModule *m);
    static constexpr uint8_t MAX_READING_RECEIVERS = 5; // Device, Environment, Air Quality, Power, Health
    static BaseTelemetryModule *readingReceivers[MAX_READING_RECEIVERS];
    static uint8_t numReadingReceivers;
    static constexpr uint8_t MAX_SLEEP_PARTICIPANTS = 4;
    static BaseTelemetryModule *sleepParticipants[MAX_SLEEP_PARTICIPANTS];
    static uint8_t numSleepParticipants;
    static bool sentToMeshThisWake;
};

// Shortest deep sleep worth taking, and the time from a timer wake-up until a module runs again
#ifndef TELEMETRY_MIN_DEEP_SLEEP_MS
#define TELEMETRY_MIN_DEEP_SLEEP_MS (30 * 1000)
#endif
#ifndef TELEMETRY_BOOT_MARGIN_MS
#define TELEMETRY_BOOT_MARGIN_MS (15 * 1000) // measured ~12 s from timer wake-up to module init on ESP32-S3
#endif
