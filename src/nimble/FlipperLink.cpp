#include "FlipperLink.h"

#if MESHTASTIC_ENABLE_FLIPPER_LINK && defined(ARCH_ESP32) && !MESHTASTIC_EXCLUDE_BLUETOOTH

#if !CONFIG_BT_NIMBLE_ROLE_CENTRAL || !CONFIG_BT_NIMBLE_ROLE_OBSERVER || CONFIG_BT_NIMBLE_MAX_CONNECTIONS < 2
#error "Set MESHTASTIC_ENABLE_FLIPPER_LINK=1 in build_flags, or extra_scripts/esp32_pre.py cannot add the sdkconfig it needs"
#endif

#if !HAS_SCREEN
#error "MESHTASTIC_ENABLE_FLIPPER_LINK needs a screen and a button: the user compares a code to pair"
#endif

#include "PowerFSM.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "graphics/Screen.h"
#include "main.h"
#include <Preferences.h>
#include <new>

#include "host/ble_sm.h"
#include "host/ble_store.h"

FlipperLink *flipperLink = nullptr;

namespace
{
constexpr int32_t POLL_MS = 1000;
constexpr uint32_t SCAN_PERIOD_MS = 20000; // start to start, trades a slower link-up for power and airtime
constexpr int32_t SCAN_MS = 3000;          // a Flipper left idle advertises only every 1 to 2.5 s
constexpr int32_t CONNECT_TIMEOUT_MS = 10000;
constexpr uint32_t SECURE_TIMEOUT_MS = 60000; // backstop, NimBLE gives up 30 s after the last step
constexpr uint32_t DISCOVERY_TIMEOUT_MS = 15000;
constexpr uint32_t REJECT_MS = 5 * 60 * 1000UL;
constexpr uint32_t PAIRING_WINDOW_MS = 2 * 60 * 1000UL;
constexpr uint32_t CONFIRM_MS = 25000;

constexpr const char *PREFS_NAMESPACE = "flipper";
constexpr const char *PREFS_PEER = "peer";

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

/// The controller reports a peer it resolved with an "identity" flavour of the same address type.
bool isSameDevice(const ble_addr_t &a, const ble_addr_t &b)
{
    return memcmp(a.val, b.val, sizeof(a.val)) == 0 && (a.type & 1) == (b.type & 1);
}

/// True while we hold a key for this peer that came from comparing codes.
bool hasTrustedBond(const ble_addr_t &peer)
{
    ble_store_key_sec key = {};
    ble_store_value_sec bond = {};
    key.peer_addr = peer;
    return ble_store_read_peer_sec(&key, &bond) == 0 && bond.ltk_present && bond.authenticated && bond.sc;
}

/// Pair by comparing codes. NimBLE copies its settings into the request right away, so the phone's are put back.
int requestCodeComparison(uint16_t conn)
{
    const auto ioCap = ble_hs_cfg.sm_io_cap;
    const auto bonding = ble_hs_cfg.sm_bonding, mitm = ble_hs_cfg.sm_mitm, sc = ble_hs_cfg.sm_sc;

    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_YESNO;
    ble_hs_cfg.sm_bonding = ble_hs_cfg.sm_mitm = ble_hs_cfg.sm_sc = 1;
    const int rc = ble_gap_security_initiate(conn);

    ble_hs_cfg.sm_io_cap = ioCap;
    ble_hs_cfg.sm_bonding = bonding;
    ble_hs_cfg.sm_mitm = mitm;
    ble_hs_cfg.sm_sc = sc;
    return rc;
}

void showBanner(const char *message, uint32_t durationMs)
{
    if (screen)
        screen->showSimpleBanner(message, durationMs);
}
} // namespace

// --- Stream ---

void FlipperLinkStream::push(const uint8_t *data, size_t len)
{
    concurrency::LockGuard g(&lock);
    for (size_t i = 0; rx && i < len; i++)
        rx->push(data[i]);
}

void FlipperLinkStream::attach(uint16_t conn, uint16_t attr)
{
    attrHandle = attr;
    connHandle = conn;
}

bool FlipperLinkStream::open()
{
    concurrency::LockGuard g(&lock);
    void *block = malloc(sizeof(Buffer)); // not new, see openSession()
    rx.reset(block ? new (block) Buffer() : nullptr);
    return rx != nullptr;
}

void FlipperLinkStream::close()
{
    detach();
    concurrency::LockGuard g(&lock);
    rx.reset();
}

int FlipperLinkStream::available()
{
    concurrency::LockGuard g(&lock);
    return rx ? (int)rx->size() : 0;
}

int FlipperLinkStream::read()
{
    concurrency::LockGuard g(&lock);
    return rx ? rx->pop() : -1;
}

int FlipperLinkStream::peek()
{
    concurrency::LockGuard g(&lock);
    return rx ? rx->peek() : -1;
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
    if (state != State::STOPPED)
        return;

    Preferences prefs;
    ble_addr_t peer;
    if (prefs.begin(PREFS_NAMESPACE, false) && prefs.getBytes(PREFS_PEER, &peer, sizeof(peer)) == sizeof(peer))
        paired = peer;
    prefs.end();
    state = State::IDLE;

    LOG_INFO("FlipperLink: enabled, %s", paired ? "looking for the paired Flipper" : "no Flipper paired");
    enabled = true;
    setIntervalFromNow(0);
}

void FlipperLink::shutdown()
{
    state = State::STOPPED;
    pairingSinceMs = 0;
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

void FlipperLink::startPairing()
{
    if (!isRunning())
        return;
    showInstructions = true;
    setIntervalFromNow(0);
    if (nimbleBluetooth->isConnected())
        return;

    rejectedAtMs = 0;
    pairingPeer = false; // an attempt still under way makes room, it did not fail
    pairingSinceMs = Time::stampMillis();
    advertisingPaused = true;
    ble_gap_conn_cancel();
}

bool FlipperLink::isPairing() const
{
    const uint32_t since = pairingSinceMs;
    return since && Throttle::isWithinTimespanMs(since, PAIRING_WINDOW_MS);
}

int32_t FlipperLink::runOnce()
{
    updateScreen();
    updateAdvertising();
    if (connHandle != BLE_HS_CONN_HANDLE_NONE) {
        const bool makeRoom = isPairing() && !pairingPeer;
        if (makeRoom || nimbleBluetooth->isConnected()) {
            drop(makeRoom ? "making room to pair" : "a phone connected at the same time");
            return POLL_MS;
        }
    }

    if (state == State::UP) {
        if (!api && pairingPeer)
            rememberPeer();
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
    if (state == State::IDLE && isScanDue())
        startScan();
    else if (state == State::SECURING && Throttle::hasElapsed(stepStartedAtMs, SECURE_TIMEOUT_MS))
        drop("securing the link timed out");
    else if (state == State::DISCOVERING && Throttle::hasElapsed(stepStartedAtMs, DISCOVERY_TIMEOUT_MS))
        drop("discovery timed out");
    return POLL_MS;
}

/// Keep phones away while a Flipper holds the client, also after a restart that raced with us, and let them back in after.
void FlipperLink::updateAdvertising()
{
    if (state == State::STOPPED || !advertisingPaused.exchange(false))
        return;
    const bool holds = holdsClient();
    if (holds || !ble_hs_synced()) {
        advertisingPaused = true;
        if (holds && ble_gap_adv_active())
            ble_gap_adv_stop();
    } else if (!nimbleBluetooth->isConnected()) {
        nimbleBluetooth->startAdvertising();
        if (!ble_gap_adv_active())
            advertisingPaused = true; // it failed, try again on the next poll
    }
}

bool FlipperLink::isScanDue()
{
    if (nimbleBluetooth->isConnected())
        return false;
    if (isPairing())
        return true;
    return paired && (!lastScanAtMs || Throttle::hasElapsed(lastScanAtMs, SCAN_PERIOD_MS)) && hasTrustedBond(*paired);
}

/// The user confirmed this Flipper: from now on it is the only one we connect to.
void FlipperLink::rememberPeer()
{
    ble_gap_conn_desc desc;
    if (ble_gap_conn_find(connHandle, &desc) != 0)
        return; // already gone, onDisconnect() follows

    if (paired && !isSameDevice(*paired, desc.peer_id_addr))
        ble_store_util_delete_peer(&*paired);
    paired = desc.peer_id_addr;
    pairingSinceMs = 0;
    pairingPeer = false;

    Preferences prefs;
    if (!prefs.begin(PREFS_NAMESPACE, false) || prefs.putBytes(PREFS_PEER, &*paired, sizeof(*paired)) != sizeof(*paired))
        LOG_ERROR("FlipperLink: cannot store the paired Flipper, it is forgotten at reboot");
    prefs.end();
    LOG_INFO("FlipperLink: paired");
    showBanner("Flipper paired", 3000);
}

/// Show what pairing needs from the user. Not done in the menu callback: its caller clears the banner afterwards.
void FlipperLink::updateScreen()
{
    if (pairingSinceMs && !isPairing())
        pairingSinceMs = 0; // or the window would open again when millis() wraps

    if (showInstructions && isPairing())
        showBanner("Open ZeroMesh\non the Flipper", PAIRING_WINDOW_MS);
    else if (showInstructions && isRunning())
        showBanner("Disconnect\nthe phone first", 3000);
    showInstructions = false;

    if (pairingFailed.exchange(false))
        showBanner("Flipper not paired", 3000);

    const uint32_t code = pendingCode;
    if (code && code != shownCode)
        askUser(code - 1);
    shownCode = code;
}

void FlipperLink::askUser(uint32_t code)
{
    static const char *options[] = {"No", "Yes"};
    char message[32];
    snprintf(message, sizeof(message), "Flipper shows\n%03u %03u ?", (unsigned)(code / 1000), (unsigned)(code % 1000));

    graphics::BannerOverlayOptions banner;
    banner.message = message;
    banner.durationMs = CONFIRM_MS;
    banner.optionsArrayPtr = options;
    banner.optionsCount = 2;
    banner.bannerCallback = [](int selected) { flipperLink->answer(selected == 1); };

    powerFSM.trigger(EVENT_BLUETOOTH_PAIR);
    if (screen)
        screen->showOverlayBanner(banner);
}

void FlipperLink::answer(bool sameCode)
{
    // Only for the code the user read: that connection may be gone and another one waiting by now.
    uint32_t code = shownCode;
    if (!code || !pendingCode.compare_exchange_strong(code, 0))
        return;

    ble_sm_io io = {};
    io.action = BLE_SM_IOACT_NUMCMP;
    io.numcmp_accept = sameCode;
    const int rc = ble_sm_inject_io(connHandle, &io);
    if (!sameCode)
        drop("the user saw a different code");
    else if (rc != 0)
        drop("too late to confirm the code");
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

void FlipperLink::wake()
{
    setIntervalFromNow(0);
    concurrency::mainDelay.interrupt();
}

/// Drop a peer that is not for us, and leave it alone for a while so it cannot keep the real one out.
void FlipperLink::reject(const char *why)
{
    rejectedAddr = peerAddr;
    rejectedAtMs = Time::stampMillis();
    drop(why);
}

void FlipperLink::onAdvertisement(const ble_gap_disc_desc &disc)
{
    if (state != State::SCANNING || nimbleBluetooth->isConnected() || !advertisesZeroMesh(disc))
        return;
    const bool candidate = isPairing();
    if (!candidate && !(paired && isSameDevice(disc.addr, *paired)))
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

    advertisingPaused = true;
    ble_gap_adv_stop();
    peerAddr = disc.addr;
    pairingPeer = candidate;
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
    stepStartedAtMs = millis();
    svcStart = svcEnd = rxHandle = txHandle = cccdHandle = 0;
    if (!advance(State::CONNECTING, State::SECURING)) {
        drop("stopped while connecting");
        return;
    }

    int rc;
    if (pairingPeer) {
        // A key we already have would be used as it is, without showing a code.
        ble_gap_conn_desc desc;
        rc = ble_gap_conn_find(conn, &desc);
        if (rc == 0)
            rc = ble_store_util_delete_peer(&desc.peer_id_addr);
        if (rc == 0)
            rc = requestCodeComparison(conn);
    } else {
        rc = ble_gap_security_initiate(conn);
    }
    if (rc != 0)
        drop("cannot secure the link");
}

void FlipperLink::onPasskey(const ble_gap_passkey_params &params)
{
    // Anything but comparing codes, or outside of pairing, is not what we asked for.
    if (!pairingPeer || params.action != BLE_SM_IOACT_NUMCMP) {
        reject("refused, unexpected way of pairing");
        return;
    }
    pendingCode = params.numcmp + 1;
    wake();
}

/// Runs after pairing, after a reconnect with the stored key, and again whenever the peer asks to refresh.
void FlipperLink::onEncryption(int status, uint16_t conn)
{
    ble_gap_conn_desc desc;
    if (status != 0 || ble_gap_conn_find(conn, &desc) != 0) {
        LOG_WARN("FlipperLink: encryption failed, status=%d", status);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    if (!desc.sec_state.encrypted || !desc.sec_state.authenticated || !desc.sec_state.bonded) {
        // When a peer claims to have lost its key, NimBLE pairs again by itself, without any check by the user.
        ble_store_util_delete_peer(&desc.peer_id_addr);
        reject("refused, link is not authenticated");
        return;
    }

    if (state != State::SECURING)
        return;
    stepStartedAtMs = millis();
    if (advance(State::SECURING, State::DISCOVERING) && ble_gattc_exchange_mtu(conn, onMtu, this) != 0)
        drop("MTU exchange failed");
}

void FlipperLink::onDisconnect(int reason, const ble_addr_t &peer)
{
    LOG_INFO("FlipperLink: disconnected, reason=%d", reason);
    stream.close();
    pendingCode = 0;
    connHandle = BLE_HS_CONN_HANDLE_NONE;

    if (pairingPeer) {
        // Never became the paired one: keep no key, and try others until the user asks to pair again.
        ble_store_util_delete_peer(&peer);
        rejectedAddr = peerAddr;
        rejectedAtMs = Time::stampMillis();
        pairingFailed = true;
    }
    for (State from : {State::UP, State::DISCOVERING, State::SECURING}) {
        if (advance(from, State::IDLE))
            break;
    }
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
        self->onDisconnect(event->disconnect.reason, event->disconnect.conn.peer_id_addr);
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        self->onPasskey(event->passkey.params);
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        self->onEncryption(event->enc_change.status, event->enc_change.conn_handle);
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
    static const uint8_t ENABLE_NOTIFY[2] = {0x01, 0x00};

    auto *self = static_cast<FlipperLink *>(arg);
    if (error->status == 0) {
        // The search runs to the end of the service; the first CCCD after TX is TX's own.
        if (!self->cccdHandle && ble_uuid_u16(&dsc->uuid.u) == BLE_GATT_DSC_CLT_CFG_UUID16)
            self->cccdHandle = dsc->handle;
    } else if (error->status != BLE_HS_EDONE) {
        self->drop("descriptor discovery failed");
    } else if (!self->cccdHandle) {
        self->reject("TX cannot notify");
    } else if (!self->stream.open()) {
        self->drop("no heap to receive");
    } else if (ble_gattc_write_flat(conn, self->cccdHandle, ENABLE_NOTIFY, sizeof(ENABLE_NOTIFY), onSubscribed, arg) != 0) {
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
    self->wake();
    return 0;
}

#endif
