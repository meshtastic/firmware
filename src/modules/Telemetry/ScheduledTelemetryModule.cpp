#include "configuration.h"

#if HAS_TELEMETRY && (!MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR || !MESHTASTIC_EXCLUDE_AIR_QUALITY_SENSOR)

#include "ScheduledTelemetryModule.h"

TelemetryCadence ScheduledTelemetryCore::configuredCadence() const
{
    const uint32_t meshSecs = meshIntervalSecsHook();
    TelemetryCadence c;
    c.meshMs = Default::getConfiguredOrDefaultMsScaled(meshSecs, default_telemetry_broadcast_interval_secs, onlineNodes(),
                                                       TrafficType::TELEMETRY);
    // Unset, or readings in RAM that die in deep sleep: read at the (scaled) mesh interval
    const bool keepsReadings = !isPowerSavingSensor() || historyPersistent();
    const uint32_t readSecs = keepsReadings ? readIntervalSecsHook() : 0;
    c.readMs =
        readSecs
            ? Default::getConfiguredOrDefaultMs(Default::getConfiguredOrMinimumValue(readSecs, min_telemetry_read_interval_secs))
            : c.meshMs;
    // Not a user setting: a constant, overridable at build time, never below the floor
    const uint32_t phoneSecs = phoneIntervalSecsHook();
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

TelemetryCadence ScheduledTelemetryCore::cadence() const
{
    TelemetryCadence c = configuredCadence();
    applyTelemetryAutofit(c, fitReadMs);
    return c;
}

void ScheduledTelemetryCore::updateAutofit()
{
#if !MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
    const TelemetryCadence c = configuredCadence();
    const uint32_t fitted = autofitReadMs(c);
    if (fitted == fitReadMs)
        return;
    if (fitted)
        LOG_WARN("%s: readings every %us don't fit one %us publish, read every %us", tag(), (unsigned)(c.readMs / 1000),
                 (unsigned)(c.meshMs / 1000), (unsigned)(fitted / 1000));
    else
        LOG_INFO("%s: readings fit one publish again, read every %us", tag(), (unsigned)(c.readMs / 1000));
    fitReadMs = fitted;
#endif
}

uint32_t ScheduledTelemetryCore::lastMeshMs() const
{
    return schedule.lastMeshMs(transmitHistory ? transmitHistory->getLastSentToMeshMillis(txHistoryKey()) : 0);
}

bool ScheduledTelemetryCore::readsSensors()
{
    // Not the sleep-capable list: Power, Health and some Environment sensors are fixed and absent from it
    return measuring && foundSensors;
}

uint32_t ScheduledTelemetryCore::msUntilNeededAwake()
{
    // Without sensors it only keeps a node sleeping that nothing else wakes
    if (!measuring || (!readsSensors() && otherReadsSensors(this)))
        return UINT32_MAX;
    return schedule.msUntilNextAction(Time::getMillis(), cadence(), false, lastMeshMs(), sensorWakeLeadMs(sensorListHook()));
}

bool ScheduledTelemetryCore::isTelemetryBusy()
{
    // Not yet initialised: it may still want a read before the node sleeps
    return warmingUp || immediateSendRequested || (firstTime && measurementEnabledHook());
}

void ScheduledTelemetryCore::onTelemetryDeepSleep(uint32_t sleepMs)
{
    sleepSensorsUntilNextRead(sensorListHook(), sleepMs);
    saveScheduleForSleep(sleepSlot(), schedule);
}

void ScheduledTelemetryCore::seedLatestFromHistory()
{
    // So a request right after boot or a wake-up is answered before the first read
    uint8_t publishedMask;
    if (hasLatest || !historyNewest(latest, publishedMask))
        return;
    hasLatest = true;
    latestSeeded = true;
    onNewLatestHook(latest, true);
}

bool ScheduledTelemetryCore::meshAirtimeAllowed()
{
    return airTime->isTxAllowedChannelUtil(config.device.role != meshtastic_Config_DeviceConfig_Role_SENSOR) &&
           airTime->isTxAllowedAirUtil();
}

meshtastic_MeshPacket *ScheduledTelemetryCore::allocLatestPacket(const meshtastic_Telemetry &m)
{
    meshtastic_MeshPacket *p = allocTelemetryPacket(m);
    if (p && latestSeeded) {
        p->rx_time = m.time;
        // Capture time unknown, or no valid clock to age it against yet: the screen shows no age
        p->has_rx_time = m.time != 0 && getValidTime(RTCQualityFromNet) != 0;
    }
    return p;
}

void ScheduledTelemetryCore::restoreSchedule()
{
    if (restoreScheduleAfterSleep(sleepSlot(), schedule)) {
        LOG_DEBUG("%s: schedule restored after deep sleep", tag());
    } else if (hasHistory()) {
        schedule.adoptLastMeshMs(lastMeshMs());
        const uint16_t dropped = dropTimelessReadings();
        if (dropped)
            LOG_INFO("%s: dropped %u readings without time after a reboot", tag(), (unsigned)dropped);
        if (hasLatest && latest.time == 0)
            hasLatest = false; // seeded from one of them
    }
    if (hasHistory())
        updateAutofit();
}

void ScheduledTelemetryCore::captureReading(uint32_t nowMs, const TelemetryCadence &cadence, bool phoneConnected)
{
    const bool onCadence = schedule.readIsStored(nowMs, cadence);
    bool stored = onCadence;
    meshtastic_Telemetry m = meshtastic_Telemetry_init_zero;
    const bool valid = readSensorsHook(&m);

    if (valid) {
        latest = m;
        hasLatest = true;
        latestSeeded = false;
        latestOnPhone = false;
        onNewLatestHook(m, false);
        if (stored) {
            const uint32_t deltaSecs = schedule.deltaSecs(nowMs);
            uint32_t time = m.time;
            // A sleeping node wakes without a clock while its network is out: count on from the previous reading. Only
            // for the outage, or the sleep timer's error would add up for good
            if (!time && deltaSecs && telemetryMqttUplinkConfigured() && !telemetryMqttUplinkAvailable()) {
                meshtastic_Telemetry previous = meshtastic_Telemetry_init_zero;
                uint8_t publishedMask = 0;
                if (historyNewest(previous, publishedMask) && previous.time)
                    time = previous.time + deltaSecs;
            }
            stored = storeReading(m, time, deltaSecs);
        }
        if (stored)
            updateAutofit();
        LOG_INFO("%s: read %s, %u stored", tag(), stored ? "stored" : "for phone", (unsigned)historySize());
    } else {
        LOG_WARN("%s read failed, keep the previous reading", tag());
    }
    // A reading the store refused does not count as the previous one for deltaSecs
    schedule.onRead(nowMs, onCadence, valid && stored, cadence.readMs, sharedReadAnchorMs(this));

    // A mesh send due in this step copies the phone, so it would get the same reading twice. With the direct
    // uplink the mesh does not take the reading, so the phone gets its own copy
    const bool meshCopySoon = stored && meshTakesReadings(cadence) && schedule.meshDue(nowMs, lastMeshMs(), cadence) &&
                              !cadence.batchReadings && meshAirtimeAllowed();
    if (valid && phoneConnected && !meshCopySoon && service->hasToPhoneRoomForTelemetry() &&
        sendTelemetry(NODENUM_BROADCAST, true) && stored)
        historyMarkNewestPublished(TELEMETRY_PUBLISHED_PHONE);
}

bool ScheduledTelemetryCore::sendTelemetry(NodeNum dest, bool phoneOnly)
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
        uint8_t publishedMask = 0;
        if (!historyNewest(m, publishedMask) || (publishedMask & TELEMETRY_PUBLISHED_MESH))
            return false;
        phoneHasIt = publishedMask & TELEMETRY_PUBLISHED_PHONE;
    }

    logTelemetryHook(m);

    meshtastic_MeshPacket *p = allocTelemetryPacket(m);
    if (!p)
        return false;
    p->to = dest;
    p->decoded.want_response = false;
    p->priority = config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR ? meshtastic_MeshPacket_Priority_RELIABLE
                                                                                   : meshtastic_MeshPacket_Priority_BACKGROUND;

    if (phoneOnly) {
        LOG_INFO("%s: send packet to phone", tag());
        service->sendToPhone(p);
        latestOnPhone = true;
        return true;
    }

    LOG_INFO("%s: send packet to mesh", tag());
    // The copy to the phone only when it has not had this reading yet and its queue takes it
    const bool ccPhone = !phoneHasIt && service->hasToPhoneRoomForTelemetry();
    const ErrorCode res = service->sendToMesh(p, RX_SRC_LOCAL, ccPhone);
    if (res != ERRNO_OK) {
        LOG_WARN("%s: mesh refused the reading (%d), keep it for later", tag(), res);
        return false;
    }
    historyMarkNewestPublished(TELEMETRY_PUBLISHED_MESH);
    if (ccPhone) {
        historyMarkNewestPublished(TELEMETRY_PUBLISHED_PHONE);
        latestOnPhone = true; // the newest stored reading is the latest one
    }
    notifySleepAfterSend();
    return true;
}

bool ScheduledTelemetryCore::sendBufferedTelemetry()
{
#if MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
    return false;
#else
    if (!sendHistoryBatch(TELEMETRY_PUBLISHED_MESH, true))
        return false;
    // The batch is not copied to the client. Its newest reading goes to the phone queue as plain Telemetry, for the
    // app (now or when it connects) and never on air, unless the phone already has it
    if (hasLatest && !latestOnPhone && service->hasToPhoneRoomForTelemetry() && sendTelemetry(NODENUM_BROADCAST, true))
        historyMarkNewestPublished(TELEMETRY_PUBLISHED_PHONE);
    notifySleepAfterSend();
    return true;
#endif
}

bool ScheduledTelemetryCore::screenShowsModule()
{
#if HAS_SCREEN
    return screen && screen->isScreenOn() && wantsUIFrame();
#else
    return false;
#endif
}

bool ScheduledTelemetryCore::startMeasuring(uint32_t &firstRunMs)
{
    foundSensors = firstRunMs != UINT32_MAX;
    if (!foundSensors) {
        if (!measurementEnabledHook() || !isPowerSavingSensor())
            return false;
        LOG_WARN("%s: no sensor found, keep sleeping on the read schedule", tag());
        firstRunMs = DEFAULT_SENSOR_MINIMUM_WAIT_TIME_BETWEEN_READS;
    }
    measuring = true;
    return true;
}

bool ScheduledTelemetryCore::meshTakesReadings(const TelemetryCadence &c) const
{
    // With the direct uplink the broker takes the readings; the mesh only on an immediate request or as a fallback
    return !(c.mqttMs && telemetryMqttUplinkConfigured()) || immediateSendRequested;
}

bool ScheduledTelemetryCore::meshFallbackDue(uint32_t nowMs, const TelemetryCadence &c)
{
    const uint16_t capacity = historyCapacity();
    const uint16_t room = capacity > 1 ? capacity - 1 : 0;
    const uint32_t untilPublishMs = telemetryMqttUplinkAvailable() ? schedule.msUntilMqtt(nowMs, c) : c.mqttMs;
    const uint32_t incoming = c.readMs ? (untilPublishMs + c.readMs - 1) / c.readMs : 0;
    // From the oldest reading neither path has taken through the newest: newer readings sent on their own do not
    // move that one away from being overwritten
    const uint16_t pending = historySpanFromOldestUnpublished(TELEMETRY_PUBLISHED_MQTT_OR_MESH);
    if (pending + incoming <= room)
        return false;
    LOG_INFO("%s: %u readings wait for the broker, %u more before it can take them: mesh the oldest", tag(), (unsigned)pending,
             (unsigned)incoming);
    return true;
}

uint32_t ScheduledTelemetryCore::newestReadingTime()
{
    const uint32_t now = getValidTime(RTCQualityDevice);
    return now && schedule.lastValidMs ? now - schedule.deltaSecs(Time::getMillis()) : 0;
}

bool ScheduledTelemetryCore::sendAsBatch(const TelemetryCadence &c, TelemetryPublishChannel ch)
{
#if MESHTASTIC_EXCLUDE_TELEMETRY_BATCH
    return false;
#else
    return c.batchReadings || !historyOldestHasTime(ch);
#endif
}

void ScheduledTelemetryCore::notifySleepAfterSend()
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

int32_t ScheduledTelemetryCore::runSchedule(uint32_t pollMs)
{
    const TelemetryCadence c = cadence();
    const bool phoneConnected = service->api_state != MeshService::STATE_DISCONNECTED && !isPowerSavingSensor();
    // Someone is looking at the values: a client, or this module's frame on a lit screen. Reads then come at the
    // phone cadence, as develop refreshed its screen values
    const bool live = phoneConnected || (!isPowerSavingSensor() && screenShowsModule());
    uint32_t nowMs = Time::getMillis();

    const uint32_t msUntilRead = schedule.msUntilRead(nowMs, c, live);
    const uint32_t waitMs = prepareSensorsForRead(sensorListHook(), msUntilRead);
    warmingUp = msUntilRead == 0 && waitMs > 0;
    if (warmingUp) {
        LOG_DEBUG("%s: sensors warming up, %ums", tag(), (unsigned)waitMs);
        return min(waitMs, pollMs);
    }

    if (msUntilRead == 0) {
        captureReading(nowMs, c, phoneConnected);
        nowMs = Time::getMillis();
        sleepSensorsUntilNextRead(sensorListHook(), schedule.msUntilRead(nowMs, c, live));
    }

    const uint32_t lastMesh = lastMeshMs();
    const bool meshAllowed = meshAirtimeAllowed();
    // With the direct uplink the broker takes the stored readings: the mesh only gets them as a fallback, below
    const bool directUplink = c.mqttMs && telemetryMqttUplinkConfigured();
    const bool meshDue = immediateSendRequested || (schedule.meshDue(nowMs, lastMesh, c) && !schedule.storedReadSoon(nowMs, c));

    if (meshDue) {
        bool sent = false;
        if (shouldSendToMesh(meshTakesReadings(c) && historyHasUnpublishedNewest(TELEMETRY_PUBLISHED_MESH), meshDue,
                             meshAllowed)) {
            sent = c.batchReadings ? sendBufferedTelemetry() : sendTelemetry(NODENUM_BROADCAST, false);
            // One attempt per request: a failed one leaves the reading to the scheduled retries, not a sleep-blocking loop
            immediateSendRequested = false;
        }
        if (sent) {
            schedule.onMeshSent(nowMs);
            noteSentToMesh();
            if (transmitHistory)
                transmitHistory->setLastSentToMesh(txHistoryKey());
        } else {
            LOG_DEBUG("%s: mesh due, %s, retry later", tag(), meshAllowed ? "nothing new to send" : "airtime limit");
            schedule.onMeshSkipped(nowMs,
                                   meshAllowed ? schedule.meshRetryWhenEmpty(nowMs, c) : TelemetryScheduler::MESH_RETRY_MS);
        }
    }

    // SENSOR role: readings the broker has not had, straight to it. Unreachable, they stay pending; the
    // attempt still counts so an awake node does not spin, and a sleepy one retries on the next read.
    if (schedule.mqttDue(nowMs, c)) {
        if (telemetryMqttUplinkAvailable()) {
            if (sendAsBatch(c, TELEMETRY_PUBLISHED_MQTT)) {
                // A batch is one packet: go on until the broker has every reading, or refuses one
                for (uint8_t i = 0;
                     i < TELEMETRY_MAX_MQTT_BATCHES_PER_PUBLISH && sendHistoryBatch(TELEMETRY_PUBLISHED_MQTT, false); i++) {
                }
            } else {
                publishHistoryToMqtt();
            }
            schedule.onMqttPublished(nowMs);
        } else if (!c.publishOnReads) {
            schedule.onMqttPublished(nowMs);
        }
    }

    // Readings the broker would not get before the store overwrites them go to the mesh, one packet a step
    if (directUplink && meshAllowed && meshFallbackDue(nowMs, c)) {
        const bool sent = sendAsBatch(c, TELEMETRY_PUBLISHED_MQTT_OR_MESH)
                              ? sendHistoryBatch(TELEMETRY_PUBLISHED_MQTT_OR_MESH, true)
                              : sendOldestHistoryToMesh();
        if (sent) {
            noteSentToMesh();
            if (transmitHistory)
                transmitHistory->setLastSentToMesh(txHistoryKey());
        }
    }

    if (isPowerSavingSensor() && sharedSleepBudgetMs() >= TELEMETRY_MIN_DEEP_SLEEP_MS) {
        // Grace period so the queued packet leaves before the radio is powered down
        armSleepOnNextExecution();
        preflightSleepDeferrals = 0;
        LOG_DEBUG("%s: start next execution in 5s, then sleep", tag());
        return FIVE_SECONDS_MS;
    }

    nowMs = Time::getMillis();
    const uint32_t nextMs = schedule.msUntilNextAction(nowMs, c, live, lastMeshMs(), sensorWakeLeadMs(sensorListHook()));
    const uint32_t nextWakeMs = prepareSensorsForRead(sensorListHook(), schedule.msUntilRead(nowMs, c, live));
    uint32_t next = min(nextMs, nextWakeMs);
    if (immediateSendRequested)
        next = min(next, TelemetryScheduler::MESH_RETRY_MS);
    return max((uint32_t)DEFAULT_SENSOR_MINIMUM_WAIT_TIME_BETWEEN_READS, min(next, pollMs));
}

#endif
