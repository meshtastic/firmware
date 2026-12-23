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

/// Scheduled read, store and publish shared by the telemetry modules. Derived supplies the hooks called via
/// self() (TAG, intervals, store, readSensors, onNewLatest, sensorList...) and befriends this class for them.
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
    bool latestSeeded = false; // latest came from history, not from a read this boot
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
        // Unset, or readings in RAM that die in deep sleep: read at the (scaled) mesh interval
        const bool keepsReadings = !isPowerSavingSensor() || (history && history->persistent());
        const uint32_t readSecs = keepsReadings ? self().readIntervalSecs() : 0;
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
#if !MESHTASTIC_EXCLUDE_MQTT && HAS_NETWORKING
        c.mqttMs = config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR && moduleConfig.mqtt.telemetry_uplink_enabled
                       ? (c.publishOnReads ? c.meshMs : c.readMs)
                       : 0;
#else
        c.mqttMs = 0; // no network of its own: no direct uplink
#endif
        // A SENSOR batches only when its read interval is set and shorter than the mesh interval;
        // otherwise each reading goes out alone as Telemetry, which every client understands.
#if !MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
        c.batchReadings = readSecs && config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR && c.readMs < c.meshMs;
#endif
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
#if !MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
        const TelemetryCadence c = configuredCadence();
        const uint32_t fitted = autofitTelemetryReadMs(*history, c);
        if (fitted == fitReadMs)
            return;
        if (fitted)
            LOG_WARN("%s: readings every %us don't fit one %us publish, read every %us", Derived::TAG,
                     (unsigned)(c.readMs / 1000), (unsigned)(c.meshMs / 1000), (unsigned)(fitted / 1000));
        else
            LOG_INFO("%s: readings fit one publish again, read every %us", Derived::TAG, (unsigned)(c.readMs / 1000));
        fitReadMs = fitted;
#endif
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
        latestSeeded = true;
        self().onNewLatest(latest, true);
    }

    static bool meshAirtimeAllowed()
    {
        return airTime->isTxAllowedChannelUtil(config.device.role != meshtastic_Config_DeviceConfig_Role_SENSOR) &&
               airTime->isTxAllowedAirUtil();
    }

    /// A packet of the latest reading for the screen, aged from its capture when it came from history
    meshtastic_MeshPacket *allocLatestPacket(const meshtastic_Telemetry &m)
    {
        meshtastic_MeshPacket *p = self().allocDataProtobuf(m);
        if (p && latestSeeded) {
            p->rx_time = m.time;
            // Capture time unknown, or no valid clock to age it against yet: the screen shows no age
            p->has_rx_time = m.time != 0 && getValidTime(RTCQualityFromNet) != 0;
        }
        return p;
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
            latestSeeded = false;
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
        const bool meshCopySoon =
            stored && schedule.meshDue(nowMs, lastMeshMs(), cadence) && !cadence.batchReadings && meshAirtimeAllowed();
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
        // The copy to the phone only when it has not had this reading yet and its queue takes it
        const bool ccPhone = !phoneHasIt && service->hasToPhoneRoomForTelemetry();
        const ErrorCode res = service->sendToMesh(p, RX_SRC_LOCAL, ccPhone);
        if (res != ERRNO_OK) {
            LOG_WARN("%s: mesh refused the reading (%d), keep it for later", Derived::TAG, res);
            return false;
        }
        history->markNewestPublished(TELEMETRY_PUBLISHED_MESH);
        if (ccPhone) {
            history->markNewestPublished(TELEMETRY_PUBLISHED_PHONE);
            latestOnPhone = true; // the newest stored reading is the latest one
        }
        notifySleepAfterSend();
        return true;
    }

    bool sendBufferedTelemetry()
    {
#if MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
        return false;
#else
        if (sendTelemetryBatch(*history, self().allocDataPacket(), TELEMETRY_PUBLISHED_MESH, true) == 0)
            return false;
        // The batch is not copied to the client. Its newest reading goes to the phone queue as plain Telemetry, for the
        // app (now or when it connects) and never on air, unless the phone already has it
        if (hasLatest && !latestOnPhone && service->hasToPhoneRoomForTelemetry() && sendTelemetry(NODENUM_BROADCAST, true))
            history->markNewestPublished(TELEMETRY_PUBLISHED_PHONE);
        notifySleepAfterSend();
        return true;
#endif
    }

    bool screenShowsModule()
    {
#if HAS_SCREEN
        return screen && screen->isScreenOn() && self().wantUIFrame();
#else
        return false;
#endif
    }

    /// Direct uplink: the readings the broker has not taken, plus those due before it can next take them, would no
    /// longer fit the store. With the broker out of reach that is one publish interval's readings.
    bool meshFallbackDue(uint32_t nowMs, const TelemetryCadence &c)
    {
        const uint16_t room = history->capacity() > 1 ? history->capacity() - 1 : 0;
        const uint32_t untilPublishMs = telemetryMqttUplinkAvailable() ? schedule.msUntilMqtt(nowMs, c) : c.mqttMs;
        const uint32_t incoming = c.readMs ? (untilPublishMs + c.readMs - 1) / c.readMs : 0;
        const uint16_t pending = history->countUnpublished(TELEMETRY_PUBLISHED_MQTT);
        if (pending + incoming <= room)
            return false;
        LOG_INFO("%s: %u readings wait for the broker, %u more before it can take them: mesh the oldest", Derived::TAG,
                 (unsigned)pending, (unsigned)incoming);
        return true;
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

    /// One scheduled step: read when due, publish to mesh and MQTT, then sleep or return ms to the next action.
    /// @param pollMs soonest poll a sensor asked for, UINT32_MAX for none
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
        const bool meshAllowed = meshAirtimeAllowed();
        // With the direct uplink the broker takes the stored readings: the mesh only gets them as a fallback, below
        const bool directUplink = c.mqttMs && telemetryMqttUplinkConfigured();
        const bool meshDue =
            immediateSendRequested || (schedule.meshDue(nowMs, lastMesh, c) && !schedule.storedReadSoon(nowMs, c));

        if (meshDue) {
            bool sent = false;
            const bool meshTakesReadings = !directUplink || immediateSendRequested;
            if (shouldSendToMesh(meshTakesReadings && history->hasUnpublishedNewest(TELEMETRY_PUBLISHED_MESH), meshDue,
                                 meshAllowed))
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

        // SENSOR role: readings the broker has not had, straight to it. Unreachable, they stay pending; the
        // attempt still counts so an awake node does not spin, and a sleepy one retries on the next read.
        if (schedule.mqttDue(nowMs, c)) {
            if (telemetryMqttUplinkAvailable()) {
#if !MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
                if (c.batchReadings)
                    // A batch is one packet: go on until the broker has every reading, or refuses one
                    for (uint8_t i = 0;
                         i < TELEMETRY_MAX_MQTT_BATCHES_PER_PUBLISH &&
                         sendTelemetryBatch(*history, self().allocDataPacket(), TELEMETRY_PUBLISHED_MQTT, false) > 0;
                         i++) {
                    }
                else
#endif
                    publishTelemetryReadings(*history,
                                             [this](const meshtastic_Telemetry &t) { return self().allocDataProtobuf(t); });
                schedule.onMqttPublished(nowMs);
            } else if (!c.publishOnReads) {
                schedule.onMqttPublished(nowMs);
            }
        }

        // Readings the broker would not get before the store overwrites them go to the mesh, one packet a step
        if (directUplink && meshAllowed && meshFallbackDue(nowMs, c)) {
#if !MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
            const bool sent =
                c.batchReadings
                    ? sendTelemetryBatch(*history, self().allocDataPacket(), TELEMETRY_PUBLISHED_MQTT, true) > 0
                    : sendOldestTelemetryToMesh(*history, TELEMETRY_PUBLISHED_MQTT,
                                                [this](const meshtastic_Telemetry &t) { return self().allocDataProtobuf(t); });
#else
            const bool sent =
                sendOldestTelemetryToMesh(*history, TELEMETRY_PUBLISHED_MQTT,
                                          [this](const meshtastic_Telemetry &t) { return self().allocDataProtobuf(t); });
#endif
            if (sent) {
                noteSentToMesh();
                if (transmitHistory)
                    transmitHistory->setLastSentToMesh(Derived::TX_HISTORY_KEY);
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
