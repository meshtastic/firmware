#pragma once

#include "ProtobufModule.h"
#include "concurrency/OSThread.h"
#include "mesh/generated/meshtastic/storeforward.pb.h"

#include "configuration.h"
#include <Arduino.h>
#include <functional>
#include <memory>
#include <unordered_map>

struct PacketHistoryStruct {
    uint32_t time;
    bool has_rx_time; // whether `time` was a trustworthy epoch when captured, not a getTime() boot-relative fallback
    uint32_t to;
    uint32_t from;
    uint32_t id;
    uint8_t channel;
    uint32_t reply_id;
    bool emoji;
    bool xeddsa_signed; // verification verdict from receipt time; see preparePayload()'s `local` case
    bool pki_encrypted; // decrypted with PKI at receipt; restored in the same `local` case
    uint8_t payload[meshtastic_Constants_DATA_PAYLOAD_LEN];
    pb_size_t payload_size;
    int32_t rx_rssi;
    bool has_rx_rssi; // whether rx_rssi was a genuine measurement (e.g. not MQTT-relayed) when captured
    float rx_snr;
    uint8_t hop_start;
    uint8_t hop_limit;
    bool via_mqtt;
    uint8_t transport_mechanism;
};

class StoreForwardModule : private concurrency::OSThread, public ProtobufModule<meshtastic_StoreAndForward>
{
    friend class StoreForwardModuleTestShim; // test/test_store_forward stands in for a replay in progress
    // packetHistory is allocated with ps_calloc / calloc, so it must be released with free(),
    // not delete[].
    struct CFreeDeleter {
        void operator()(PacketHistoryStruct *p) const noexcept { free(p); }
    };

    bool busy = 0;
    uint32_t busyTo = 0;
    uint8_t busyChannel = 0; // the only channel whose broadcasts go to busyTo; see replayChannelFor()
    char routerMessage[meshtastic_Constants_DATA_PAYLOAD_LEN] = {0};

    std::unique_ptr<PacketHistoryStruct[], CFreeDeleter> packetHistory;
    uint32_t packetHistoryTotalCount = 0;
    uint32_t last_time = 0;
    uint32_t requestCount = 0;

    uint32_t packetTimeMax = 5000; // Interval between sending history packets as a server.

    bool is_client = false;
    bool is_server = false;

    // Unordered_map stores the last request for each nodeNum (`to` field)
    std::unordered_map<NodeNum, uint32_t> lastRequest;

  public:
    StoreForwardModule();

    unsigned long lastHeartbeat = 0;
    uint32_t heartbeatInterval = 900;

    /**
     Update our local reference of when we last saw that node.
     @return 0 if we have never seen that node before otherwise return the last time we saw the node.
     */
    void historyAdd(const meshtastic_MeshPacket &mp);
    void statsSend(uint32_t to);
    /// replayChannelFor() values beyond a channel index: every channel (our own phone), or none.
    static constexpr uint8_t ANY_CHANNEL = 0xFF;
    static constexpr uint8_t NO_CHANNEL = 0xFE;
    /// The channel whose broadcasts a request may get back: the one it proved it holds the key for.
    static uint8_t replayChannelFor(const meshtastic_MeshPacket &request);
    static bool isReplayable(const PacketHistoryStruct &entry, NodeNum dest, uint8_t channel);

    void historySend(uint32_t secAgo, uint32_t to, uint8_t channel = ANY_CHANNEL);
    /// A channel slot's key or name changed: stop a replay limited to that slot, since its requester proved the old one.
    void forgetChannel(uint8_t channel);
    uint32_t getNumAvailablePackets(NodeNum dest, uint32_t last_time, uint8_t channel = ANY_CHANNEL);

    /**
     * Send our payload into the mesh
     */
    bool sendPayload(NodeNum dest = NODENUM_BROADCAST, uint32_t packetHistory_index = 0);
    meshtastic_MeshPacket *preparePayload(NodeNum dest, uint32_t packetHistory_index, bool local = false);
    void sendMessage(NodeNum dest, const meshtastic_StoreAndForward &payload);
    void sendMessage(NodeNum dest, meshtastic_StoreAndForward_RequestResponse rr);
    void sendErrorTextMessage(NodeNum dest, bool want_response);
    meshtastic_MeshPacket *getForPhone();
    // Returns true if we are configured as server AND we could allocate PSRAM.
    bool isServer() { return is_server; }

    /*
      -Override the wantPacket method.
    */
    virtual bool wantPacket(const meshtastic_MeshPacket *p) override
    {
        switch (p->decoded.portnum) {
        case meshtastic_PortNum_TEXT_MESSAGE_APP:
        case meshtastic_PortNum_STORE_FORWARD_APP:
            return true;
        default:
            return false;
        }
    }

  private:
    void populatePSRAM();

    // S&F Defaults
    uint32_t historyReturnMax = 25;     // Return maximum of 25 records by default.
    uint32_t historyReturnWindow = 240; // Return history of last 4 hours by default.
    uint32_t records = 0;               // Calculated
    bool heartbeat = false;             // No heartbeat.

    // stats
    uint32_t requests = 0;         // Number of times any client sent a request to the S&F.
    uint32_t requests_history = 0; // Number of times the history was requested.

    uint32_t retry_delay = 0; // If server is busy, retry after this delay (in ms).

  protected:
    virtual int32_t runOnce() override;

    /** Called to handle a particular incoming message

    @return ProcessMessage::STOP if you've guaranteed you've handled this message and no other handlers should be considered for
    it
    */
    virtual ProcessMessage handleReceived(const meshtastic_MeshPacket &mp) override;
    virtual bool handleReceivedProtobuf(const meshtastic_MeshPacket &mp, meshtastic_StoreAndForward *p);
};

extern StoreForwardModule *storeForwardModule;
