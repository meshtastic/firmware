#pragma once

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

/**
 * The scheduled read, store and publish shared by the telemetry modules: a read grid that stores readings, mesh
 * publishes (single or batched), the MQTT uplink, the phone copy and the shared deep sleep.
 *
 * Derived supplies (and befriends this class for them):
 *   static constexpr const char *TAG;                        log prefix
 *   static constexpr uint16_t TX_HISTORY_KEY;                TransmitHistory key
 *   static constexpr TelemetrySleepSlot SLEEP_SLOT;
 *   static constexpr bool BATCHES;                           false when TelemetryRecord has no variant for it
 *   uint32_t meshIntervalSecs() const;                       configured mesh interval, 0 = default
 *   uint32_t readIntervalSecs() const;                       configured read interval, 0 = unset
 *   uint32_t phoneIntervalSecs() const;                      compile-time override (userPrefs), 0 = default
 *   bool measurementEnabled() const;
 *   TelemetryStore<TMetrics> *makePersistentStore();         a usable file store, else nullptr (RAM)
 *   uint16_t historySlots() const;
 *   bool readSensors(meshtastic_Telemetry *m);
 *   void logTelemetry(const meshtastic_Telemetry &m);
 *   void onNewLatest(const meshtastic_Telemetry &m, bool seeded);   screen hook
 *   std::forward_list<TelemetrySensor *> &sensorList();      this module's sensors (defined in its .cpp)
 *   static TMetrics metricsOf(const meshtastic_Telemetry &m);
 *   allocDataProtobuf() / allocDataPacket() from ProtobufModule
 */
template <typename Derived, typename TMetrics> class ScheduledTelemetryModule : public BaseTelemetryModule
{
  public:
    /// Mesh policy: a due publish goes out only with airtime and an unsent reading
    static bool shouldSendToMesh(bool haveUnsentReading, bool meshDue, bool meshAllowed)
    {
        return meshDue && meshAllowed && haveUnsentReading;
    }

  protected:
    Derived &self() { return static_cast<Derived &>(*this); }
    const Derived &self() const { return static_cast<const Derived &>(*this); }

    std::unique_ptr<TelemetryStore<TMetrics>> history;
    TelemetryScheduler schedule;
    uint32_t fitReadMs = 0;                                       // autofit read interval, 0 = the configured one fits
    meshtastic_Telemetry latest = meshtastic_Telemetry_init_zero; // newest valid read, stored or not
    bool hasLatest = false;
    bool warmingUp = false;
    bool measuring = false; // initialised with sensors to read, so it takes part in the shared sleep
    bool firstTime = true;
    bool immediateSendRequested = false;
    bool latestOnPhone = false; // the newest reading already reached the phone queue, as its own packet or a mesh copy

    TelemetryCadence configuredCadence() const
    {
        const uint32_t meshSecs = self().meshIntervalSecs();
        TelemetryCadence c;
        c.meshMs = Default::getConfiguredOrDefaultMsScaled(meshSecs, default_telemetry_broadcast_interval_secs,
                                                           self().numOnlineNodes, TrafficType::TELEMETRY);
        // Unset: read as often as the mesh publishes, as before the read interval existed. That is the scaled mesh
        // interval, so a regional throttle or a busy mesh slows the reads too.
        const uint32_t readSecs = self().readIntervalSecs();
        c.readMs = readSecs ? Default::getConfiguredOrDefaultMs(
                                  Default::getConfiguredOrMinimumValue(readSecs, min_telemetry_read_interval_secs))
                            : c.meshMs;
        // Not a user setting: a constant, overridable at build time, never below the floor
        const uint32_t phoneSecs = self().phoneIntervalSecs();
        c.phoneMs = Default::getConfiguredOrDefaultMs(
            phoneSecs ? Default::getConfiguredOrMinimumValue(phoneSecs, min_telemetry_phone_interval_secs) : 0,
            default_telemetry_phone_interval_secs);
        // Deep sleeping, each uplink costs a Wi-Fi join: batch it like the mesh, on the read wake-ups
        c.publishOnReads = isPowerSavingSensor();
        c.mqttMs = config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR && moduleConfig.mqtt.telemetry_uplink_enabled
                       ? (c.publishOnReads ? c.meshMs : c.readMs)
                       : 0;
        // A SENSOR batches only when it reads more often than it publishes; otherwise each reading goes out
        // on its own as Telemetry, which every client and node already understands. Only with a read interval set:
        // a scaled mesh interval alone never switches a node to batches.
        c.batchReadings = Derived::BATCHES && readSecs && config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR &&
                          c.readMs < c.meshMs;
        return c;
    }

    TelemetryCadence cadence() const
    {
        TelemetryCadence c = configuredCadence();
        applyTelemetryAutofit(c, fitReadMs);
        return c;
    }

    void updateAutofit()
    {
        if constexpr (!Derived::BATCHES)
            return;
        const TelemetryCadence c = configuredCadence();
        const uint32_t fitted = autofitTelemetryReadMs(*history, c);
        if (fitted == fitReadMs)
            return;
        if (fitted)
            LOG_WARN("%s: a %us mesh packet can't carry readings every %us, read every %us", Derived::TAG,
                     (unsigned)(c.meshMs / 1000), (unsigned)(c.readMs / 1000), (unsigned)(fitted / 1000));
        else
            LOG_INFO("%s: readings fit the mesh packet again, read every %us", Derived::TAG, (unsigned)(c.readMs / 1000));
        fitReadMs = fitted;
    }

    uint32_t lastMeshMs() const
    {
        return schedule.lastMeshMs(transmitHistory ? transmitHistory->getLastSentToMeshMillis(Derived::TX_HISTORY_KEY) : 0);
    }

    uint32_t msUntilNeededAwake() override
    {
        if (!measuring)
            return UINT32_MAX;
        return schedule.msUntilNextAction(Time::getMillis(), cadence(), false, lastMeshMs(),
                                          sensorWakeLeadMs(self().sensorList()));
    }

    bool isTelemetryBusy() override
    {
        // Not yet initialised: it may still want a read before the node sleeps
        return warmingUp || immediateSendRequested || (firstTime && self().measurementEnabled());
    }

    void onTelemetryDeepSleep(uint32_t sleepMs) override
    {
        sleepSensorsUntilNextRead(self().sensorList(), sleepMs);
        saveScheduleForSleep(Derived::SLEEP_SLOT, schedule);
    }

    uint32_t readGridStampMs() const override { return measuring ? schedule.lastStoredMs : 0; }

    void openHistory()
    {
        // A SENSOR batches between publishes, so its readings have to outlive a reboot or deep sleep
        if (config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR) {
            TelemetryStore<TMetrics> *persistent = self().makePersistentStore();
            if (persistent) {
                history.reset(persistent);
                return;
            }
        }

        history.reset(new (std::nothrow) RamTelemetryStore<TMetrics>(self().historySlots()));
        if (!history)
            LOG_ERROR("%s history: no memory for a store, telemetry disabled", Derived::TAG);
    }

    bool storeReading(const TMetrics &metrics, uint32_t time, uint32_t deltaSecs)
    {
        return storeWithRamFallback(history, self().historySlots(), metrics, time, deltaSecs, Derived::TAG);
    }

    void seedLatestFromHistory()
    {
        // So a request right after boot or a wake-up is answered before the first read
        TelemetryReading<TMetrics> reading;
        if (hasLatest || !history->newest(reading))
            return;
        latest = toTelemetry(reading);
        hasLatest = true;
        self().onNewLatest(latest, true);
    }

    /// First run after boot or a wake-up: restore the read grid, or start one from what was last sent
    void restoreSchedule()
    {
        if (restoreScheduleAfterSleep(Derived::SLEEP_SLOT, schedule)) {
            LOG_DEBUG("%s: schedule restored after deep sleep", Derived::TAG);
        } else if (history) {
            schedule.adoptLastMeshMs(lastMeshMs());
            const uint16_t dropped = dropTimelessTelemetryReadings(*history);
            if (dropped)
                LOG_INFO("%s: dropped %u readings without time after a reboot", Derived::TAG, (unsigned)dropped);
            if (hasLatest && latest.time == 0)
                hasLatest = false; // seeded from one of them
        }
        if (history)
            updateAutofit();
    }

    void captureReading(uint32_t nowMs, const TelemetryCadence &cadence, bool phoneConnected)
    {
        const bool onCadence = schedule.readIsStored(nowMs, cadence);
        bool stored = onCadence;
        meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
        const bool valid = self().readSensors(&m);

        if (valid) {
            latest = m;
            hasLatest = true;
            latestOnPhone = false;
            self().onNewLatest(m, false);
            if (stored)
                stored = storeReading(Derived::metricsOf(m), m.time, schedule.deltaSecs(nowMs));
            if (stored)
                updateAutofit();
            LOG_INFO("%s: read %s, %u stored", Derived::TAG, stored ? "stored" : "for phone", (unsigned)history->size());
        } else {
            LOG_WARN("%s read failed, keep the previous reading", Derived::TAG);
        }
        // A reading the store refused does not count as the previous one for deltaSecs
        schedule.onRead(nowMs, onCadence, valid && stored, cadence.readMs, sharedReadAnchorMs(this));

        // A mesh send due in this step copies the phone, so it would get the same reading twice
        const bool meshCopySoon = stored && schedule.meshDue(nowMs, lastMeshMs(), cadence) && !cadence.batchReadings;
        if (valid && phoneConnected && !meshCopySoon && service->hasToPhoneRoomForTelemetry() &&
            sendTelemetry(NODENUM_BROADCAST, true) && stored)
            history->markNewestPublished(TELEMETRY_PUBLISHED_PHONE);
    }

    bool sendTelemetry(NodeNum dest = NODENUM_BROADCAST, bool phoneOnly = false)
    {
        meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
        bool phoneHasIt = false;
        if (phoneOnly) {
            // The phone gets every read, stored or not
            if (!hasLatest)
                return false;
            m = latest;
        } else {
            // One fetch then check the mask: on a file-backed store each read costs an open
            TelemetryReading<TMetrics> reading;
            if (!history->newest(reading) || (reading.publishedMask & TELEMETRY_PUBLISHED_MESH))
                return false;
            m = toTelemetry(reading);
            phoneHasIt = reading.publishedMask & TELEMETRY_PUBLISHED_PHONE;
        }

        self().logTelemetry(m);

        meshtastic_MeshPacket *p = self().allocDataProtobuf(m);
        if (!p)
            return false;
        p->to = dest;
        p->decoded.want_response = false;
        p->priority = config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR
                          ? meshtastic_MeshPacket_Priority_RELIABLE
                          : meshtastic_MeshPacket_Priority_BACKGROUND;

        if (phoneOnly) {
            LOG_INFO("%s: send packet to phone", Derived::TAG);
            service->sendToPhone(p);
            latestOnPhone = true;
            return true;
        }

        LOG_INFO("%s: send packet to mesh", Derived::TAG);
        // The copy to the phone only when it has not had this reading yet
        const ErrorCode res = service->sendToMesh(p, RX_SRC_LOCAL, !phoneHasIt);
        if (res != ERRNO_OK) {
            LOG_WARN("%s: mesh refused the reading (%d), keep it for later", Derived::TAG, res);
            return false;
        }
        history->markNewestPublished(TELEMETRY_PUBLISHED_MESH);
        history->markNewestPublished(TELEMETRY_PUBLISHED_PHONE);
        latestOnPhone = true; // the newest stored reading is the latest one
        notifySleepAfterSend();
        return true;
    }

    bool sendBufferedTelemetry()
    {
        if constexpr (!Derived::BATCHES)
            return false;
        if (sendTelemetryBatch(*history, self().allocDataPacket(), TELEMETRY_PUBLISHED_MESH) == 0)
            return false;
        // The batch is not copied to the client. Its newest reading goes to the phone queue as plain Telemetry, for the
        // app (now or when it connects) and never on air, unless the phone already has it
        if (hasLatest && !latestOnPhone && service->hasToPhoneRoomForTelemetry() && sendTelemetry(NODENUM_BROADCAST, true))
            history->markNewestPublished(TELEMETRY_PUBLISHED_PHONE);
        notifySleepAfterSend();
        return true;
    }

    void publishBatchToMqtt()
    {
        if constexpr (Derived::BATCHES)
            sendTelemetryBatch(*history, self().allocDataPacket(), TELEMETRY_PUBLISHED_MQTT);
    }

    bool screenShowsModule()
    {
#if HAS_SCREEN
        return screen && screen->isScreenOn() && self().wantUIFrame();
#else
        return false;
#endif
    }

    void notifySleepAfterSend()
    {
        if (!isPowerSavingSensor())
            return;
        meshtastic_ClientNotification *notification = clientNotificationPool.allocZeroed();
        if (!notification)
            return;
        notification->level = meshtastic_LogRecord_Level_INFO;
        notification->type = meshtastic_ClientNotification_NotificationType_TELEMETRY_SENT_SLEEPING;
        notification->time = getValidTime(RTCQualityFromNet);
        snprintf(notification->message, sizeof(notification->message), "Sending telemetry and sleeping until the next read");
        service->sendClientNotification(notification);
    }

    /**
     * One scheduled step after the module's own checks and sensor polling: read when due, publish to mesh and MQTT,
     * then arm the shared deep sleep or return the time to the next action.
     * @param pollMs soonest poll a sensor asked for, UINT32_MAX for none
     */
    int32_t runSchedule(uint32_t pollMs)
    {
        const TelemetryCadence c = cadence();
        const bool phoneConnected = service->api_state != MeshService::STATE_DISCONNECTED && !isPowerSavingSensor();
        // Someone is looking at the values: a client, or this module's frame on a lit screen. Reads then come at the
        // phone cadence, as develop refreshed its screen values
        const bool live = phoneConnected || (!isPowerSavingSensor() && screenShowsModule());
        uint32_t nowMs = Time::getMillis();

        const uint32_t msUntilRead = schedule.msUntilRead(nowMs, c, live);
        const uint32_t waitMs = prepareSensorsForRead(self().sensorList(), msUntilRead);
        warmingUp = msUntilRead == 0 && waitMs > 0;
        if (warmingUp) {
            LOG_DEBUG("%s: sensors warming up, %ums", Derived::TAG, (unsigned)waitMs);
            return min(waitMs, pollMs);
        }

        if (msUntilRead == 0) {
            captureReading(nowMs, c, phoneConnected);
            nowMs = Time::getMillis();
            sleepSensorsUntilNextRead(self().sensorList(), schedule.msUntilRead(nowMs, c, live));
        }

        const uint32_t lastMesh = lastMeshMs();
        const bool meshAllowed =
            airTime->isTxAllowedChannelUtil(config.device.role != meshtastic_Config_DeviceConfig_Role_SENSOR) &&
            airTime->isTxAllowedAirUtil();
        const bool meshDue =
            immediateSendRequested || (schedule.meshDue(nowMs, lastMesh, c) && !schedule.storedReadSoon(nowMs, c));

        if (meshDue) {
            bool sent = false;
            if (shouldSendToMesh(history->hasUnpublishedNewest(TELEMETRY_PUBLISHED_MESH), meshDue, meshAllowed))
                sent = c.batchReadings ? sendBufferedTelemetry() : sendTelemetry(NODENUM_BROADCAST, false);
            if (sent) {
                immediateSendRequested = false;
                schedule.onMeshSent(nowMs);
                noteSentToMesh();
                if (transmitHistory)
                    transmitHistory->setLastSentToMesh(Derived::TX_HISTORY_KEY);
            } else {
                LOG_DEBUG("%s: mesh due, %s, retry later", Derived::TAG, meshAllowed ? "nothing new to send" : "airtime limit");
                schedule.onMeshSkipped(nowMs,
                                       meshAllowed ? schedule.meshRetryWhenEmpty(nowMs, c) : TelemetryScheduler::MESH_RETRY_MS);
            }
        }

        // SENSOR role: readings the broker has not had, straight to it without going on air.
        // Unreachable broker: the readings stay pending for MQTT. Awake, that counts as an attempt so the due
        // uplink does not spin; on reads, the next read's wake-up tries again.
        if (schedule.mqttDue(nowMs, c)) {
            if (telemetryMqttUplinkAvailable()) {
                if (c.batchReadings)
                    publishBatchToMqtt();
                else
                    publishTelemetryReadings(*history,
                                             [this](const meshtastic_Telemetry &t) { return self().allocDataProtobuf(t); });
                schedule.onMqttPublished(nowMs);
            } else if (!c.publishOnReads) {
                schedule.onMqttPublished(nowMs);
            }
        }

        if (isPowerSavingSensor() && sharedSleepBudgetMs() >= TELEMETRY_MIN_DEEP_SLEEP_MS) {
            // Grace period so the queued packet leaves before the radio is powered down
            self().sleepOnNextExecution = true;
            preflightSleepDeferrals = 0;
            LOG_DEBUG("%s: start next execution in 5s, then sleep", Derived::TAG);
            return FIVE_SECONDS_MS;
        }

        nowMs = Time::getMillis();
        const uint32_t nextMs = schedule.msUntilNextAction(nowMs, c, live, lastMeshMs(), sensorWakeLeadMs(self().sensorList()));
        const uint32_t nextWakeMs = prepareSensorsForRead(self().sensorList(), schedule.msUntilRead(nowMs, c, live));
        uint32_t next = min(nextMs, nextWakeMs);
        if (immediateSendRequested)
            next = min(next, TelemetryScheduler::MESH_RETRY_MS);
        return max((uint32_t)DEFAULT_SENSOR_MINIMUM_WAIT_TIME_BETWEEN_READS, min(next, pollMs));
    }
};
