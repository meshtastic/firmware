#include "FlipperLink.h"

#if MESHTASTIC_ENABLE_FLIPPER_LINK && defined(ARCH_ESP32) && !MESHTASTIC_EXCLUDE_BLUETOOTH

#if !CONFIG_BT_NIMBLE_ROLE_CENTRAL || !CONFIG_BT_NIMBLE_ROLE_OBSERVER || CONFIG_BT_NIMBLE_MAX_CONNECTIONS < 2
#error "MESHTASTIC_ENABLE_FLIPPER_LINK needs the sdkconfig from [flipper_link] in variants/esp32/esp32-common.ini"
#endif

#include "Throttle.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include <new>

FlipperLink *flipperLink = nullptr;

namespace
{
constexpr int32_t POLL_MS = 1000;
constexpr uint32_t SCAN_PERIOD_MS = 20000; // start to start, trades a slower link-up for power and airtime
constexpr int32_t SCAN_MS = 3000;          // a Flipper left idle advertises only every 1 to 2.5 s
constexpr int32_t CONNECT_TIMEOUT_MS = 10000;
constexpr uint32_t DISCOVERY_TIMEOUT_MS = 15000;
constexpr uint32_t REJECT_MS = 5 * 60 * 1000UL;

// GATT allocates only from msys_1, shared with the phone's notifies (#11245). A chunk takes 2 blocks; leave 4.
constexpr int TX_MIN_FREE_BLOCKS = CONFIG_BT_NIMBLE_MSYS_2_BLOCK_COUNT + 2 + 4;
static_assert(CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT >= 2 + 4, "msys_1 too small to ever send");

// The Flipper has no room to advertise a 128-bit UUID next to its name, so it advertises this 16-bit
// one. Others use it too: the real service is confirmed by discovery after connecting.
constexpr uint16_t ADV_UUID16 = 0x18FF;

// 5a45524f-4d45-5348-0000-0000000000xx, "ZEROMESH" spelled out; the low byte selects the attribute.
#define ZEROMESH_UUID(low)                                                                                                       \
    BLE_UUID128_INIT(low, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x48, 0x53, 0x45, 0x4d, 0x4f, 0x52, 0x45, 0x5a)
const ble_uuid128_t SERVICE_UUID = ZEROMESH_UUID(0x01);
const ble_uuid128_t RX_CHAR_UUID = ZEROMESH_UUID(0x02);
const ble_uuid128_t TX_CHAR_UUID = ZEROMESH_UUID(0x03);

bool advertisesZeroMesh(const ble_gap_disc_desc &disc)
{
    if (disc.event_type != BLE_HCI_ADV_RPT_EVTYPE_ADV_IND && disc.event_type != BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP)
        return false;

    ble_hs_adv_fields fields = {};
    if (ble_hs_adv_parse_fields(&fields, disc.data, disc.length_data) != 0)
        return false;
    for (int i = 0; i < fields.num_uuids16; i++) {
        if (ble_uuid_u16(&fields.uuids16[i].u) == ADV_UUID16)
            return true;
    }
    return false;
}
} // namespace

// --- Stream ---

void FlipperLinkStream::push(const uint8_t *data, size_t len)
{
    concurrency::LockGuard g(&lock);
    for (size_t i = 0; i < len; i++)
        rx.push(data[i]);
}

void FlipperLinkStream::attach(uint16_t conn, uint16_t attr)
{
    attrHandle = attr;
    connHandle = conn;
}

void FlipperLinkStream::clear()
{
    concurrency::LockGuard g(&lock);
    rx.clear();
}

int FlipperLinkStream::available()
{
    concurrency::LockGuard g(&lock);
    return (int)rx.size();
}

int FlipperLinkStream::read()
{
    concurrency::LockGuard g(&lock);
    return rx.pop();
}

int FlipperLinkStream::peek()
{
    concurrency::LockGuard g(&lock);
    return rx.peek();
}

size_t FlipperLinkStream::write(const uint8_t *data, size_t size)
{
    const uint16_t conn = connHandle;
    if (conn == BLE_HS_CONN_HANDLE_NONE)
        return 0;

    const size_t chunkMax = flipperLinkChunkSize(ble_att_mtu(conn));
    size_t sent = 0;
    while (sent < size && os_msys_num_free() >= TX_MIN_FREE_BLOCKS) {
        const size_t n = min(size - sent, chunkMax);
        // Without response: the Flipper accepts it and it saves a round trip per chunk.
        if (ble_gattc_write_no_rsp_flat(conn, attrHandle, data + sent, n) != 0)
            break;
        sent += n;
    }
    return sent;
}

// --- StreamAPI ---

bool FlipperLinkAPI::checkIsConnected()
{
    return flipperLink && flipperLink->isConnected();
}

int32_t FlipperLinkAPI::service()
{
    const int32_t delay = runOncePart();
    // Nothing wakes us when BLE buffers free up.
    return hasPendingOutput() && delay > 25 ? 25 : delay;
}

bool FlipperLinkAPI::writeFrame(uint8_t *buf, size_t len, bool bestEffort)
{
    if (len == 0 || !canWrite)
        return false;

    const size_t totalLen = buildFrameHeader(buf, len);
    concurrency::LockGuard guard(&streamLock);
    return frameWriter.writeFrame(link, buf, totalLen, bestEffort);
}

bool FlipperLinkAPI::finishPendingFrame()
{
    concurrency::LockGuard guard(&streamLock);
    return frameWriter.finishPendingFrame(link);
}

bool FlipperLinkAPI::hasRetainedFrame()
{
    concurrency::LockGuard guard(&streamLock);
    return !frameWriter.isIdle();
}

// --- Main task ---

void FlipperLink::MallocDeleter::operator()(FlipperLinkAPI *p) const
{
    p->~FlipperLinkAPI();
    free(p);
}

void FlipperLink::setup()
{
    if (!advance(State::STOPPED, State::IDLE))
        return;

    LOG_WARN("FlipperLink: enabled, any ZeroMesh device in range gets unauthenticated client access");
    enabled = true;
    setIntervalFromNow(0);
}

void FlipperLink::shutdown()
{
    state = State::STOPPED;
    stream.detach();
    ble_gap_disc_cancel();
    ble_gap_conn_cancel();

    const uint16_t conn = connHandle;
    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        const uint32_t start = millis();
        while (connHandle != BLE_HS_CONN_HANDLE_NONE && Throttle::isWithinTimespanMs(start, 1000))
            delay(10);
    }
    // The session is left to runOnce(): an admin message can get us here from inside it.
}

int32_t FlipperLink::runOnce()
{
    if (state == State::UP) {
        if (!api && !openSession()) {
            drop("no heap for session");
            return POLL_MS;
        }
        return api->service();
    }

    if (api) {
        api->close(); // before the destructor, while our overrides still apply
        api.reset();
    }

    if (state == State::STOPPED)
        return disable();
    if (state == State::IDLE && (!lastScanAtMs || Throttle::hasElapsed(lastScanAtMs, SCAN_PERIOD_MS)))
        startScan();
    else if (state == State::DISCOVERING && Throttle::hasElapsed(connectedAtMs, DISCOVERY_TIMEOUT_MS))
        drop("discovery timed out");
    return POLL_MS;
}

bool FlipperLink::openSession()
{
    // malloc, not new: a failed new is a reboot on ESP32 (see APIServerPort in ServerAPI.h).
    void *block = malloc(sizeof(FlipperLinkAPI));
    if (!block)
        return false;
    api.reset(new (block) FlipperLinkAPI(stream));
    return true;
}

void FlipperLink::startScan()
{
    uint8_t ownAddrType;
    if (!ble_hs_synced() || ble_hs_id_infer_auto(0, &ownAddrType) != 0)
        return;

    ble_gap_disc_params params = {};
    params.itvl = BLE_GAP_SCAN_ITVL_MS(160);
    params.window = BLE_GAP_SCAN_WIN_MS(160); // no gaps, so one scan is enough to hear an idle Flipper
    params.filter_duplicates = 1;

    if (!advance(State::IDLE, State::SCANNING))
        return;
    lastScanAtMs = Time::stampMillis();
    const int rc = ble_gap_disc(ownAddrType, SCAN_MS, &params, onGapEvent, this);
    if (rc != 0) {
        LOG_WARN("FlipperLink: scan failed, rc=%d", rc);
        advance(State::SCANNING, State::IDLE);
    }
}

/// Close the connection; onDisconnect() then returns us to IDLE.
void FlipperLink::drop(const char *why)
{
    LOG_WARN("FlipperLink: %s", why);
    ble_gap_terminate(connHandle, BLE_ERR_REM_USER_CONN_TERM);
}

// --- NimBLE task ---

/// Drop a peer that is not ZeroMesh, and leave it alone for a while so it cannot keep the real one out.
void FlipperLink::reject(const char *why)
{
    rejectedAddr = peerAddr;
    rejectedAtMs = Time::skipZero(Time::getMillis());
    drop(why);
}

void FlipperLink::onAdvertisement(const ble_gap_disc_desc &disc)
{
    if (state != State::SCANNING || !advertisesZeroMesh(disc))
        return;
    if (rejectedAtMs && ble_addr_cmp(&disc.addr, &rejectedAddr) == 0 && Throttle::isWithinTimespanMs(rejectedAtMs, REJECT_MS))
        return;

    uint8_t ownAddrType;
    if (ble_gap_disc_cancel() != 0 || ble_hs_id_infer_auto(0, &ownAddrType) != 0) {
        advance(State::SCANNING, State::IDLE);
        return;
    }
    if (!advance(State::SCANNING, State::CONNECTING))
        return;

    peerAddr = disc.addr;
    const int rc = ble_gap_connect(ownAddrType, &peerAddr, CONNECT_TIMEOUT_MS, nullptr, onGapEvent, this);
    if (rc != 0) {
        LOG_WARN("FlipperLink: connect failed, rc=%d", rc);
        advance(State::CONNECTING, State::IDLE);
    }
}

void FlipperLink::onConnect(int status, uint16_t conn)
{
    if (status != 0) {
        LOG_WARN("FlipperLink: connect failed, status=%d", status);
        advance(State::CONNECTING, State::IDLE);
        return;
    }

    connHandle = conn;
    connectedAtMs = millis();
    svcStart = svcEnd = rxHandle = txHandle = cccdHandle = 0;
    stream.clear();
    if (!advance(State::CONNECTING, State::DISCOVERING)) {
        drop("stopped while connecting");
        return;
    }
    if (ble_gattc_exchange_mtu(conn, onMtu, this) != 0)
        drop("MTU exchange failed");
}

void FlipperLink::onDisconnect(int reason)
{
    LOG_INFO("FlipperLink: disconnected, reason=%d", reason);
    stream.detach();
    connHandle = BLE_HS_CONN_HANDLE_NONE;
    if (!advance(State::UP, State::IDLE))
        advance(State::DISCOVERING, State::IDLE);
}

int FlipperLink::onGapEvent(ble_gap_event *event, void *arg)
{
    auto *self = static_cast<FlipperLink *>(arg);
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        self->onAdvertisement(event->disc);
        break;
    case BLE_GAP_EVENT_DISC_COMPLETE:
        self->advance(State::SCANNING, State::IDLE);
        break;
    case BLE_GAP_EVENT_CONNECT:
        self->onConnect(event->connect.status, event->connect.conn_handle);
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        self->onDisconnect(event->disconnect.reason);
        break;
    case BLE_GAP_EVENT_NOTIFY_RX:
        if (event->notify_rx.attr_handle == self->txHandle) {
            // Without data length extension one notification arrives as a chain of small buffers.
            for (const os_mbuf *om = event->notify_rx.om; om; om = SLIST_NEXT(om, om_next))
                self->stream.push(om->om_data, om->om_len);
        }
        break;
    default:
        break;
    }
    return 0;
}

int FlipperLink::onMtu(uint16_t conn, const ble_gatt_error *, uint16_t, void *arg)
{
    // A refused exchange is fine, it just leaves the minimum MTU.
    if (ble_gattc_disc_svc_by_uuid(conn, &SERVICE_UUID.u, onService, arg) != 0)
        static_cast<FlipperLink *>(arg)->drop("service discovery failed");
    return 0;
}

int FlipperLink::onService(uint16_t conn, const ble_gatt_error *error, const ble_gatt_svc *svc, void *arg)
{
    auto *self = static_cast<FlipperLink *>(arg);
    if (error->status == 0) {
        self->svcStart = svc->start_handle;
        self->svcEnd = svc->end_handle;
    } else if (error->status != BLE_HS_EDONE) {
        self->drop("service discovery failed");
    } else if (!self->svcEnd) {
        self->reject("no ZeroMesh service, not our device");
    } else if (ble_gattc_disc_all_chrs(conn, self->svcStart, self->svcEnd, onCharacteristic, arg) != 0) {
        self->drop("characteristic discovery failed");
    }
    return 0;
}

int FlipperLink::onCharacteristic(uint16_t conn, const ble_gatt_error *error, const ble_gatt_chr *chr, void *arg)
{
    auto *self = static_cast<FlipperLink *>(arg);
    if (error->status == 0) {
        if (ble_uuid_cmp(&chr->uuid.u, &RX_CHAR_UUID.u) == 0)
            self->rxHandle = chr->val_handle;
        else if (ble_uuid_cmp(&chr->uuid.u, &TX_CHAR_UUID.u) == 0 && (chr->properties & BLE_GATT_CHR_PROP_NOTIFY))
            self->txHandle = chr->val_handle;
    } else if (error->status != BLE_HS_EDONE) {
        self->drop("characteristic discovery failed");
    } else if (!self->rxHandle || !self->txHandle) {
        self->reject("characteristics missing");
    } else if (ble_gattc_disc_all_dscs(conn, self->txHandle, self->svcEnd, onDescriptor, arg) != 0) {
        self->drop("descriptor discovery failed");
    }
    return 0;
}

int FlipperLink::onDescriptor(uint16_t conn, const ble_gatt_error *error, uint16_t, const ble_gatt_dsc *dsc, void *arg)
{
    static const uint8_t enableNotify[2] = {0x01, 0x00};

    auto *self = static_cast<FlipperLink *>(arg);
    if (error->status == 0) {
        // The search runs to the end of the service; the first CCCD after TX is TX's own.
        if (!self->cccdHandle && ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16)
            self->cccdHandle = dsc->handle;
    } else if (error->status != BLE_HS_EDONE) {
        self->drop("descriptor discovery failed");
    } else if (!self->cccdHandle) {
        self->reject("TX cannot notify");
    } else if (ble_gattc_write_flat(conn, self->cccdHandle, enableNotify, sizeof(enableNotify), onSubscribed, arg) != 0) {
        self->drop("subscribe failed");
    }
    return 0;
}

int FlipperLink::onSubscribed(uint16_t conn, const ble_gatt_error *error, ble_gatt_attr *, void *arg)
{
    auto *self = static_cast<FlipperLink *>(arg);
    if (error->status != 0) {
        self->drop("subscribe failed");
        return 0;
    }

    self->stream.attach(conn, self->rxHandle);
    if (!self->advance(State::DISCOVERING, State::UP)) {
        self->stream.detach();
        return 0;
    }
    LOG_INFO("FlipperLink: up, MTU %u", ble_att_mtu(conn));
    self->setIntervalFromNow(0);
    concurrency::mainDelay.interrupt();
    return 0;
}

#endif
