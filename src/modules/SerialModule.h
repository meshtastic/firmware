#pragma once

#include "MeshModule.h"
#include "Router.h"
#include "SinglePortModule.h"
#include "concurrency/OSThread.h"
#include "configuration.h"
#include <Arduino.h>
#include <functional>
#ifdef ARCH_PORTDUINO
#include "mesh/StreamFrameWriter.h"
#endif

// Is this serial config one we will accept? Outside the architecture guard below because it touches
// no serial hardware, and AdminModule must run it on every platform - including those where
// SerialModule itself does not exist. Logs and notifies the client on rejection.
bool serialConfigIsValid(const meshtastic_ModuleConfig_SerialConfig &config);

// Compact a TEXTMSG payload in place to what is worth putting on the mesh, returning the length to
// send, 0 meaning "send nothing" - so a bare ENTER or line noise on a floating RX pin sends no
// message. Outside the architecture guard for the same reason as above: no serial hardware, so it
// can be tested natively.
size_t sanitizeTextMessagePayload(char *buf, size_t size);

#if ((defined(ARCH_ESP32) || defined(ARCH_NRF52) || defined(ARCH_RP2040) || defined(ARCH_STM32WL)) &&                            \
     !defined(CONFIG_IDF_TARGET_ESP32S2) && !defined(CONFIG_IDF_TARGET_ESP32C3)) ||                                              \
    (defined(ARCH_PORTDUINO) && !defined(_WIN32) && !MESHTASTIC_EXCLUDE_SERIAL)
#define HAS_SERIAL_MODULE 1
#endif

#if HAS_SERIAL_MODULE

class SerialModule : public StreamAPI, private concurrency::OSThread
{
    bool firstTime = 1;
    unsigned long lastNmeaTime = millis();
    char outbuf[90] = "";

  public:
    SerialModule();

  protected:
    virtual int32_t runOnce() override;

    /// Check the current underlying physical link to see if the client is currently connected
    virtual bool checkIsConnected() override;

#ifdef ARCH_PORTDUINO
    // The host port never blocks, so a PROTO frame the far end has not drained is kept and finished
    // before PhoneAPI advances.
    virtual bool finishPendingFrame() override;
    virtual bool hasRetainedFrame() override;
    virtual bool canEncodeLogRecord() override;
    virtual bool writeFrame(uint8_t *buf, size_t len, bool bestEffort) override;
#endif

  private:
    uint32_t getBaudRate();
    void sendTelemetry(meshtastic_Telemetry m);
    void processWXSerial();
#ifdef ARCH_PORTDUINO
    uint32_t lastHostRxMs = 0;
    StreamFrameWriter frameWriter;
    void readHostSerial();
#endif
};

extern SerialModule *serialModule;

/*
 * Radio interface for SerialModule
 *
 */
class SerialModuleRadio : public SinglePortModule
{
    uint32_t lastRxID = 0;
    char outbuf[90] = "";

  public:
    SerialModuleRadio();

    /**
     * Send our payload into the mesh
     */
    void sendPayload(NodeNum dest = NODENUM_BROADCAST, bool wantReplies = false);

  protected:
    /** Called to handle a particular incoming message

    @return ProcessMessage::STOP if you've guaranteed you've handled this message and no other handlers should be considered for
    it
    */
    virtual ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override;
};

extern SerialModuleRadio *serialModuleRadio;

#endif
