#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR && !MESHTASTIC_EXCLUDE_HEALTH_TELEMETRY && !defined(ARCH_PORTDUINO)

#pragma once
#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "ScheduledTelemetryModule.h"

#ifndef HEALTH_TELEMETRY_HISTORY_SIZE
#if MESHTASTIC_MEM_CLASS >= MEM_CLASS_LARGE
#define HEALTH_TELEMETRY_HISTORY_SIZE 64
#elif MESHTASTIC_MEM_CLASS >= MEM_CLASS_MEDIUM
#define HEALTH_TELEMETRY_HISTORY_SIZE 16
#else
#define HEALTH_TELEMETRY_HISTORY_SIZE 8
#endif
#endif

// SENSOR role persists readings to HEALTH_TELEMETRY_HISTORY_PATH (default /prefs/health_history.bin), else RAM
#ifndef HEALTH_TELEMETRY_HISTORY_FS
#define HEALTH_TELEMETRY_HISTORY_FS FSCom
#endif
#include "NodeDB.h"
#include "ProtobufModule.h"
#include <OLEDDisplay.h>
#include <OLEDDisplayUi.h>

class HealthTelemetryModule : private concurrency::OSThread,
                              public ScheduledTelemetryModule<HealthTelemetryModule, meshtastic_HealthMetrics>,
                              public ProtobufModule<meshtastic_Telemetry>
{
    CallbackObserver<HealthTelemetryModule, const meshtastic::Status *> nodeStatusObserver =
        CallbackObserver<HealthTelemetryModule, const meshtastic::Status *>(this, &HealthTelemetryModule::handleStatusUpdate);

  public:
    HealthTelemetryModule()
        : concurrency::OSThread("HealthTelemetry"),
          ProtobufModule("HealthTelemetry", meshtastic_PortNum_TELEMETRY_APP, &meshtastic_Telemetry_msg)
    {
        lastMeasurementPacket = nullptr;
        nodeStatusObserver.observe(&nodeStatus->onNewStatus);
        setIntervalFromNow(10 * 1000);
        openHistory();
        if (history)
            seedLatestFromHistory(); // a request can arrive before the first runOnce()
        registerForSharedSleep();
    }

#if !HAS_SCREEN
    void drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y);
#else
    virtual void drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y) override;
#endif

    virtual bool wantUIFrame() override;

  protected:
    /** Called to handle a particular incoming message
    @return true if you've guaranteed you've handled this message and no other handlers should be considered for it
    */
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Telemetry *p) override;
    virtual int32_t runOnce() override;
    /** Called to get current Health telemetry data
    @return true if it contains valid data
    */
    bool getHealthTelemetry(meshtastic_Telemetry *m);
    virtual meshtastic_MeshPacket *allocReply() override;

    meshtastic_MeshPacket *lastMeasurementPacket; // protected for test probes

  private:
    friend class ScheduledTelemetryModule<HealthTelemetryModule, meshtastic_HealthMetrics>;
    static constexpr const char *TAG = "Health";
    static constexpr uint16_t TX_HISTORY_KEY = 0x8003;
    static constexpr TelemetrySleepSlot SLEEP_SLOT = TELEMETRY_SLEEP_SLOT_HEALTH;
    uint32_t meshIntervalSecs() const { return moduleConfig.telemetry.health_update_interval; }
    uint32_t readIntervalSecs() const { return moduleConfig.telemetry.health_telemetry_read_interval; }
    uint32_t phoneIntervalSecs() const { return 0; }
    bool measurementEnabled() const { return moduleConfig.telemetry.health_measurement_enabled; }
    uint16_t historySlots() const { return HEALTH_TELEMETRY_HISTORY_SIZE; }
    TelemetryStore<meshtastic_HealthMetrics> *makePersistentStore();
    std::forward_list<TelemetrySensor *> &sensorList();
    static meshtastic_HealthMetrics metricsOf(const meshtastic_Telemetry &m) { return m.variant.health_metrics; }
    bool readSensors(meshtastic_Telemetry *m) { return getHealthTelemetry(m); }
    void onNewLatest(const meshtastic_Telemetry &m, bool);
    void logTelemetry(const meshtastic_Telemetry &m);
    int32_t disableTelemetry()
    {
        measuring = false;
        unregisterForSharedSleep();
        return disable();
    }

};

#endif