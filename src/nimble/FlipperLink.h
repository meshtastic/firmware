#pragma once

#include "configuration.h"

#if defined(ARCH_ESP32) && !defined(MESHTASTIC_EXCLUDE_BLUETOOTH)

#include "StreamAPI.h"
#include "concurrency/Lock.h"
#include "concurrency/OSThread.h"
#include <NimBLEDevice.h>

/**
 * Link to a Flipper Zero running ZeroMesh.
 *
 * The Flipper's BLE stack (ST "light" copro firmware) is peripheral-only: it
 * can advertise and accept a connection, but it can never scan or dial out.
 * So the radio has to be the central. We scan for the ZeroMesh GATT service,
 * connect, and then speak the ordinary Meshtastic stream protocol over two
 * characteristics.
 *
 * Direction, from this radio's point of view:
 *   - we WRITE FromRadio to the Flipper's RX characteristic
 *   - we SUBSCRIBE for ToRadio on the Flipper's TX characteristic
 *
 * The wire encoding is plain StreamAPI framing (0x94C3 + big-endian length),
 * so everything above the transport is stock Meshtastic code.
 */

/* "ZEROMESH" spelled out in the UUID, low byte selects the attribute. */
#define FLIPPER_LINK_SERVICE_UUID "5a45524f-4d45-5348-0000-000000000001"
#define FLIPPER_LINK_RX_CHAR_UUID "5a45524f-4d45-5348-0000-000000000002"
#define FLIPPER_LINK_TX_CHAR_UUID "5a45524f-4d45-5348-0000-000000000003"

/* The Flipper advertises this 16-bit service rather than the 128-bit one --
   there is not room for both a 128-bit UUID and the device name in a legacy
   advertisement. We filter on it to pick candidates, then confirm the real
   service by discovery after connecting. */
#define FLIPPER_LINK_ADV_UUID16 0x18FF

/* The Flipper's characteristics cap out here regardless of negotiated MTU. */
#define FLIPPER_LINK_MAX_CHUNK 244

#define FLIPPER_LINK_RX_BUF_SIZE 2048

/**
 * Arduino Stream over the pair of remote characteristics.
 *
 * push() runs on the NimBLE task; the Stream reads happen on the Meshtastic
 * main task, so the ring buffer is the one thing that needs locking.
 */
class FlipperLinkStream : public Stream
{
  public:
    /// Called from the NimBLE notify callback. Safe to call from that task.
    void push(const uint8_t *data, size_t len);

    /// Attach/detach the characteristic we write outgoing bytes to.
    void setRemoteRx(NimBLERemoteCharacteristic *c) { remoteRx = c; }

    void reset();

    // --- Stream ---
    int available() override;
    int read() override;
    int peek() override;
    size_t write(uint8_t c) override;
    size_t write(const uint8_t *buf, size_t size) override;
    void flush() override {}

  private:
    concurrency::Lock lock;
    uint8_t buf[FLIPPER_LINK_RX_BUF_SIZE] = {0};
    size_t head = 0; // write index
    size_t tail = 0; // read index
    size_t count = 0;

    NimBLERemoteCharacteristic *remoteRx = nullptr;
};

class FlipperLinkAPI : public StreamAPI, private concurrency::OSThread
{
  public:
    explicit FlipperLinkAPI(FlipperLinkStream *s) : StreamAPI(s), concurrency::OSThread("FlipperLink") {}

  protected:
    bool checkIsConnected() override;
    int32_t runOnce() override;
};

class FlipperLink
{
  public:
    /// Start scanning for a Flipper and keep the link up. Idempotent.
    void setup();

    bool isConnected() const;

    /// Called from the connect task only.
    void serviceLink();

  private:
    bool connectTo(NimBLEAdvertisedDevice *dev);
    void teardown();
};

extern FlipperLink *flipperLink;

#endif
