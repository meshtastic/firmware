#include "configuration.h"

#if !MESHTASTIC_EXCLUDE_ENVIRONMENTAL_SENSOR

#pragma once

#include "BaseTelemetryModule.h"
#include "TelemetryScreen.h"

#ifndef ENVIRONMENTAL_TELEMETRY_MODULE_ENABLE
#define ENVIRONMENTAL_TELEMETRY_MODULE_ENABLE 0
#endif

#include "../mesh/generated/meshtastic/telemetry.pb.h"
#include "NodeDB.h"
#include "ProtobufModule.h"
#include "detect/ScanI2CConsumer.h"
#include <OLEDDisplay.h>
#include <OLEDDisplayUi.h>

class EnvironmentTelemetryModule;
extern EnvironmentTelemetryModule *environmentTelemetryModule;

class EnvironmentTelemetryModule : private concurrency::OSThread,
                                   public ScanI2CConsumer,
                                   public BaseTelemetryModule,
                                   public ProtobufModule<meshtastic_Telemetry>
{
    CallbackObserver<EnvironmentTelemetryModule, const meshtastic::Status *> nodeStatusObserver =
        CallbackObserver<EnvironmentTelemetryModule, const meshtastic::Status *>(this,
                                                                                 &EnvironmentTelemetryModule::handleStatusUpdate);

  public:
    using DisplaySource = telemetryscreen::Source;
    // The reading drawn large on the screen; Auto picks the temperature
    enum class DisplayMetric : uint8_t {
        Auto = 0,
        Temperature,
        Humidity,
        Pressure,
        IAQ,
        Voltage,
        Current,
        Light,
        WhiteLight,
        Weight,
        Level,
        Radiation
    };

    EnvironmentTelemetryModule()
        : concurrency::OSThread("EnvironmentTelemetry"), ScanI2CConsumer(),
          ProtobufModule("EnvironmentTelemetry", meshtastic_PortNum_TELEMETRY_APP, &meshtastic_Telemetry_msg)
    {
        environmentTelemetryModule = this;
        (void)getDisplaySource();
        nodeStatusObserver.observe(&nodeStatus->onNewStatus);
        setIntervalFromNow(10 * 1000);
    }
    virtual bool wantUIFrame() override;
    static DisplaySource getDisplaySource();
    static void setDisplaySource(DisplaySource source);
    static DisplayMetric getDisplayMetric();
    static void setDisplayMetric(DisplayMetric metric);
    // Metrics present in the reading the frame shows now, in list order
    std::vector<telemetryscreen::Row> availableReadings() const;
    bool ownsFrame(const MeshModule *module) const { return module == this; }
#if !HAS_SCREEN
    void drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y);
#else
    virtual void drawFrame(OLEDDisplay *display, OLEDDisplayUiState *state, int16_t x, int16_t y) override;
#endif

    /** Bypass the normal broadcast throttle once, for a sensor with a noteworthy event to
     * report sooner than the next scheduled send (airtime limits still apply). */
    void requestImmediateSend()
    {
        immediateSendRequested = true;
        immediateSendRequestedAtMs = millis();
    }

  protected:
    /** Called to handle a particular incoming message
    @return true if you've guaranteed you've handled this message and no other handlers should be considered for it
    */
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_Telemetry *p) override;
    virtual int32_t runOnce() override;
    uint32_t msUntilNextSend() override;
    /** Called to get current Environment telemetry data
    @return true if it contains valid data
    */
    bool getEnvironmentTelemetry(meshtastic_Telemetry *m);
    virtual meshtastic_MeshPacket *allocReply() override;
    /**
     * Send our Telemetry into the mesh
     */
    bool sendTelemetry(NodeNum dest = NODENUM_BROADCAST, bool wantReplies = false);

    virtual AdminMessageHandleResult handleAdminMessageForModule(const meshtastic_MeshPacket &mp,
                                                                 meshtastic_AdminMessage *request,
                                                                 meshtastic_AdminMessage *response) override;

    void i2cScanFinished(ScanI2C *i2cScanner);

  private:
    // Live local values for the "this node" source, read at most once a second
    void refreshDisplayedMeasurement();
    void alertOnLocalIaq(const meshtastic_EnvironmentMetrics &m);

#if HAS_SCREEN
    telemetryscreen::Pages displayPages;
#endif
    bool firstTime = 1;
    // IAQ banner state. Members rather than a function-local static so the cooldown is
    // reachable from a test and the band can gate escalation.
    uint32_t lastAlertMs = 0;
    uint8_t lastAlertBand = 0;
    static constexpr uint32_t IAQ_ALERT_COOLDOWN_MS = 60 * 1000;
    bool immediateSendRequested = false;
    uint32_t immediateSendRequestedAtMs = 0;
    telemetryscreen::Readings readings;
    uint32_t lastLocalDisplayRefreshMs = 0;
    uint32_t sendToPhoneIntervalMs = SECONDS_IN_MINUTE * 1000; // Send to phone every minute
    uint32_t lastSentToPhone = 0;
};

#endif
