#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_AIR_QUALITY_SENSOR

#pragma once
#include "ScheduledTelemetryModule.h"
#include <map>
#include <memory>

#ifndef AIR_QUALITY_TELEMETRY_MODULE_ENABLE
#define AIR_QUALITY_TELEMETRY_MODULE_ENABLE 0
#endif

// Readings retained between offloads, ~216 bytes each. Floor is one LoRa frame's worth (~6 fit
// Data.payload); PSRAM boards go past that for free, the ring is heap-allocated.
#ifndef AIR_QUALITY_TELEMETRY_HISTORY_SIZE
#if MESHTASTIC_MEM_CLASS >= MEM_CLASS_LARGE
#define AIR_QUALITY_TELEMETRY_HISTORY_SIZE 64
#elif MESHTASTIC_MEM_CLASS >= MEM_CLASS_MEDIUM
#define AIR_QUALITY_TELEMETRY_HISTORY_SIZE 16
#else
#define AIR_QUALITY_TELEMETRY_HISTORY_SIZE 8
#endif
#endif

// SENSOR role persists readings to AIR_QUALITY_TELEMETRY_HISTORY_PATH (default /prefs/aq_history.bin, see
// FileTelemetryStore.h for the filesystem choice); other roles and a file that cannot be opened use RAM.
#ifndef AIR_QUALITY_TELEMETRY_HISTORY_FS
#define AIR_QUALITY_TELEMETRY_HISTORY_FS FSCom
#endif

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "NodeDB.h"
#include "ProtobufModule.h"
#include "TelemetryScheduler.h"
#include "TelemetryStore.h"
#include "detect/ScanI2C.h"
#include "detect/ScanI2CConsumer.h"
#include <OLEDDisplay.h>
#include <OLEDDisplayUi.h>

class AirQualityTelemetryModule : private concurrency::OSThread,
                                  public ScanI2CConsumer,
                                  public ScheduledTelemetryModule<AirQualityTelemetryModule, meshtastic_AirQualityMetrics>,
                                  public ProtobufModule<meshtastic_Telemetry>
{
    CallbackObserver<AirQualityTelemetryModule, const meshtastic::Status *> nodeStatusObserver =
        CallbackObserver<AirQualityTelemetryModule, const meshtastic::Status *>(this,
                                                                                &AirQualityTelemetryModule::handleStatusUpdate);

  public:
    AirQualityTelemetryModule()
        : concurrency::OSThread("AirQualityTelemetry"), ScanI2CConsumer(),
          ProtobufModule("AirQualityTelemetry", meshtastic_PortNum_TELEMETRY_APP, &meshtastic_Telemetry_msg)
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

    /// The mesh publishes what the read cadence stored, on its own interval

  protected:
    /** Called to handle a particular incoming message
    @return true if you've guaranteed you've handled this message and no other handlers should be considered for it
    */
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Telemetry *p) override;
    virtual int32_t runOnce() override;
    /** Called to get current Air Quality data
    @return true if it contains valid data
    */
    bool getAirQualityTelemetry(meshtastic_Telemetry *m);
    virtual meshtastic_MeshPacket *allocReply() override;
    /// Phone: the newest read. Mesh: the newest stored reading, unless the mesh already had it.

    virtual AdminMessageHandleResult handleAdminMessageForModule(const meshtastic_MeshPacket &mp,
                                                                 meshtastic_AdminMessage *request,
                                                                 meshtastic_AdminMessage *response) override;
    void i2cScanFinished(ScanI2C *i2cScanner);

  private:
    /// Stop for good, and stop counting in the shared deep sleep
    int32_t disableTelemetry()
    {
        measuring = false;
        unregisterForSharedSleep();
        return disable();
    }
    /// Read every sensor once; store it when on the read cadence, hand it to a connected phone
    /// SENSOR role: the readings the mesh has not had yet, as one TelemetryRecordHistory
    friend class ScheduledTelemetryModule<AirQualityTelemetryModule, meshtastic_AirQualityMetrics>;
    static constexpr const char *TAG = "AQ";
    static constexpr uint16_t TX_HISTORY_KEY = 0x8004;
    static constexpr TelemetrySleepSlot SLEEP_SLOT = TELEMETRY_SLEEP_SLOT_AIR_QUALITY;
    static constexpr bool BATCHES = true;
    uint32_t meshIntervalSecs() const { return moduleConfig.telemetry.air_quality_interval; }
    uint32_t readIntervalSecs() const { return moduleConfig.telemetry.air_quality_telemetry_read_interval; }
#ifdef USERPREFS_CONFIG_AQ_TELEM_PHONE_INTERVAL
    uint32_t phoneIntervalSecs() const { return USERPREFS_CONFIG_AQ_TELEM_PHONE_INTERVAL; }
#else
    uint32_t phoneIntervalSecs() const { return 0; }
#endif
    bool measurementEnabled() const { return moduleConfig.telemetry.air_quality_enabled || AIR_QUALITY_TELEMETRY_MODULE_ENABLE; }
    uint16_t historySlots() const { return AIR_QUALITY_TELEMETRY_HISTORY_SIZE; }
    TelemetryStore<meshtastic_AirQualityMetrics> *makePersistentStore();
    std::forward_list<TelemetrySensor *> &sensorList();
    static meshtastic_AirQualityMetrics metricsOf(const meshtastic_Telemetry &m) { return m.variant.air_quality_metrics; }
    bool readSensors(meshtastic_Telemetry *m) { return getAirQualityTelemetry(m); }
    void onNewLatest(const meshtastic_Telemetry &m, bool) { rememberForScreen(m); }
    void logTelemetry(const meshtastic_Telemetry &m);
    void rememberForScreen(const meshtastic_Telemetry &m);
    /// Power-saving SENSOR: tell a connected client the node is about to sleep
    /// The configured cadence, then with the read interval autofit to the mesh packet
    /// Recompute fitReadMs from the newest stored readings
    meshtastic_MeshPacket *lastMeasurementPacket;

    // Readings on the read cadence; the mesh publishes these rather than reading again. Never null
    // once openHistory() has run.

    // Map for supported sensors to re-scan
    std::map<uint8_t, ScanI2C::DeviceType> supportedSensors;
};

#endif
