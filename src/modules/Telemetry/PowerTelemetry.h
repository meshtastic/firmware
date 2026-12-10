#pragma once

#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "ScheduledTelemetryModule.h"

#ifndef POWER_TELEMETRY_HISTORY_SIZE
#if MESHTASTIC_MEM_CLASS >= MEM_CLASS_LARGE
#define POWER_TELEMETRY_HISTORY_SIZE 64
#elif MESHTASTIC_MEM_CLASS >= MEM_CLASS_MEDIUM
#define POWER_TELEMETRY_HISTORY_SIZE 16
#else
#define POWER_TELEMETRY_HISTORY_SIZE 8
#endif
#endif

// SENSOR role persists readings to POWER_TELEMETRY_HISTORY_PATH (default /prefs/power_history.bin), else RAM
#ifndef POWER_TELEMETRY_HISTORY_FS
#define POWER_TELEMETRY_HISTORY_FS FSCom
#endif
#include "NodeDB.h"
#include "ProtobufModule.h"
#include <OLEDDisplay.h>
#include <OLEDDisplayUi.h>

class PowerTelemetryModule : private concurrency::OSThread,
                             public ScheduledTelemetryModule<PowerTelemetryModule, meshtastic_PowerMetrics>,
                             public ProtobufModule<meshtastic_Telemetry>
{
    CallbackObserver<PowerTelemetryModule, const meshtastic::Status *> nodeStatusObserver =
        CallbackObserver<PowerTelemetryModule, const meshtastic::Status *>(this, &PowerTelemetryModule::handleStatusUpdate);

  public:
    PowerTelemetryModule()
        : concurrency::OSThread("PowerTelemetry"),
          ProtobufModule("PowerTelemetry", meshtastic_PortNum_TELEMETRY_APP, &meshtastic_Telemetry_msg)
    {
        lastMeasurementPacket = nullptr;
        nodeStatusObserver.observe(&nodeStatus->onNewStatus);
        setIntervalFromNow(10 * 1000);
        openHistory(); // safe here: fsInit() and setupSDCard() both run before setupModules()
        if (history)
            seedLatestFromHistory(); // a request can arrive before the first runOnce()
        registerForSharedSleep();
    }
    virtual bool wantUIFrame() override;
#if !HAS_SCREEN
    void drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y);
#else
    virtual void drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y) override;
#endif

  protected:
    /** Called to handle a particular incoming message
    @return true if you've guaranteed you've handled this message and no other handlers should be considered for it
    */
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Telemetry *p) override;
    virtual int32_t runOnce() override;
    /** Called to get current Power telemetry data
    @return true if it contains valid data
    */
    bool getPowerTelemetry(meshtastic_Telemetry *m);
    virtual meshtastic_MeshPacket *allocReply() override;

  private:
    friend class ScheduledTelemetryModule<PowerTelemetryModule, meshtastic_PowerMetrics>;
    static constexpr const char *TAG = "Power";
    static constexpr uint16_t TX_HISTORY_KEY = 0x8005;
    static constexpr TelemetrySleepSlot SLEEP_SLOT = TELEMETRY_SLEEP_SLOT_POWER;
    static constexpr bool BATCHES = true;
    uint32_t meshIntervalSecs() const { return moduleConfig.telemetry.power_update_interval; }
    uint32_t readIntervalSecs() const { return moduleConfig.telemetry.power_telemetry_read_interval; }
    uint32_t phoneIntervalSecs() const { return 0; }
    bool measurementEnabled() const { return moduleConfig.telemetry.power_measurement_enabled; }
    uint16_t historySlots() const { return POWER_TELEMETRY_HISTORY_SIZE; }
    TelemetryStore<meshtastic_PowerMetrics> *makePersistentStore();
    std::forward_list<TelemetrySensor *> &sensorList();
    static meshtastic_PowerMetrics metricsOf(const meshtastic_Telemetry &m) { return m.variant.power_metrics; }
    bool readSensors(meshtastic_Telemetry *m) { return getPowerTelemetry(m); }
    void onNewLatest(const meshtastic_Telemetry &m, bool);
    void logTelemetry(const meshtastic_Telemetry &m);
    int32_t disableTelemetry()
    {
        measuring = false;
        unregisterForSharedSleep();
        return disable();
    }

    meshtastic_MeshPacket *lastMeasurementPacket;
};

#endif