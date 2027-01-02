#pragma once

#include "configuration.h"

// The scheduler needs TelemetrySensor, which exists only with a sensor group built in
#if HAS_TELEMETRY && (!MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR || !MESHTASTIC_EXCLUDE_AIR_QUALITY_SENSOR)

#include "BaseTelemetryModule.h"
#include "Default.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "RTC.h"
#include "Sensor/TelemetrySensor.h"
#include "TelemetryBatch.h"
#include "TelemetryPublish.h"
#include "TelemetryScheduler.h"
#include "TelemetrySensorPower.h"
#include "TelemetryStore.h"
#include "TransmitHistory.h"
#include "UptimeClock.h"
#include "airtime.h"
#if HAS_SCREEN
#include "graphics/Screen.h"
#endif
#include "main.h"
#include <forward_list>
#include <memory>
#include <new>

/// Scheduled read, store and publish shared by the telemetry modules, compiled once: the module and its metric type are
/// reached through the hooks below, which ScheduledTelemetryModule forwards.
class ScheduledTelemetryCore : public BaseTelemetryModule
{
  public:
    /// Mesh policy: a due publish goes out only with airtime and an unsent reading
    static bool shouldSendToMesh(bool haveUnsentReading, bool meshDue, bool meshAllowed)
    {
        return meshDue && meshAllowed && haveUnsentReading;
    }

  protected:
    // The module
    virtual const char *tag() const = 0;
    virtual uint16_t txHistoryKey() const = 0;
    virtual TelemetrySleepSlot sleepSlot() const = 0;
    virtual uint32_t meshIntervalSecsHook() const = 0;
    virtual uint32_t readIntervalSecsHook() const = 0;
    virtual uint32_t phoneIntervalSecsHook() const = 0;
    virtual uint32_t onlineNodes() const = 0;
    virtual bool measurementEnabledHook() const = 0;
    virtual std::forward_list<TelemetrySensor *> &sensorListHook() = 0;
    virtual bool readSensorsHook(meshtastic_Telemetry *m) = 0;
    virtual void onNewLatestHook(const meshtastic_Telemetry &m, bool seeded) = 0;
    virtual void logTelemetryHook(const meshtastic_Telemetry &m) = 0;
    virtual meshtastic_MeshPacket *allocTelemetryPacket(const meshtastic_Telemetry &m) = 0;
    virtual bool wantsUIFrame() = 0;
    virtual void armSleepOnNextExecution() = 0;
    // Its store of readings
    virtual bool hasHistory() const = 0;
    virtual uint16_t historySize() = 0;
    virtual bool historyPersistent() const = 0;
    virtual bool historyNewest(meshtastic_Telemetry &m, uint8_t &publishedMask) = 0;
    virtual bool historyHasUnpublishedNewest(TelemetryPublishChannel ch) = 0;
    virtual void historyMarkNewestPublished(TelemetryPublishChannel ch) = 0;
    virtual bool storeReading(const meshtastic_Telemetry &m, uint32_t time, uint32_t deltaSecs) = 0;
    virtual uint16_t dropTimelessReadings() = 0;
    virtual uint32_t autofitReadMs(const TelemetryCadence &c) = 0;
    /// A batch of the readings ch has not had; overMesh also marks them as sent to the mesh
    virtual bool sendHistoryBatch(TelemetryPublishChannel ch, bool overMesh) = 0;
    virtual uint16_t historyCapacity() = 0;
    virtual uint16_t historySpanFromOldestUnpublished(TelemetryPublishChannel ch) = 0;
    /// The oldest reading ch has not had can be sent with its capture time
    virtual bool historyOldestHasTime(TelemetryPublishChannel ch) = 0;
    virtual void publishHistoryToMqtt() = 0;
    virtual bool sendOldestHistoryToMesh() = 0;

    TelemetryScheduler schedule;
    uint32_t fitReadMs = 0;                                       // autofit read interval, 0 = the configured one fits
    meshtastic_Telemetry latest = meshtastic_Telemetry_init_zero; // newest valid read, stored or not
    bool hasLatest = false;
    bool latestSeeded = false; // latest came from history, not from a read this boot
    bool warmingUp = false;
    bool measuring = false;    // initialised with sensors to read, so it takes part in the shared sleep
    bool foundSensors = false; // a sensor answered at init, fixed or sleep-capable
    bool firstTime = true;
    bool immediateSendRequested = false;
    bool latestOnPhone = false; // the newest reading already reached the phone queue, as its own packet or a mesh copy

    TelemetryCadence configuredCadence() const;
    TelemetryCadence cadence() const;
    void updateAutofit();
    uint32_t lastMeshMs() const;
    bool readsSensors() override;
    uint32_t msUntilNeededAwake() override;
    bool isTelemetryBusy() override;
    void onTelemetryDeepSleep(uint32_t sleepMs) override;
    uint32_t readGridStampMs() const override { return measuring ? schedule.lastStoredMs : 0; }
    void seedLatestFromHistory();
    static bool meshAirtimeAllowed();
    /// A packet of the latest reading for the screen, aged from its capture when it came from history
    meshtastic_MeshPacket *allocLatestPacket(const meshtastic_Telemetry &m);
    /// First run after boot or a wake-up: restore the read grid, or start one from what was last sent
    void restoreSchedule();
    void captureReading(uint32_t nowMs, const TelemetryCadence &cadence, bool phoneConnected);
    bool sendTelemetry(NodeNum dest = NODENUM_BROADCAST, bool phoneOnly = false);
    bool sendBufferedTelemetry();
    bool screenShowsModule();
    /// Initialised: take part in the read schedule. With no sensor found a power-saving SENSOR still keeps to it and
    /// sleeps between reads, rather than staying awake until its battery runs out.
    /// @param firstRunMs first run delay, UINT32_MAX when no sensor was found
    /// @return false if the module has nothing to do
    bool startMeasuring(uint32_t &firstRunMs);
    /// Direct uplink: the readings the broker has not taken, plus those due before it can next take them, would no
    /// longer fit the store. With the broker out of reach that is one publish interval's readings.
    bool meshTakesReadings(const TelemetryCadence &c) const;
    bool meshFallbackDue(uint32_t nowMs, const TelemetryCadence &c);
    /// When the newest stored reading was taken, by the clock as it is now; 0 without one
    uint32_t newestReadingTime();
    /// Batching, or readings without a time: a batch carries the gaps and sequence that date them, a Telemetry does not
    bool sendAsBatch(const TelemetryCadence &c, TelemetryPublishChannel ch);
    void notifySleepAfterSend();
    /// One scheduled step: read when due, publish to mesh and MQTT, then sleep or return ms to the next action.
    /// @param pollMs soonest poll a sensor asked for, UINT32_MAX for none
    int32_t runSchedule(uint32_t pollMs);
};

/// The typed part: the store of TMetrics readings, and the hooks forwarded to Derived, which supplies them (TAG,
/// intervals, store, readSensors, onNewLatest, sensorList...) and befriends this class for them.
template <typename Derived, typename TMetrics> class ScheduledTelemetryModule : public ScheduledTelemetryCore
{
  protected:
    Derived &self() { return static_cast<Derived &>(*this); }
    const Derived &self() const { return static_cast<const Derived &>(*this); }

    void handleBatchedReading(const meshtastic_MeshPacket &mp, meshtastic_Telemetry &t) override
    {
        self().handleReceivedProtobuf(mp, &t);
    }

    std::unique_ptr<TelemetryStore<TMetrics>> history;

    const char *tag() const override { return Derived::TAG; }
    uint16_t txHistoryKey() const override { return Derived::TX_HISTORY_KEY; }
    TelemetrySleepSlot sleepSlot() const override { return Derived::SLEEP_SLOT; }
    uint32_t meshIntervalSecsHook() const override { return self().meshIntervalSecs(); }
    uint32_t readIntervalSecsHook() const override { return self().readIntervalSecs(); }
    uint32_t phoneIntervalSecsHook() const override { return self().phoneIntervalSecs(); }
    uint32_t onlineNodes() const override { return self().numOnlineNodes; }
    bool measurementEnabledHook() const override { return self().measurementEnabled(); }
    std::forward_list<TelemetrySensor *> &sensorListHook() override { return self().sensorList(); }
    bool readSensorsHook(meshtastic_Telemetry *m) override { return self().readSensors(m); }
    void onNewLatestHook(const meshtastic_Telemetry &m, bool seeded) override { self().onNewLatest(m, seeded); }
    void logTelemetryHook(const meshtastic_Telemetry &m) override { self().logTelemetry(m); }
    meshtastic_MeshPacket *allocTelemetryPacket(const meshtastic_Telemetry &m) override { return self().allocDataProtobuf(m); }
    bool wantsUIFrame() override { return self().wantUIFrame(); }
    void armSleepOnNextExecution() override { self().sleepOnNextExecution = true; }

    bool hasHistory() const override { return history != nullptr; }
    uint16_t historySize() override { return history->size(); }
    bool historyPersistent() const override { return history && history->persistent(); }
    bool historyNewest(meshtastic_Telemetry &m, uint8_t &publishedMask) override
    {
        TelemetryReading<TMetrics> reading;
        if (!history->newest(reading))
            return false;
        m = toTelemetry(reading);
        publishedMask = reading.publishedMask;
        return true;
    }
    bool historyHasUnpublishedNewest(TelemetryPublishChannel ch) override { return history->hasUnpublishedNewest(ch); }
    void historyMarkNewestPublished(TelemetryPublishChannel ch) override { history->markNewestPublished(ch); }
    bool storeReading(const meshtastic_Telemetry &m, uint32_t time, uint32_t deltaSecs) override
    {
        return storeWithRamFallback(history, self().historySlots(), Derived::metricsOf(m), time, deltaSecs, Derived::TAG);
    }
    uint16_t dropTimelessReadings() override { return dropTimelessTelemetryReadings(*history); }
    uint32_t autofitReadMs(const TelemetryCadence &c) override
    {
#if MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
        (void)c;
        return 0;
#else
        return autofitTelemetryReadMs(*history, c);
#endif
    }
    bool sendHistoryBatch(TelemetryPublishChannel ch, bool overMesh) override
    {
#if MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
        (void)ch;
        (void)overMesh;
        return false;
#else
        return sendTelemetryBatch(*history, self().allocDataPacket(), ch, overMesh, newestReadingTime()) != 0;
#endif
    }
    uint16_t historyCapacity() override { return history->capacity(); }
    uint16_t historySpanFromOldestUnpublished(TelemetryPublishChannel ch) override
    {
        return history->spanFromOldestUnpublished(ch);
    }
    bool historyOldestHasTime(TelemetryPublishChannel ch) override
    {
        TelemetryReading<TMetrics> reading;
        TelemetryDating<TMetrics> dating(*history, newestReadingTime());
        for (uint16_t i = 0; i < history->size(); i++) {
            if (history->at(i, reading) && !(reading.publishedMask & ch))
                return dating.timeOf(i, reading) != 0;
        }
        return true;
    }
    void publishHistoryToMqtt() override
    {
        publishTelemetryReadings(*history, newestReadingTime(),
                                 [this](const meshtastic_Telemetry &t) { return self().allocDataProtobuf(t); });
    }
    bool sendOldestHistoryToMesh() override
    {
        return sendOldestTelemetryToMesh(*history, TELEMETRY_PUBLISHED_MQTT_OR_MESH, newestReadingTime(),
                                         [this](const meshtastic_Telemetry &t) { return self().allocDataProtobuf(t); });
    }

    void openHistory()
    {
        // A SENSOR batches between publishes, so its readings have to outlive a reboot or deep sleep
        if (config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR) {
            TelemetryStore<TMetrics> *persistent = self().makePersistentStore();
            if (persistent) {
                history.reset(persistent);
                return;
            }
#if defined(ARCH_ESP32) && !MESHTASTIC_EXCLUDE_MQTT && HAS_NETWORKING
            // The direct uplink publishes at the start of a wake-up, before its read: that reading has to outlive the sleep
            if (isPowerSavingSensor() && telemetryMqttUplinkConfigured()) {
                history.reset(openRetainedStore<TMetrics>());
                if (history)
                    return;
            }
#endif
        }

        history.reset(new (std::nothrow) RamTelemetryStore<TMetrics>(self().historySlots()));
        if (!history)
            LOG_ERROR("%s history: no memory for a store, telemetry disabled", Derived::TAG);
    }
};

#endif
