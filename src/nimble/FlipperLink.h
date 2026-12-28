#pragma once

#include "configuration.h"

#if MESHTASTIC_ENABLE_FLIPPER_LINK && defined(ARCH_ESP32) && !MESHTASTIC_EXCLUDE_BLUETOOTH

#include "FlipperLinkBuffer.h"
#include "StreamAPI.h"
#include "concurrency/Lock.h"
#include "concurrency/OSThread.h"
#include "mesh/StreamFrameWriter.h"
#include <atomic>
#include <memory>

#include "host/ble_gap.h"
#include "host/ble_hs.h"

// Client link to a Flipper Zero running ZeroMesh. Its radio is peripheral-only, so the node dials out and
// speaks StreamAPI framing over GATT. No pairing on the Flipper side: neither authenticated nor encrypted.
// Clients share one toPhoneQueue and a packet goes to whoever reads it first: connect a phone or a Flipper, not both.

/// Arduino Stream over the pair of remote characteristics. Filled from the NimBLE task, read from the main task.
class FlipperLinkStream : public Stream
{
  public:
    void push(const uint8_t *data, size_t len);

    /// Set where outgoing bytes are written.
    void attach(uint16_t conn, uint16_t attr);
    void detach() { connHandle = BLE_HS_CONN_HANDLE_NONE; }
    void clear();

    int available() override;
    int read() override;
    int peek() override;
    size_t write(uint8_t c) override { return write(&c, 1); }
    /// Short when the BLE buffer pool is busy; the caller keeps the tail and retries.
    size_t write(const uint8_t *data, size_t size) override;
    void flush() override {}

  private:
    concurrency::Lock lock;
    FlipperLinkBuffer<2048> rx;
    std::atomic<uint16_t> connHandle{BLE_HS_CONN_HANDLE_NONE};
    std::atomic<uint16_t> attrHandle{0};
};

/// One client session. Built per connection, because StreamAPI's parser keeps a partial frame across a drop.
class FlipperLinkAPI : public StreamAPI
{
  public:
    explicit FlipperLinkAPI(FlipperLinkStream &s) : StreamAPI(&s), link(s) { api_type = TYPE_FLIPPER; }

    int32_t service();

  protected:
    bool checkIsConnected() override;
    /// Not a serial console: stay out of the SERIAL power state, which exists to turn Bluetooth off.
    void onConnectionChanged(bool connected) override {}

    bool writeFrame(uint8_t *buf, size_t len, bool bestEffort) override;
    bool finishPendingFrame() override;
    bool hasRetainedFrame() override;
    bool canEncodeLogRecord() override { return !hasRetainedFrame(); }

  private:
    FlipperLinkStream &link;
    StreamFrameWriter frameWriter;
};

/// Finds the Flipper, keeps the connection up and owns the session.
class FlipperLink : private concurrency::OSThread
{
  public:
    FlipperLink() : concurrency::OSThread("FlipperLink") {}

    /// Look for a Flipper and keep the link up. Call once the BLE stack is running.
    void setup();

    /// Drop the link. Call before the BLE stack is torn down.
    void shutdown();

    bool isConnected() const { return state == State::UP; }

  protected:
    int32_t runOnce() override;

  private:
    enum class State : uint8_t { STOPPED, IDLE, SCANNING, CONNECTING, DISCOVERING, UP };

    struct MallocDeleter {
        void operator()(FlipperLinkAPI *p) const;
    };

    /// Move between states only if nothing else (shutdown(), a disconnect) got there first.
    bool advance(State from, State to) { return state.compare_exchange_strong(from, to); }

    bool openSession();
    void startScan();
    void drop(const char *why);
    void reject(const char *why);

    // Everything below runs in the NimBLE task.
    void onAdvertisement(const ble_gap_disc_desc &disc);
    void onConnect(int status, uint16_t conn);
    void onDisconnect(int reason);
    static int onGapEvent(ble_gap_event *event, void *arg);
    static int onMtu(uint16_t conn, const ble_gatt_error *error, uint16_t mtu, void *arg);
    static int onService(uint16_t conn, const ble_gatt_error *error, const ble_gatt_svc *svc, void *arg);
    static int onCharacteristic(uint16_t conn, const ble_gatt_error *error, const ble_gatt_chr *chr, void *arg);
    static int onDescriptor(uint16_t conn, const ble_gatt_error *error, uint16_t chrValHandle, const ble_gatt_dsc *dsc,
                            void *arg);
    static int onSubscribed(uint16_t conn, const ble_gatt_error *error, ble_gatt_attr *attr, void *arg);

    std::atomic<State> state{State::STOPPED};
    std::atomic<uint16_t> connHandle{BLE_HS_CONN_HANDLE_NONE};
    std::atomic<uint32_t> connectedAtMs{0};
    uint32_t lastScanAtMs = 0; // 0 means never, main task only

    FlipperLinkStream stream;
    std::unique_ptr<FlipperLinkAPI, MallocDeleter> api;

    // Discovery results, NimBLE task only.
    uint16_t svcStart = 0, svcEnd = 0;
    uint16_t rxHandle = 0, txHandle = 0, cccdHandle = 0;

    // Last peer that advertised our 16-bit id without being ZeroMesh, NimBLE task only.
    ble_addr_t peerAddr = {};
    ble_addr_t rejectedAddr = {};
    uint32_t rejectedAtMs = 0; // 0 means none
};

extern FlipperLink *flipperLink;

#endif
