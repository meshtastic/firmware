#pragma once

#include "DebugConfiguration.h"
#include "NodeDB.h"
#include "TelemetrySleep.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "configuration.h"
#include "sleep.h"

class BaseTelemetryModule
{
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
        // The drain budget only runs once no peer is still due, so a peer's packet gets a full one
        if (peerStillDue()) {
            preflightSleepDeferrals = 0;
            return false;
        }
        if (doPreflightSleep(true) || preflightSleepDeferrals >= MAX_PREFLIGHT_SLEEP_DEFERRALS)
            return false;
        preflightSleepDeferrals++;
        LOG_DEBUG("Radio busy, defer deep sleep");
        return true;
    }

    /// True if a request must stay unanswered because this kind of metrics went out less than 3 minutes ago.
    /// A SENSOR always answers, and so does any node to its own client.
    static bool isReplyTooSoon(const meshtastic_MeshPacket &req, uint32_t lastReplyMs)
    {
        if (isFromUs(&req) || config.device.role == meshtastic_Config_DeviceConfig_Role_SENSOR)
            return false;
        // Not Throttle: it reads the raw clock, which is behind a stamp taken on the tick where the clock is 0
        return lastReplyMs && Time::stampMillis() - lastReplyMs < MIN_REPLY_INTERVAL_MS;
    }

    /// Note a reply that goes out on the mesh in lastReplyMs, and pass it through
    static meshtastic_MeshPacket *trackReply(const meshtastic_MeshPacket &req, meshtastic_MeshPacket *reply,
                                             uint32_t &lastReplyMs)
    {
        if (reply && !isFromUs(&req))
            lastReplyMs = Time::stampMillis();
        return reply;
    }

    static constexpr uint32_t MIN_REPLY_INTERVAL_MS = 3 * 60 * 1000;
    uint32_t lastReplyMs = 0; // last reply to a mesh request, 0 = none yet

    // While sleepOnNextExecution is pending, counts how often the deep sleep was postponed
    // because doPreflightSleep() vetoed it (e.g. radio still transmitting)
    uint32_t preflightSleepDeferrals = 0;

    /// Time to this module's next mesh send, 0 while it is due
    virtual uint32_t msUntilNextSend() { return UINT32_MAX; }

    /// A module that sends from a power-saving SENSOR registers here at init, so another module's send does not
    /// sleep the node while it is still due
    void registerForSharedSleep()
    {
        uint8_t &count = sleepRegistryCount();
        for (uint8_t i = 0; i < count; i++)
            if (sleepRegistry()[i] == this)
                return;
        if (count < MAX_SLEEP_MODULES)
            sleepRegistry()[count++] = this;
    }

    /**
     * Call while a deep sleep is pending: true once no other registered module is still due to send (or after
     * TELEMETRY_SLEEP_MAX_WAIT_MS from this module's first request), with sleepMs set to the shortest time to a send.
     * Otherwise the caller reschedules and asks again.
     */
    bool readyForSharedSleep(uint32_t ownIntervalMs, uint32_t &sleepMs)
    {
        const bool waitStarting = !sharedSleepWaitStartMs;
        if (waitStarting) {
            sharedSleepWaitStartMs = Time::skipZero(Time::getMillis());
            // Counted from now, also after a failed read
            const uint32_t ownUntilSendMs = msUntilNextSend();
            sharedSleepNextSendMs = ownUntilSendMs ? ownUntilSendMs : ownIntervalMs;
        }
        uint32_t untilSendMs[MAX_SLEEP_MODULES] = {};
        const uint8_t count = sleepRegistryCount();
        // cppcheck-suppress unsignedLessThanZero ; count is set at runtime by registerForSharedSleep()
        for (uint8_t i = 0; i < count; i++)
            untilSendMs[i] = sleepRegistry()[i]->untilSharedSleepSendMs();
        if (!telemetrySleepDecision(untilSendMs, count, Throttle::hasElapsed(sharedSleepWaitStartMs, TELEMETRY_SLEEP_MAX_WAIT_MS),
                                    ownIntervalMs, sleepMs)) {
            if (waitStarting)
                LOG_DEBUG("Deep sleep waits for another telemetry module to send");
            return false;
        }
        sharedSleepWaitStartMs = 0;
        return true;
    }

  private:
    static constexpr uint8_t MAX_SLEEP_MODULES = 4; // Environment, Air Quality, Power, Health
    static BaseTelemetryModule **sleepRegistry()
    {
        static BaseTelemetryModule *modules[MAX_SLEEP_MODULES] = {};
        return modules;
    }
    static uint8_t &sleepRegistryCount()
    {
        static uint8_t count = 0;
        return count;
    }
    /// Time to this module's next send as the shared sleep counts it: from its own sleep request once it made one
    uint32_t untilSharedSleepSendMs()
    {
        if (!sharedSleepWaitStartMs)
            return msUntilNextSend();
        return telemetrySleepEntry(true, Throttle::remainingMs(sharedSleepWaitStartMs, sharedSleepNextSendMs));
    }
    /// Another module is still due to send and the shared wait has not run out
    bool peerStillDue()
    {
        if (sharedSleepWaitStartMs && Throttle::hasElapsed(sharedSleepWaitStartMs, TELEMETRY_SLEEP_MAX_WAIT_MS))
            return false;
        const uint8_t count = sleepRegistryCount();
        // cppcheck-suppress unsignedLessThanZero ; count is set at runtime by registerForSharedSleep()
        for (uint8_t i = 0; i < count; i++)
            if (sleepRegistry()[i] != this && sleepRegistry()[i]->untilSharedSleepSendMs() == 0)
                return true;
        return false;
    }
    uint32_t sharedSleepWaitStartMs = 0; // set while this module waits to sleep
    uint32_t sharedSleepNextSendMs = 0;  // its next send, counted from sharedSleepWaitStartMs
};
