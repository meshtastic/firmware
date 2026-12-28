#pragma once
#if !MESHTASTIC_EXCLUDE_STATUS
#include "MeshService.h"
#include "Observer.h"
#include "SinglePortModule.h"
#include "configuration.h"
#include <atomic>

class StatusMessageModule : public SinglePortModule, private concurrency::OSThread
{
  public:
    friend class StatusMessageModuleTestShim; // test/test_status_message drives the thread

    /** Constructor
     * name is for debugging output
     */
    StatusMessageModule()
        : SinglePortModule("statusMessage", meshtastic_PortNum_NODE_STATUS_APP), concurrency::OSThread("StatusMessage")
    {
        if (moduleConfig.has_statusmessage && moduleConfig.statusmessage.node_status[0] != '\0') {
            this->setInterval(2 * 60 * 1000);
        } else {
            this->setInterval(kBroadcastIntervalMs);
        }
        // TODO: If we have a string, set the initial delay (15 minutes maybe)
        configChangedObserver.observe(&service->configChanged);
    }

    virtual int32_t runOnce() override;

    /** Broadcast the current status soon, cc'd to the phone, after it was changed (e.g. by remote admin).
     * A cleared status is broadcast once too, so other nodes drop the old one. Safe to call from any task. */
    void reschedule();

    static constexpr int32_t kBroadcastIntervalMs = 1000 * 12 * 60 * 60;
    // Retry when airtime is short (the TX air-util budget is a rolling hour) or the send of a change was refused
    static constexpr int32_t kSendRetryMs = 5 * 60 * 1000;

  private:
    // Returns ERRNO_OK if the broadcast was handed to the mesh, else why it was refused
    ErrorCode sendStatus(const meshtastic_StatusMessage &ourStatus);

    // Polled by the main loop, which alone writes the timer: run() would overwrite a deadline set from the BLE task
    virtual long tillRun(unsigned long time) override;

    // The radio settings changed, maybe turning TX on. Runs on the BLE task on nRF52
    int onConfigChanged(void *)
    {
        if (broadcastPending)
            reschedule();
        return 0;
    }
    CallbackObserver<StatusMessageModule, void *> configChangedObserver =
        CallbackObserver<StatusMessageModule, void *>(this, &StatusMessageModule::onConfigChanged);

    std::atomic<bool> statusChanged{false};    // set by reschedule(), from the BLE task on nRF52
    std::atomic<bool> broadcastPending{false}; // a change still to be broadcast, or anything refused with TX off

  protected:
    /** Called to handle a particular incoming message. The cached most-recent
     * status for each node lives on NodeDB; use nodeDB->copyNodeStatus(num, ...).
     */
    virtual ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override;
};

extern StatusMessageModule *statusMessageModule;
#endif
