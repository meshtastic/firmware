#include "FlipperLink.h"

#if defined(ARCH_ESP32) && !defined(MESHTASTIC_EXCLUDE_BLUETOOTH)

#include "MeshService.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

FlipperLink *flipperLink = nullptr;

static FlipperLinkStream *linkStream = nullptr;
static FlipperLinkAPI *linkAPI = nullptr;

static NimBLEClient *linkClient = nullptr;
static NimBLERemoteCharacteristic *remoteTx = nullptr; // Flipper notifies ToRadio here

/* Set by the scan callback (NimBLE task), consumed by the connect task. */
static NimBLEAdvertisedDevice *candidate = nullptr;
static volatile bool candidateReady = false;
static volatile bool linkUp = false;

/* --- Stream ------------------------------------------------------------- */

void FlipperLinkStream::push(const uint8_t *data, size_t len)
{
    if (!data || !len)
        return;

    concurrency::LockGuard g(&lock);
    for (size_t i = 0; i < len; i++) {
        if (count == FLIPPER_LINK_RX_BUF_SIZE) {
            /* Overrun. Drop the oldest byte rather than the newest: the framing
               resyncs on the next 0x94C3, so losing the tail of a stale frame
               costs less than losing the head of a fresh one. */
            tail = (tail + 1) % FLIPPER_LINK_RX_BUF_SIZE;
            count--;
        }
        buf[head] = data[i];
        head = (head + 1) % FLIPPER_LINK_RX_BUF_SIZE;
        count++;
    }
}

void FlipperLinkStream::reset()
{
    concurrency::LockGuard g(&lock);
    head = tail = count = 0;
    remoteRx = nullptr;
}

int FlipperLinkStream::available()
{
    concurrency::LockGuard g(&lock);
    return (int)count;
}

int FlipperLinkStream::read()
{
    concurrency::LockGuard g(&lock);
    if (count == 0)
        return -1;
    uint8_t c = buf[tail];
    tail = (tail + 1) % FLIPPER_LINK_RX_BUF_SIZE;
    count--;
    return c;
}

int FlipperLinkStream::peek()
{
    concurrency::LockGuard g(&lock);
    if (count == 0)
        return -1;
    return buf[tail];
}

size_t FlipperLinkStream::write(uint8_t c)
{
    return write(&c, 1);
}

size_t FlipperLinkStream::write(const uint8_t *data, size_t size)
{
    if (!remoteRx || !data || !size)
        return 0;

    /* Split to whatever the negotiated MTU and the Flipper's characteristic
       will take. The peer reassembles via the stream framing. */
    size_t chunkMax = FLIPPER_LINK_MAX_CHUNK;
    if (linkClient) {
        uint16_t mtuPayload = linkClient->getMTU();
        mtuPayload = (mtuPayload > 3) ? (mtuPayload - 3) : 20;
        if (mtuPayload < chunkMax)
            chunkMax = mtuPayload;
    }

    size_t sent = 0;
    while (sent < size) {
        size_t n = size - sent;
        if (n > chunkMax)
            n = chunkMax;
        /* Write without response: the Flipper's RX characteristic accepts it
           and it avoids a round trip per chunk. */
        if (!remoteRx->writeValue(data + sent, n, false))
            break;
        sent += n;
    }
    return sent;
}

/* --- StreamAPI ---------------------------------------------------------- */

bool FlipperLinkAPI::checkIsConnected()
{
    return linkUp;
}

int32_t FlipperLinkAPI::runOnce()
{
    if (!linkUp)
        return 250;
    return runOncePart();
}

/* --- Scan / connect ----------------------------------------------------- */

class FlipperScanCallbacks : public NimBLEAdvertisedDeviceCallbacks
{
    void onResult(NimBLEAdvertisedDevice *dev) override
    {
        if (candidateReady || linkUp)
            return;
        if (!dev->isAdvertisingService(NimBLEUUID((uint16_t)FLIPPER_LINK_ADV_UUID16)))
            return;

        LOG_INFO("FlipperLink: candidate %s", dev->getAddress().toString().c_str());
        candidate = new NimBLEAdvertisedDevice(*dev);
        candidateReady = true;
        NimBLEDevice::getScan()->stop();
    }
};

class FlipperClientCallbacks : public NimBLEClientCallbacks
{
    void onDisconnect(NimBLEClient *c) override
    {
        LOG_WARN("FlipperLink: disconnected");
        linkUp = false;
        remoteTx = nullptr;
        if (linkStream)
            linkStream->reset();
    }
};

static FlipperScanCallbacks *scanCallbacks = nullptr;
static FlipperClientCallbacks *clientCallbacks = nullptr;

static void notifyCallback(NimBLERemoteCharacteristic *c, uint8_t *data, size_t len, bool isNotify)
{
    /* NimBLE task. Only touch the ring buffer. */
    if (linkStream)
        linkStream->push(data, len);
}

bool FlipperLink::connectTo(NimBLEAdvertisedDevice *dev)
{
    if (!linkClient) {
        linkClient = NimBLEDevice::createClient();
        linkClient->setClientCallbacks(clientCallbacks, false);
        linkClient->setConnectTimeout(10);
    }

    if (!linkClient->connect(dev)) {
        LOG_WARN("FlipperLink: connect failed");
        return false;
    }

    NimBLERemoteService *svc = linkClient->getService(FLIPPER_LINK_SERVICE_UUID);
    if (!svc) {
        /* Advertised 0x18FF but is not a ZeroMesh head -- could be any other
           app using the same 16-bit id. Drop it. */
        LOG_INFO("FlipperLink: no ZeroMesh service, not our device");
        linkClient->disconnect();
        return false;
    }

    NimBLERemoteCharacteristic *rx = svc->getCharacteristic(FLIPPER_LINK_RX_CHAR_UUID);
    NimBLERemoteCharacteristic *tx = svc->getCharacteristic(FLIPPER_LINK_TX_CHAR_UUID);
    if (!rx || !tx) {
        LOG_ERROR("FlipperLink: characteristics missing");
        linkClient->disconnect();
        return false;
    }

    if (!tx->canNotify() || !tx->subscribe(true, notifyCallback)) {
        LOG_ERROR("FlipperLink: subscribe failed");
        linkClient->disconnect();
        return false;
    }

    linkStream->reset();
    linkStream->setRemoteRx(rx);
    remoteTx = tx;
    linkUp = true;

    LOG_INFO("FlipperLink: up (MTU %u)", linkClient->getMTU());
    return true;
}

void FlipperLink::teardown()
{
    linkUp = false;
    remoteTx = nullptr;
    if (linkStream)
        linkStream->reset();
    if (linkClient && linkClient->isConnected())
        linkClient->disconnect();
}

bool FlipperLink::isConnected() const
{
    return linkUp;
}

void FlipperLink::serviceLink()
{
    if (linkUp) {
        if (linkClient && !linkClient->isConnected())
            teardown();
        return;
    }

    if (candidateReady && candidate) {
        connectTo(candidate);
        delete candidate;
        candidate = nullptr;
        candidateReady = false;
        return;
    }

    /* Nothing pending -- sweep again. Short, so we do not starve the
       peripheral role that the phone app relies on. */
    NimBLEScan *scan = NimBLEDevice::getScan();
    if (!scan->isScanning())
        scan->start(3, false);
}

/* Blocking BLE work must stay off the cooperative OSThread scheduler, so the
   scan/connect state machine gets its own FreeRTOS task. */
static void flipperLinkTask(void *)
{
    for (;;) {
        if (flipperLink)
            flipperLink->serviceLink();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void FlipperLink::setup()
{
    if (linkStream)
        return; // already set up

    LOG_INFO("FlipperLink: starting");

    linkStream = new FlipperLinkStream();
    linkAPI = new FlipperLinkAPI(linkStream);

    scanCallbacks = new FlipperScanCallbacks();
    clientCallbacks = new FlipperClientCallbacks();

    NimBLEScan *scan = NimBLEDevice::getScan();
    scan->setAdvertisedDeviceCallbacks(scanCallbacks, false);
    scan->setActiveScan(true);
    scan->setInterval(160);
    scan->setWindow(80);

    xTaskCreate(flipperLinkTask, "FlipperLink", 4096, nullptr, 5, nullptr);
}

#endif
