#pragma once
#if !MESHTASTIC_EXCLUDE_STATUS
#include "SinglePortModule.h"
#include "configuration.h"
#include <atomic>

class StatusMessageModule : public SinglePortModule, private concurrency::OSThread
{
  public:
    friend class StatusMessageModuleTestShim; // test/test_status_message reads the thread interval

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
    }

    virtual int32_t runOnce() override;

    /** Broadcast the current status soon, cc'd to the phone, after it was changed (e.g. by remote admin).
     * A cleared status is broadcast once too, so other nodes drop the old one. */
    void reschedule();

    static constexpr int32_t kBroadcastIntervalMs = 1000 * 12 * 60 * 60;
    // Retry for a change whose send was refused; the TX air-util budget is a rolling hour
    static constexpr int32_t kSendRetryMs = 5 * 60 * 1000;

  private:
    // Returns whether the broadcast was handed to the mesh
    bool sendStatus(bool hasStatus);

    std::atomic<bool> broadcastPending{false}; // set from the BLE task on nRF52

  protected:
    /** Called to handle a particular incoming message. The cached most-recent
     * status for each node lives on NodeDB; use nodeDB->copyNodeStatus(num, ...).
     */
    virtual ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override;
};

extern StatusMessageModule *statusMessageModule;
#endif
