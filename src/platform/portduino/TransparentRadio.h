#pragma once

#include "TransparentLink.h"

#if HAS_TRANSPARENT_RADIO

#include "MeshPacketQueue.h"
#include "PhoneAPI.h"
#include "RadioInterface.h"
#include "RadioPathService.h"
#include "concurrency/OSThread.h"
#include "meshtastic/admin.pb.h"
#include "meshtastic/telemetry.pb.h"

/** meshtasticd's radio for Lora.Module "transparent": another node's LoRa chip, reached over its client API while
 *  that node runs LoRaConfig.transparent_mode. Routing, encryption and airtime accounting stay here; the device's
 *  own utilisation figures, polled from it, take precedence while fresh. */
class TransparentRadio : public RadioInterface, protected concurrency::OSThread
{
  public:
    enum class State : uint8_t {
        Disconnected,     // waiting to (re)open the link
        Configuring,      // asked for the device's config dump
        WaitingForRegion, // this node has no LoRa region yet, so there is nothing to push
        Pushing,          // sent our LoRaConfig, waiting to read it back
        Refused,          // the device kept other settings or is locked; retried later or on our next config change
        Ready,            // device confirmed transparent_mode with our settings
        Unsupported,      // device firmware predates transparent_mode; stays here until restart
    };

    explicit TransparentRadio(std::unique_ptr<TransparentLink> link);
    ~TransparentRadio() override;

    bool init() override;
    bool reconfigure() override;
    ErrorCode send(meshtastic_MeshPacket *p) override;
    bool cancelSending(NodeNum from, PacketId id) override;
    bool cancelSendingTo(NodeNum from, PacketId id, NodeNum to) override;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    bool cancelSendingOnPath(NodeNum from, PacketId id, const PathRef &path) override;
    bool cancelSendingToOnPath(NodeNum from, PacketId id, NodeNum to, const PathRef &path) override;
#endif
    bool findInTxQueue(NodeNum from, PacketId id) override;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    bool findInTxQueueOnPath(NodeNum from, PacketId id, const PathRef &path) override;
#endif
    bool removePendingTXPacket(NodeNum from, PacketId id, uint32_t hop_limit_lt) override;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
    bool removePendingTXPacketOnPath(NodeNum from, PacketId id, uint32_t hop_limit_lt, const PathRef &path) override;
#endif
    void clampToLateRebroadcastWindow(NodeNum from, PacketId id) override;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    void clampToLateRebroadcastWindowOnPath(NodeNum from, PacketId id, const PathRef &path) override;
    void dropPathWork() override;
    void resumePathWork() override;
    /// The device names the path a frame came in on, so our "detector" is the path number.
    PathRef appliedPathForDetector(uint8_t detector) const override { return radioPathService.refFor(detector); }

    /// Several radio paths on the device (TransparentRequest). Off keeps to the one path in the LoRa config.
    enum class Paths : uint8_t {
        Off,         // one path is all we need, or the device has not been asked yet
        Asked,       // sent our paths; frames wait here for the answer
        Placed,      // the device has them: frames name their path, and each gets a result
        Unsupported, // no answer, or refused: one path until the next handshake
    };
    Paths getPathsState() const { return paths; }
#endif
    meshtastic_QueueStatus getQueueStatus() override;
    bool canSleep(bool deepSleep = false) override { return txQueue.empty(); }
    /// The chip is on the device, which checks it when we push LORA_24 and keeps its own region if it can't.
    bool wideLora() override { return true; }

    using RadioInterface::getPacketTime;
    uint32_t getPacketTime(uint32_t totalPacketLen, bool received = false) override;

    State getState() const { return state; }

    uint32_t rxGood = 0, txGood = 0, txDrop = 0;

  protected:
    int32_t runOnce() override;

  private:
    static constexpr uint32_t POLL_INTERVAL_MS = 10;
    static constexpr uint32_t RECONNECT_MIN_MS = 5000;
    static constexpr uint32_t RECONNECT_MAX_MS = 60000; // opening a TCP link blocks the main loop, so back off
    static constexpr uint32_t HANDSHAKE_TIMEOUT_MS = 15000;
    static constexpr uint32_t REFUSED_RETRY_MS = 5 * 60 * 1000;      // each push rewrites the device's flash
    static constexpr uint32_t HEARTBEAT_INTERVAL_MS = 5 * 60 * 1000; // the device drops an API client silent for 15 minutes
    static constexpr uint32_t PARTIAL_FRAME_TIMEOUT_MS = 200;        // the longest frame takes 45 ms at 115200 baud
    static constexpr uint32_t REVALIDATE_INTERVAL_MS = 60 * 1000;    // finds a device that reset without saying so
    static constexpr size_t FRAME_HEADER_LEN = 4;
    static constexpr uint32_t BOOT_TEXT_BYTES = 64;      // plain text on a Ready link: the device rebooted
    static constexpr uint32_t BOOT_TEXT_QUIET_MS = 2000; // let a `rebooted` frame that follows the text win
    // The device's own airtime figures see what ours cannot: failed receptions and frames it refused.
    static constexpr uint32_t STATS_POLL_INTERVAL_MS = 60 * 1000;

    void setState(State next);
    void startHandshake();
    void beginHandshake();
    void askForConfig();
    void revalidate();
    void linkLost();
    bool pumpRx();
    void parseByte(uint8_t c);
    void handleFromRadio();
    void handleAdminReply(const meshtastic_MeshPacket &p);
    void handleDeviceTelemetry(const meshtastic_MeshPacket &p);
    bool requestDeviceStats();
    void notifyRefusal(const char *difference);
    void pushConfig();
    meshtastic_Config_LoRaConfig desiredLoraConfig() const;
    bool sendAdmin(const meshtastic_AdminMessage &msg, bool wantResponse, PacketId *idOut = nullptr);
    bool sendToDevice(meshtastic_PortNum port, const pb_msgdesc_t *fields, const void *msg, bool wantResponse,
                      PacketId *idOut = nullptr);
    bool sendHeartbeat();
    bool writeToRadio();
    bool forward(const meshtastic_MeshPacket *p);
    void deliverReceived(const meshtastic_MeshPacket &p, uint8_t pathId = RADIO_PATH_INVALID_ID, uint32_t airtimeMs = 0);
    void releaseFrame(meshtastic_MeshPacket *p);
    void scheduleTx();
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    bool scheduledFrontCurrent() const;
    void servicePaths();
    void askForPaths();
    void giveUpPaths(const char *why);
    void handlePlacement(const meshtastic_TransparentPlacement &placement);
    void handleTransmitResult(const meshtastic_TransparentTransmitResult &result);
    bool transmitOnPath(const meshtastic_MeshPacket *p, const PathRef &path);
    void finishInFlight(bool onAir, uint32_t airtimeMs);
    bool cancelInFlight(NodeNum from, PacketId id, NodeNum to, const PathRef *path);
    bool isInFlight(NodeNum from, PacketId id, const PathRef *path) const;
#endif
    static void fillFrame(meshtastic_MeshPacket &out, const meshtastic_MeshPacket &p);
    void serviceTxQueue();

    std::unique_ptr<TransparentLink> link;
    State state = State::Disconnected;

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    MeshPacketQueue txQueue{MAX_TX_QUEUE};
    bool scheduledValid = false;
    meshtastic_MeshPacket scheduledSnapshot = meshtastic_MeshPacket_init_zero; // queue front txDueMs was computed for
#else
    MeshPacketQueue txQueue = MeshPacketQueue(MAX_TX_QUEUE);
    const meshtastic_MeshPacket *scheduledPacket = nullptr; // the queue front txDueMs was computed for
#endif
    uint32_t txDueMs = 0;
    uint32_t txBusyUntilMs = 0; // end of the last forwarded frame's airtime
    bool txBusySet = false;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    volatile bool pathPaused = false;

    static constexpr uint32_t PATHS_ANSWER_TIMEOUT_MS = 5000; // the device waits up to 3 s for a frame on the air
    static constexpr uint8_t PATHS_ASK_TRIES = 2;
    static constexpr uint32_t TX_RESULT_TIMEOUT_MS = 65 * 1000; // the device gives a frame 60 s to find a clear channel
    Paths paths = Paths::Off;
    uint32_t pathsAskedMs = 0;
    uint8_t pathsAsks = 0;                // times this table has been sent
    uint32_t pathsTable = 0;              // radioPathService.generation() of the table last sent
    uint32_t pathsGeneration = 0;         // the number we gave it on the link
    uint8_t pathsSent = 0;                // rows in it
    uint8_t pathsLimit = MAX_RADIO_PATHS; // most rows the device takes
    uint8_t pathsRefused = 0;             // rows the device called invalid
    uint8_t pathsUsable = 0;              // rows it can send on
    bool sidebandsPending = false;        // the device turned out to hear several SFs: add automatic sidebands

    // The one frame handed to the device that has no result yet
    struct {
        uint32_t token = 0; // 0: none
        uint32_t sinceMs = 0;
        uint32_t airtimeMs = 0;
        NodeNum from = 0;
        NodeNum to = 0;
        PacketId id = 0;
        PathRef path;
    } inFlight;
#endif

    bool openAttempted = false;
    bool openFailureLogged = false;
    uint32_t lastOpenAttemptMs = 0;
    uint32_t reconnectIntervalMs = RECONNECT_MIN_MS;
    uint32_t stateSinceMs = 0;
    uint32_t lastWriteMs = 0;
    uint32_t lastStatsPollMs = 0; // also set on reaching Ready, so the first poll waits one interval

    NodeNum deviceNodeNum = 0;
    uint32_t deviceRebootCount = 0; // MyNodeInfo.reboot_count at the handshake
    bool revalidating = false;      // a config check is out, still Ready
    bool deviceFirmwareTooOld = false;
    bool deviceLocked = false;
    bool haveDeviceLora = false;
    meshtastic_Config_LoRaConfig deviceLora = meshtastic_Config_LoRaConfig_init_zero;
    meshtastic_Config_LoRaConfig pushedLora = meshtastic_Config_LoRaConfig_init_zero;
    PacketId verifyRequestId = 0;
    bool refusalNotified = false; // one client notification per config change, not one per timed retry
    int32_t deviceQueueFree = -1; // unknown until the device reports a QueueStatus

    uint8_t rxBuf[FRAME_HEADER_LEN + MAX_TO_FROM_RADIO_SIZE] = {};
    size_t rxPtr = 0;
    uint32_t bootTextBytes = 0; // bytes outside any frame since the last decoded one, while Ready
    uint32_t bootTextAtMs = 0;  // when the last of them arrived
    uint32_t lastRxMs = 0;      // when the last byte was read
    uint8_t txFrame[FRAME_HEADER_LEN + MAX_TO_FROM_RADIO_SIZE] = {};
    meshtastic_FromRadio fromRadio = meshtastic_FromRadio_init_zero;
    meshtastic_ToRadio toRadio = meshtastic_ToRadio_init_zero;
};

#endif
