#include "TransparentRadio.h"

#if HAS_TRANSPARENT_RADIO

#include "MeshRadio.h"
#include "MeshService.h"
#include "NodeDB.h"
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
#include "RadioPathHook.h"
#include "RadioPathService.h"
#include "TransparentPaths.h"
#else
#include "modules/MeshBeaconModule.h"
#endif
#include "Router.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "airtime.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace
{
constexpr uint8_t FRAME_START1 = 0x94;
constexpr uint8_t FRAME_START2 = 0xc3;
constexpr size_t WAKE_BYTES = 32; // a sleeping device's serial API wakes on a run of START2

// First release with LoRaConfig.transparent_mode. Older firmware would apply our settings, then route on its own.
constexpr unsigned MIN_FIRMWARE[3] = {2, 8, 3};

bool firmwareAtLeast(const char *version, const unsigned min[3])
{
    unsigned v[3] = {0, 0, 0};
    if (sscanf(version, "%u.%u.%u", &v[0], &v[1], &v[2]) < 3)
        return true; // unparseable: let the read-back decide
    for (int i = 0; i < 3; i++)
        if (v[i] != min[i])
            return v[i] > min[i];
    return true;
}

bool firmwareSupportsTransparentMode(const char *version)
{
    return firmwareAtLeast(version, MIN_FIRMWARE);
}

/// The first setting that puts the two configs on different air, or nullptr if they agree.
const char *firstRfDifference(const meshtastic_Config_LoRaConfig &a, const meshtastic_Config_LoRaConfig &b, bool withPower)
{
    if (a.region != b.region)
        return "region";
    if (a.use_preset != b.use_preset || (a.use_preset && a.modem_preset != b.modem_preset))
        return "modem preset";
    if (!a.use_preset && (a.bandwidth != b.bandwidth || a.spread_factor != b.spread_factor))
        return "bandwidth or spreading factor";
    if (a.coding_rate != b.coding_rate)
        return "coding rate";
    if (a.override_frequency != b.override_frequency || (!a.override_frequency && a.channel_num != b.channel_num))
        return "frequency slot";
    if (a.tx_enabled != b.tx_enabled)
        return "tx_enabled";
    if (withPower && a.tx_power != b.tx_power) // the device may clamp this to its own limits, so never fatal
        return "tx_power";
    return nullptr;
}
} // namespace

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
static bool sameScheduledPacket(const meshtastic_MeshPacket &a, const meshtastic_MeshPacket &b)
{
    return memcmp(&a, &b, sizeof(a)) == 0;
}
#endif

TransparentRadio::TransparentRadio(std::unique_ptr<TransparentLink> link)
    : concurrency::OSThread("TransparentRadio"), link(std::move(link))
{
}

TransparentRadio::~TransparentRadio()
{
    while (meshtastic_MeshPacket *p = txQueue.dequeue())
        releaseFrame(p);
}

bool TransparentRadio::init()
{
    RadioInterface::init();
    LOG_INFO("Transparent radio via %s", link->describe().c_str());
    return true;
}

bool TransparentRadio::reconfigure()
{
    RadioInterface::reconfigure();
    refusalNotified = false;
    if (state == State::WaitingForRegion || state == State::Refused || state == State::Pushing || state == State::Ready)
        pushConfig();
    return true;
}

uint32_t TransparentRadio::getPacketTime(uint32_t totalPacketLen, bool received)
{
    return computeTimeOnAirMsec(totalPacketLen);
}

meshtastic_QueueStatus TransparentRadio::getQueueStatus()
{
    meshtastic_QueueStatus qs;
    qs.res = qs.mesh_packet_id = 0;
    qs.free = txQueue.getFree();
    qs.maxlen = txQueue.getMaxLen();
    return qs;
}

ErrorCode TransparentRadio::send(meshtastic_MeshPacket *p)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (pathPaused) {
        packetPool.release(p);
        return ERRNO_DISABLED;
    }
#endif
    if (disabled || !config.lora.tx_enabled || config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
        packetPool.release(p);
        return ERRNO_DISABLED;
    }
    if (p->to == NODENUM_BROADCAST_NO_LORA)
        return ERRNO_SHOULD_RELEASE;

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    PacketContext ctx;
    const PacketContextLookup lookup = packetPool.lookupPacketContext(p, ctx);
    if (lookup == PacketContextLookup::NotPool) {
        LOG_WARN("Transparent radio: drop 0x%08x with non-pool path context", p->id);
        packetPool.release(p);
        return ERRNO_DISABLED;
    }
    if (lookup == PacketContextLookup::Present && (ctx.flags & PACKET_CONTEXT_BOUND) && ctx.path.valid()) {
        if (!radioPathService.validatePacketContext(ctx)) {
            LOG_WARN("Transparent radio: drop 0x%08x with stale path context", p->id);
            packetPool.release(p);
            return ERRNO_DISABLED;
        }
        const PathRef home = radioPathService.refFor(0);
        if (radioPathService.publishedPathCount() > 1 && !(ctx.path == home) &&
            !(paths == Paths::Placed && (pathsUsable & (1u << ctx.path.id)))) {
            LOG_WARN("Transparent radio: %s cannot place path %u for 0x%08x", link->describe().c_str(), (unsigned)ctx.path.id,
                     p->id);
            packetPool.release(p);
            return ERRNO_DISABLED;
        }
    }
#endif

    bool dropped = false;
    if (!txQueue.enqueue(p, &dropped)) {
        txDrop++;
        packetPool.release(p);
        return ERRNO_UNKNOWN;
    }
    if (dropped)
        txDrop++;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (!scheduledFrontCurrent())
#else
    if (txQueue.getFront() != scheduledPacket)
#endif
        scheduleTx();
    return ERRNO_OK;
}

bool TransparentRadio::cancelSending(NodeNum from, PacketId id)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (cancelInFlight(from, id, 0, nullptr))
        return false; // the device may already be sending it
#endif
    meshtastic_MeshPacket *p = txQueue.remove(from, id);
    if (!p)
        return false;
    releaseFrame(p);
    return true;
}

bool TransparentRadio::cancelSendingTo(NodeNum from, PacketId id, NodeNum to)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (cancelInFlight(from, id, to, nullptr))
        return false;
#endif
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, true, 0, to);
    if (!p)
        return false;
    releaseFrame(p);
    return true;
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
bool TransparentRadio::cancelSendingOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    if (cancelInFlight(from, id, 0, &path))
        return false;
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, true, 0, 0, &path);
    if (!p)
        return false;
    releaseFrame(p);
    return true;
}

bool TransparentRadio::cancelSendingToOnPath(NodeNum from, PacketId id, NodeNum to, const PathRef &path)
{
    if (cancelInFlight(from, id, to, &path))
        return false;
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, true, 0, to, &path);
    if (!p)
        return false;
    releaseFrame(p);
    return true;
}
#endif

bool TransparentRadio::findInTxQueue(NodeNum from, PacketId id)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (isInFlight(from, id, nullptr))
        return true;
#endif
    return txQueue.find(from, id);
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
bool TransparentRadio::findInTxQueueOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    return isInFlight(from, id, &path) || txQueue.find(from, id, &path);
}
#endif

bool TransparentRadio::removePendingTXPacket(NodeNum from, PacketId id, uint32_t hop_limit_lt)
{
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, true, hop_limit_lt);
    if (!p)
        return false;
    releaseFrame(p);
    return true;
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS)
bool TransparentRadio::removePendingTXPacketOnPath(NodeNum from, PacketId id, uint32_t hop_limit_lt, const PathRef &path)
{
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, true, hop_limit_lt, 0, &path);
    if (!p)
        return false;
    releaseFrame(p);
    return true;
}
#endif

void TransparentRadio::clampToLateRebroadcastWindow(NodeNum from, PacketId id)
{
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, false);
    if (!p)
        return;
    p->tx_after = Time::timerEndsAtMillis(getTxDelayMsecWeightedWorst(p->rx_snr));
    bool dropped = false;
    if (!txQueue.enqueue(p, &dropped)) {
        txDrop++;
        releaseFrame(p);
        return;
    }
    if (dropped)
        txDrop++;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (txQueue.frontIs(p)) // its due time moved; any other front is picked up by serviceTxQueue()
#else
    if (txQueue.getFront() == p) // its due time moved; any other front is picked up by serviceTxQueue()
#endif
        scheduleTx();
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
void TransparentRadio::clampToLateRebroadcastWindowOnPath(NodeNum from, PacketId id, const PathRef &path)
{
    meshtastic_MeshPacket *p = txQueue.remove(from, id, true, false, 0, 0, &path);
    if (!p)
        return;
    p->tx_after = Time::timerEndsAtMillis(getTxDelayMsecWeightedWorst(p->rx_snr));
    bool dropped = false;
    if (!txQueue.enqueue(p, &dropped)) {
        txDrop++;
        releaseFrame(p);
        return;
    }
    if (dropped)
        txDrop++;
    if (txQueue.frontIs(p))
        scheduleTx();
}
#endif

void TransparentRadio::releaseFrame(meshtastic_MeshPacket *p)
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (p && scheduledValid && sameScheduledPacket(*p, scheduledSnapshot))
        scheduledValid = false;
#else
    if (p == scheduledPacket)
        scheduledPacket = nullptr;
#endif
#if MESHTASTIC_EXCLUDE_RADIO_PATHS
    MeshBeaconModule::clearTargetRadioSettings(p);
#endif
    packetPool.release(p);
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
void TransparentRadio::dropPathWork()
{
    pathPaused = true;
    meshtastic_MeshPacket *p;
    while ((p = txQueue.dequeue()) != nullptr)
        releaseFrame(p);
    scheduledValid = false;
    if (inFlight.token)
        finishInFlight(true, inFlight.airtimeMs); // its path is going away; assume it went out
}

void TransparentRadio::resumePathWork()
{
    pathPaused = false;
    if (!disabled)
        scheduleTx();
}
#endif

int32_t TransparentRadio::runOnce()
{
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (pathPaused)
        return POLL_INTERVAL_MS;
#endif
    if (state == State::Disconnected && (!openAttempted || Throttle::hasElapsed(lastOpenAttemptMs, reconnectIntervalMs))) {
        openAttempted = true;
        lastOpenAttemptMs = Time::getMillis();
        if (link->open()) {
            LOG_INFO("Transparent radio: connected to %s", link->describe().c_str());
            openFailureLogged = false;
            reconnectIntervalMs = RECONNECT_MIN_MS;
            startHandshake();
        } else if (link->openPending()) {
            openAttempted = false; // still resolving the host: ask again on the next poll, without backing off
        } else {
            if (!openFailureLogged)
                LOG_WARN("Transparent radio: can't open %s, retrying", link->describe().c_str());
            openFailureLogged = true;
            reconnectIntervalMs = std::min(reconnectIntervalMs * 2, RECONNECT_MAX_MS);
        }
    }

    if (link->isOpen() && !pumpRx())
        linkLost();

    if ((state == State::Configuring || state == State::Pushing) && Throttle::hasElapsed(stateSinceMs, HANDSHAKE_TIMEOUT_MS)) {
        LOG_WARN("Transparent radio: %s did not finish its handshake, asking again", link->describe().c_str());
        startHandshake();
    } else if (state == State::Refused && Throttle::hasElapsed(stateSinceMs, REFUSED_RETRY_MS)) {
        startHandshake();
    } else if (state == State::Ready && bootTextBytes >= BOOT_TEXT_BYTES &&
               Throttle::hasElapsed(bootTextAtMs, BOOT_TEXT_QUIET_MS)) {
        // An API client only ever gets frames, so plain text means the device restarted and is printing its boot log.
        LOG_INFO("Transparent radio: %s printed %u bytes of plain text; handshaking again", link->describe().c_str(),
                 (unsigned)bootTextBytes);
        startHandshake();
    } else if (state == State::Ready && revalidating && Throttle::hasElapsed(stateSinceMs, HANDSHAKE_TIMEOUT_MS)) {
        LOG_WARN("Transparent radio: %s did not answer its config check, handshaking again", link->describe().c_str());
        startHandshake();
    } else if (state == State::Ready && !revalidating && Throttle::hasElapsed(stateSinceMs, REVALIDATE_INTERVAL_MS)) {
        revalidate();
    }

    if (state == State::Ready && Throttle::hasElapsed(lastStatsPollMs, STATS_POLL_INTERVAL_MS))
        requestDeviceStats();

    if (link->isOpen() && Throttle::hasElapsed(lastWriteMs, HEARTBEAT_INTERVAL_MS))
        sendHeartbeat();

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (state == State::Ready)
        servicePaths();
#endif
    serviceTxQueue();
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    return (link->isOpen() || link->openPending() || scheduledValid) ? POLL_INTERVAL_MS : reconnectIntervalMs;
#else
    return (link->isOpen() || link->openPending() || scheduledPacket) ? POLL_INTERVAL_MS : reconnectIntervalMs;
#endif
}

void TransparentRadio::setState(State next)
{
    if (next == State::Ready && state != State::Ready)
        lastStatsPollMs = Time::getMillis();
    else if (next != State::Ready && state == State::Ready && airTime)
        airTime->clearRadioUtilization(); // gone, rebooted or swapped: its figures no longer describe our air
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    if (next != State::Ready) { // the device keeps paths only for this connection and this LoRa config
        if (inFlight.token)
            finishInFlight(true, inFlight.airtimeMs);
        paths = Paths::Off;
        pathsTable = 0;
        pathsAsks = 0;
        pathsLimit = MAX_RADIO_PATHS;
        pathsRefused = 0;
    }
#endif
    state = next;
    bootTextBytes = 0;
    if (next != State::Ready)
        revalidating = false;
    stateSinceMs = Time::getMillis();
}

void TransparentRadio::startHandshake()
{
    beginHandshake();
    askForConfig();
}

/// Forget what the device told us; the next config dump decides again.
void TransparentRadio::beginHandshake()
{
    rxPtr = 0;
    deviceNodeNum = 0;
    deviceFirmwareTooOld = false;
    deviceLocked = false;
    haveDeviceLora = false;
    verifyRequestId = 0;
    deviceQueueFree = -1;
    setState(State::Configuring);
}

void TransparentRadio::askForConfig()
{
    memset(txFrame, FRAME_START2, WAKE_BYTES);
    if (!link->write(txFrame, WAKE_BYTES)) {
        linkLost();
        return;
    }
    toRadio = meshtastic_ToRadio_init_zero;
    toRadio.which_payload_variant = meshtastic_ToRadio_want_config_id_tag;
    toRadio.want_config_id = SPECIAL_NONCE_ONLY_CONFIG; // our config only, no node database
    writeToRadio();
}

// A device that resets with the link open may never say so (its `rebooted` frame is sent once at boot, into a console
// nobody reads yet), and then no longer serves us. Asking for its config again, while staying Ready, also reattaches us
// as its API client; its my_info then shows whether it is the same device, not rebooted since the handshake.
void TransparentRadio::revalidate()
{
    revalidating = true;
    setState(State::Ready); // times the answer
    askForConfig();
}

void TransparentRadio::linkLost()
{
    if (link->isOpen())
        LOG_WARN("Transparent radio: lost %s", link->describe().c_str());
    link->close();
    if (state != State::Unsupported)
        setState(State::Disconnected);
}

bool TransparentRadio::pumpRx()
{
    uint8_t buf[256];
    for (int chunk = 0; chunk < 8 && link->isOpen(); chunk++) { // bounded, so a chatty device can't starve the main loop
        const int n = link->read(buf, sizeof(buf));
        if (n < 0)
            return false;
        if (n == 0) {
            // A device reset can cut a frame it was sending. Once the line has been quiet for the timeout, drop the cut
            // frame, or the rebooted device's bytes (boot text, `rebooted`) are read as the rest of it. Checked only
            // when the link is found empty, so a stalled main loop never cuts a frame still waiting to be read. Serial
            // only: a device on TCP that resets closes the connection, and Wi-Fi can pause inside one frame.
            if (rxPtr && link->isSerial() && Throttle::hasElapsed(lastRxMs, PARTIAL_FRAME_TIMEOUT_MS)) {
                LOG_WARN("Transparent radio: %s cut a frame off after %u bytes; dropped", link->describe().c_str(),
                         (unsigned)rxPtr);
                rxPtr = 0;
            }
            break;
        }
        lastRxMs = Time::getMillis();
        for (int i = 0; i < n && link->isOpen(); i++)
            parseByte(buf[i]);
    }
    return true;
}

// The same framing state machine as StreamAPI, mirrored for the other end of the link.
void TransparentRadio::parseByte(uint8_t c)
{
    const size_t ptr = rxPtr++;
    rxBuf[ptr] = c;
    if (ptr == 0) {
        if (c != FRAME_START1) {
            rxPtr = 0;
            if (state == State::Ready) {
                bootTextBytes++;
                bootTextAtMs = Time::getMillis();
            }
        }
    } else if (ptr == 1) {
        if (c != FRAME_START2)
            rxPtr = (c == FRAME_START1) ? 1 : 0;
    } else if (ptr >= FRAME_HEADER_LEN - 1) {
        const uint32_t len = (rxBuf[2] << 8) | rxBuf[3];
        if (ptr == FRAME_HEADER_LEN - 1 && len > MAX_TO_FROM_RADIO_SIZE) {
            rxPtr = 0;
            return;
        }
        if (ptr + 1 >= len + FRAME_HEADER_LEN) {
            rxPtr = 0;
            fromRadio = meshtastic_FromRadio_init_zero;
            if (pb_decode_from_bytes(rxBuf + FRAME_HEADER_LEN, len, &meshtastic_FromRadio_msg, &fromRadio))
                handleFromRadio();
            else
                LOG_WARN("Transparent radio: undecodable FromRadio (%u bytes)", (unsigned)len);
        }
    }
}

void TransparentRadio::handleFromRadio()
{
    bootTextBytes = 0; // the device is talking frames, so any text before this was not a reboot
    switch (fromRadio.which_payload_variant) {
    case meshtastic_FromRadio_my_info_tag:
        if (revalidating &&
            (fromRadio.my_info.my_node_num != deviceNodeNum || fromRadio.my_info.reboot_count != deviceRebootCount)) {
            LOG_INFO("Transparent radio: %s rebooted or was swapped without saying so; handshaking again",
                     link->describe().c_str());
            beginHandshake(); // the rest of this dump is the new device's and completes the handshake
        }
        deviceNodeNum = fromRadio.my_info.my_node_num;
        deviceRebootCount = fromRadio.my_info.reboot_count;
        break;
    case meshtastic_FromRadio_metadata_tag:
        deviceFirmwareTooOld = !firmwareSupportsTransparentMode(fromRadio.metadata.firmware_version);
        break;
    case meshtastic_FromRadio_lockdown_status_tag:
        // A locked device drops an unauthenticated client's admin traffic and mesh packets alike.
        deviceLocked = fromRadio.lockdown_status.state == meshtastic_LockdownStatus_State_LOCKED ||
                       fromRadio.lockdown_status.state == meshtastic_LockdownStatus_State_UNLOCK_FAILED;
        if (deviceLocked && (state == State::Pushing || state == State::Ready))
            pushConfig(); // reports it and backs off
        break;
    case meshtastic_FromRadio_config_tag:
        if (fromRadio.config.which_payload_variant == meshtastic_Config_lora_tag) {
            deviceLora = fromRadio.config.payload_variant.lora;
            haveDeviceLora = true;
        }
        break;
    case meshtastic_FromRadio_config_complete_id_tag:
        if (state == State::Configuring && fromRadio.config_complete_id == SPECIAL_NONCE_ONLY_CONFIG)
            pushConfig();
        else if (revalidating && fromRadio.config_complete_id == SPECIAL_NONCE_ONLY_CONFIG) {
            revalidating = false; // the same device: check again after the interval
            setState(State::Ready);
        }
        break;
    case meshtastic_FromRadio_queueStatus_tag:
        deviceQueueFree = fromRadio.queueStatus.free;
        if (fromRadio.queueStatus.res != ERRNO_OK && fromRadio.queueStatus.mesh_packet_id)
            LOG_WARN("Transparent radio: device refused 0x%08x, result %d", fromRadio.queueStatus.mesh_packet_id,
                     fromRadio.queueStatus.res);
        break;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    case meshtastic_FromRadio_transparent_response_tag: {
        const meshtastic_TransparentResponse &r = fromRadio.transparent_response;
        if (state != State::Ready)
            break;
        if (r.which_payload_variant == meshtastic_TransparentResponse_placement_tag)
            handlePlacement(r.placement);
        else if (r.which_payload_variant == meshtastic_TransparentResponse_transmit_result_tag)
            handleTransmitResult(r.transmit_result);
        else if (r.which_payload_variant == meshtastic_TransparentResponse_receive_tag && r.receive.has_packet &&
                 r.receive.packet.which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
            const bool known = paths == Paths::Placed && r.receive.generation == pathsGeneration && r.receive.has_path_id;
            deliverReceived(r.receive.packet, known ? r.receive.path_id : RADIO_PATH_INVALID_ID, r.receive.airtime_ms);
        }
        break;
    }
#endif
    case meshtastic_FromRadio_rebooted_tag:
        LOG_INFO("Transparent radio: %s rebooted", link->describe().c_str());
        startHandshake();
        break;
    case meshtastic_FromRadio_packet_tag: {
        const meshtastic_MeshPacket &p = fromRadio.packet;
        if (p.which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
            if (state == State::Ready) // before that the device may still be a normal node, relaying on its own
                deliverReceived(p);
        } else if (p.decoded.portnum == meshtastic_PortNum_ADMIN_APP) {
            handleAdminReply(p);
        } else if (p.decoded.portnum == meshtastic_PortNum_TELEMETRY_APP) {
            handleDeviceTelemetry(p);
        }
        break;
    }
    default:
        break;
    }
}

/// Tell the client, not just the log: meshtasticd kept the settings the device would not take, so nothing is on air.
void TransparentRadio::notifyRefusal(const char *difference)
{
    if (refusalNotified || !service)
        return;
    meshtastic_ClientNotification *cn = clientNotificationPool.allocZeroed();
    if (!cn)
        return;
    cn->level = meshtastic_LogRecord_Level_WARNING;
    if (deviceLora.region != pushedLora.region) {
        cn->type = meshtastic_ClientNotification_NotificationType_LORA_REGION_UNSUPPORTED_BY_RADIO;
        snprintf(cn->message, sizeof(cn->message), "Transparent radio %s did not take region %s", link->describe().c_str(),
                 getRegion(pushedLora.region)->name);
    } else {
        snprintf(cn->message, sizeof(cn->message), "Transparent radio %s did not take the LoRa settings (%s differs)",
                 link->describe().c_str(), difference);
    }
    service->sendClientNotification(cn);
    refusalNotified = true;
}

meshtastic_Config_LoRaConfig TransparentRadio::desiredLoraConfig() const
{
    meshtastic_Config_LoRaConfig lora = config.lora;
    lora.transparent_mode = true;
    // The device's AdminModule rewrites these when out of range; match it, or the read-back never agrees.
    lora.coding_rate = clampCodingRate(lora.coding_rate);
    lora.spread_factor = clampSpreadFactor(lora.spread_factor);
    if (!lora.use_preset)
        lora.bandwidth = clampBandwidthCode(lora.bandwidth);
    // The slot comes from the primary channel name, and the device's name is not ours: pin the slot we resolved.
    if (!lora.override_frequency)
        lora.channel_num = savedChannelNum + 1;
    // Calibration and front-end settings describe the device's hardware, not this node's.
    lora.frequency_offset = deviceLora.frequency_offset;
    lora.sx126x_rx_boosted_gain = deviceLora.sx126x_rx_boosted_gain;
    lora.pa_fan_disabled = deviceLora.pa_fan_disabled;
    lora.fem_lna_mode = deviceLora.fem_lna_mode;
    lora.serial_hal_only = deviceLora.serial_hal_only;
    return lora;
}

void TransparentRadio::pushConfig()
{
    if (!deviceNodeNum) {
        LOG_WARN("Transparent radio: %s sent no node number; waiting to retry", link->describe().c_str());
        return; // the handshake timeout asks again
    }
    if (deviceFirmwareTooOld) {
        LOG_ERROR("Transparent radio: %s runs firmware older than %u.%u.%u, which has no transparent mode",
                  link->describe().c_str(), MIN_FIRMWARE[0], MIN_FIRMWARE[1], MIN_FIRMWARE[2]);
        link->close();
        setState(State::Unsupported);
        return;
    }
    if (deviceLocked) {
        LOG_ERROR("Transparent radio: %s is locked, and meshtasticd can't unlock it; unlock it or turn lockdown off",
                  link->describe().c_str());
        setState(State::Refused);
        return;
    }
    if (!haveDeviceLora) {
        // Without it we would overwrite the device's own calibration fields with ours.
        LOG_WARN("Transparent radio: %s sent no LoRa config; waiting to retry", link->describe().c_str());
        return; // the handshake timeout asks again
    }
    if (config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
        if (state != State::WaitingForRegion)
            LOG_WARN("Transparent radio: no LoRa region set, so %s is left as it is", link->describe().c_str());
        setState(State::WaitingForRegion);
        return;
    }

    const meshtastic_Config_LoRaConfig want = desiredLoraConfig();
    // While Pushing, deviceLora is the config before that push, which the device may no longer be on.
    if (state != State::Pushing && deviceLora.transparent_mode && !firstRfDifference(want, deviceLora, true)) {
        setState(State::Ready);
        LOG_INFO("Transparent radio: %s ready", link->describe().c_str());
        return;
    }

    meshtastic_AdminMessage set = meshtastic_AdminMessage_init_zero;
    set.which_payload_variant = meshtastic_AdminMessage_set_config_tag;
    set.set_config.which_payload_variant = meshtastic_Config_lora_tag;
    set.set_config.payload_variant.lora = want;
    if (!sendAdmin(set, false))
        return;
    pushedLora = want;
    meshtastic_AdminMessage get = meshtastic_AdminMessage_init_zero;
    get.which_payload_variant = meshtastic_AdminMessage_get_config_request_tag;
    get.get_config_request = meshtastic_AdminMessage_ConfigType_LORA_CONFIG;
    setState(State::Pushing);
    sendAdmin(get, true, &verifyRequestId);
}

void TransparentRadio::handleAdminReply(const meshtastic_MeshPacket &p)
{
    if (state != State::Pushing || (verifyRequestId && p.decoded.request_id != verifyRequestId))
        return;
    meshtastic_AdminMessage admin = meshtastic_AdminMessage_init_zero;
    if (!pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_AdminMessage_msg, &admin) ||
        admin.which_payload_variant != meshtastic_AdminMessage_get_config_response_tag ||
        admin.get_config_response.which_payload_variant != meshtastic_Config_lora_tag)
        return;

    deviceLora = admin.get_config_response.payload_variant.lora;
    haveDeviceLora = true;
    // A device that rejects a LoRa config restores its old one whole, transparent_mode included, so check the radio
    // settings first: only a device that took them and still reads transparent_mode false lacks the feature.
    if (const char *difference = firstRfDifference(pushedLora, deviceLora, false)) {
        LOG_WARN("Transparent radio: %s did not take our LoRa settings (%s differs); retrying in %u min or on the next "
                 "config change",
                 link->describe().c_str(), difference, (unsigned)(REFUSED_RETRY_MS / 60000));
        notifyRefusal(difference);
        setState(State::Refused);
        return;
    }
    if (!deviceLora.transparent_mode) {
        LOG_ERROR("Transparent radio: %s kept transparent_mode off; its firmware predates transparent mode",
                  link->describe().c_str());
        link->close();
        setState(State::Unsupported);
        return;
    }
    setState(State::Ready);
    LOG_INFO("Transparent radio: %s ready", link->describe().c_str());
}

/// The device's local stats carry both airtime percentages and its receive/transmit counters. Until it answers,
/// its unsolicited DeviceMetrics (about once a minute, while its queue to us is empty) serve the same purpose.
void TransparentRadio::handleDeviceTelemetry(const meshtastic_MeshPacket &p)
{
    // Only the confirmed device's own telemetry: it decodes nothing it hears, and before Ready it may still be a normal node.
    if (state != State::Ready || p.from != deviceNodeNum)
        return;
    meshtastic_Telemetry t = meshtastic_Telemetry_init_zero;
    if (!pb_decode_from_bytes(p.decoded.payload.bytes, p.decoded.payload.size, &meshtastic_Telemetry_msg, &t))
        return;
    if (t.which_variant == meshtastic_Telemetry_local_stats_tag) {
        const meshtastic_LocalStats &s = t.variant.local_stats;
        if (airTime)
            airTime->reportRadioUtilization(s.channel_utilization, s.air_util_tx);
        LOG_DEBUG("Transparent radio: device stats ch_util=%.2f air_util_tx=%.2f rx=%u rx_bad=%u tx=%u tx_dropped=%u "
                  "noise_floor=%d",
                  s.channel_utilization, s.air_util_tx, s.num_packets_rx, s.num_packets_rx_bad, s.num_packets_tx,
                  (unsigned)s.num_tx_dropped, (int)s.noise_floor);
    } else if (t.which_variant == meshtastic_Telemetry_device_metrics_tag) {
        const meshtastic_DeviceMetrics &m = t.variant.device_metrics;
        if (!m.has_channel_utilization || !m.has_air_util_tx)
            return;
        if (airTime)
            airTime->reportRadioUtilization(m.channel_utilization, m.air_util_tx);
        LOG_DEBUG("Transparent radio: device metrics ch_util=%.2f air_util_tx=%.2f", m.channel_utilization, m.air_util_tx);
    }
}

bool TransparentRadio::requestDeviceStats()
{
    lastStatsPollMs = Time::getMillis();
    meshtastic_Telemetry request = meshtastic_Telemetry_init_zero;
    request.which_variant = meshtastic_Telemetry_local_stats_tag;
    return sendToDevice(meshtastic_PortNum_TELEMETRY_APP, &meshtastic_Telemetry_msg, &request, true);
}

bool TransparentRadio::sendAdmin(const meshtastic_AdminMessage &msg, bool wantResponse, PacketId *idOut)
{
    return sendToDevice(meshtastic_PortNum_ADMIN_APP, &meshtastic_AdminMessage_msg, &msg, wantResponse, idOut);
}

bool TransparentRadio::sendToDevice(meshtastic_PortNum port, const pb_msgdesc_t *fields, const void *msg, bool wantResponse,
                                    PacketId *idOut)
{
    toRadio = meshtastic_ToRadio_init_zero;
    toRadio.which_payload_variant = meshtastic_ToRadio_packet_tag;
    meshtastic_MeshPacket &p = toRadio.packet;
    p.to = deviceNodeNum;
    p.id = generatePacketId();
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = port;
    p.decoded.want_response = wantResponse;
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), fields, msg);
    if (idOut)
        *idOut = p.id;
    return writeToRadio();
}

bool TransparentRadio::sendHeartbeat()
{
    toRadio = meshtastic_ToRadio_init_zero;
    toRadio.which_payload_variant = meshtastic_ToRadio_heartbeat_tag; // nonce 0: a plain keepalive
    return writeToRadio();
}

bool TransparentRadio::writeToRadio()
{
    const size_t len = pb_encode_to_bytes(txFrame + FRAME_HEADER_LEN, MAX_TO_FROM_RADIO_SIZE, &meshtastic_ToRadio_msg, &toRadio);
    if (len == 0) {
        LOG_ERROR("Transparent radio: ToRadio encode failed");
        return false;
    }
    txFrame[0] = FRAME_START1;
    txFrame[1] = FRAME_START2;
    txFrame[2] = (len >> 8) & 0xff;
    txFrame[3] = len & 0xff;
    if (!link->write(txFrame, FRAME_HEADER_LEN + len)) {
        linkLost();
        return false;
    }
    lastWriteMs = Time::getMillis();
    return true;
}

bool TransparentRadio::forward(const meshtastic_MeshPacket *p)
{
    toRadio = meshtastic_ToRadio_init_zero;
    toRadio.which_payload_variant = meshtastic_ToRadio_packet_tag;
    fillFrame(toRadio.packet, *p);
    return writeToRadio();
}

/// What the radio header carries, plus the ciphertext; local bookkeeping (rx metadata, tx_after) stays here.
void TransparentRadio::fillFrame(meshtastic_MeshPacket &out, const meshtastic_MeshPacket &p)
{
    out.from = p.from;
    out.to = p.to;
    out.id = p.id;
    out.channel = p.channel;
    out.hop_limit = p.hop_limit > HOP_MAX ? HOP_RELIABLE : p.hop_limit; // as encodeRadioBuffer() does for a local chip
    out.hop_start = p.hop_start & HOP_MAX;
    out.want_ack = p.want_ack;
    out.via_mqtt = p.via_mqtt;
    out.next_hop = p.next_hop;
    out.relay_node = p.relay_node;
    out.priority = p.priority;
    out.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    out.encrypted = p.encrypted;
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
/// Keep the device on our current paths. Ready only.
void TransparentRadio::servicePaths()
{
    if (inFlight.token && Throttle::hasElapsed(inFlight.sinceMs, TX_RESULT_TIMEOUT_MS)) {
        LOG_WARN("Transparent radio: no result for 0x%08x, counting it as sent", inFlight.id);
        finishInFlight(true, inFlight.airtimeMs);
    }
    if (sidebandsPending && nodeDB) {
        bool busy = false;
        if (nodeDB->applyCommittedRadioConfig(nullptr, &busy) || !busy)
            sidebandsPending = false; // else a frame still holds the old paths: next time round
        return;
    }
    if (paths == Paths::Unsupported)
        return;
    if (paths == Paths::Asked && pathsTable == radioPathService.generation()) {
        if (!Throttle::hasElapsed(pathsAskedMs, PATHS_ANSWER_TIMEOUT_MS))
            return;
        if (pathsAsks >= PATHS_ASK_TRIES) {
            giveUpPaths("it did not answer; its firmware may not have them");
            return;
        }
    } else if (pathsTable == radioPathService.generation()) {
        return;
    } else {
        pathsAsks = 0;
        pathsRefused = 0;
        // Automatic sidebands start from one path: asking is how we learn that the device can hear more
        if (paths == Paths::Off && radioPathService.publishedPathCount() < 2 && !RADIO_PATHS_AUTO_SIDEBANDS)
            return;
    }
    askForPaths();
}

void TransparentRadio::askForPaths()
{
    RadioPath rows[MAX_RADIO_PATHS];
    PathRef refs[MAX_RADIO_PATHS];
    const uint8_t count = radioPathService.copyPublishedPaths(rows, refs, MAX_RADIO_PATHS);
    if (!count)
        return;
    toRadio = meshtastic_ToRadio_init_zero;
    toRadio.which_payload_variant = meshtastic_ToRadio_transparent_request_tag;
    toRadio.transparent_request.which_payload_variant = meshtastic_TransparentRequest_set_paths_tag;
    meshtastic_TransparentRequest_SetPaths &req = toRadio.transparent_request.set_paths;
    pathsGeneration = req.generation = generatePacketId();
    for (uint8_t i = 0; i < count && req.paths_count < pathsLimit; i++)
        if (!(pathsRefused & (1u << i)))
            req.paths[req.paths_count++] = toTransparentPath(rows[i], i, true);
    pathsSent = req.paths_count;
    pathsTable = radioPathService.generation();
    pathsAsks++;
    pathsAskedMs = Time::getMillis();
    paths = Paths::Asked;
    writeToRadio();
}

void TransparentRadio::giveUpPaths(const char *why)
{
    LOG_WARN("Transparent radio: %s stays on one path: %s", link->describe().c_str(), why);
    paths = Paths::Unsupported;
    pathsUsable = 1;
    const PathRef home = radioPathService.refFor(0);
    radioPathService.noteReceivePlacedPaths(&home, 1);
#if RADIO_PATHS_AUTO_SIDEBANDS
    if (radioPathService.hearsSeveralSfs()) { // the device before this one did
        radioPathService.noteRemoteDetectors(1);
        sidebandsPending = true;
    }
#endif
}

void TransparentRadio::handlePlacement(const meshtastic_TransparentPlacement &placement)
{
    if (placement.generation != pathsGeneration || (paths != Paths::Asked && paths != Paths::Placed))
        return; // for paths we have replaced since
    if (pathsTable != radioPathService.generation())
        return; // ours have just changed: servicePaths() sends the new ones
    if (!placement.accepted) {
        uint8_t refused = 0;
        for (pb_size_t i = 0; i < placement.paths_count; i++)
            if (placement.paths[i].status == meshtastic_TransparentPlacement_Status_INVALID &&
                placement.paths[i].id < MAX_RADIO_PATHS)
                refused |= (uint8_t)(1u << placement.paths[i].id);
        const bool tooMany = placement.max_paths && placement.max_paths < pathsSent;
        if ((refused & 1u) || !(tooMany || (refused & ~pathsRefused))) {
            giveUpPaths("it refused ours");
            return;
        }
        if (tooMany)
            pathsLimit = placement.max_paths;
        else
            LOG_WARN("Transparent radio: %s can't use paths 0x%02x", link->describe().c_str(), refused);
        pathsRefused |= tooMany ? 0 : refused;
        askForPaths(); // without them
        return;
    }
    PathRef listening[MAX_RADIO_PATHS];
    uint8_t listeningCount = 0;
    pathsUsable = 0;
    for (pb_size_t i = 0; i < placement.paths_count; i++) {
        const uint8_t id = placement.paths[i].id;
        if (id >= MAX_RADIO_PATHS || placement.paths[i].status == meshtastic_TransparentPlacement_Status_INVALID)
            continue;
        pathsUsable |= (uint8_t)(1u << id);
        if (placement.paths[i].status == meshtastic_TransparentPlacement_Status_LISTENING)
            listening[listeningCount++] = radioPathService.refFor(id);
    }
    paths = Paths::Placed;
    radioPathService.noteReceivePlacedPaths(listening, listeningCount);
    LOG_INFO("Transparent radio: %s has %u paths, listening on %u", link->describe().c_str(), (unsigned)placement.paths_count,
             (unsigned)listeningCount);
#if RADIO_PATHS_AUTO_SIDEBANDS
    const bool several = radioPathService.hearsSeveralSfs();
    radioPathService.noteRemoteDetectors(placement.max_listening);
    sidebandsPending = several != radioPathService.hearsSeveralSfs();
#endif
}

bool TransparentRadio::transmitOnPath(const meshtastic_MeshPacket *p, const PathRef &path)
{
    toRadio = meshtastic_ToRadio_init_zero;
    toRadio.which_payload_variant = meshtastic_ToRadio_transparent_request_tag;
    toRadio.transparent_request.which_payload_variant = meshtastic_TransparentRequest_transmit_tag;
    meshtastic_TransparentRequest_Transmit &tx = toRadio.transparent_request.transmit;
    tx.generation = pathsGeneration;
    tx.path_id = path.id;
    tx.token = generatePacketId();
    tx.has_packet = true;
    fillFrame(tx.packet, *p);
    const uint32_t token = tx.token;
    if (!writeToRadio())
        return false;
    inFlight.token = token;
    inFlight.sinceMs = Time::getMillis();
    inFlight.airtimeMs = radioPathService.txPacketTimeMsec(*this, *p);
    inFlight.from = p->from;
    inFlight.to = p->to;
    inFlight.id = p->id;
    inFlight.path = path;
    return true;
}

void TransparentRadio::handleTransmitResult(const meshtastic_TransparentTransmitResult &result)
{
    if (!inFlight.token || result.token != inFlight.token)
        return; // given up on earlier, and already counted
    const bool onAir = result.status == meshtastic_TransparentTransmitResult_Status_SENT ||
                       result.status == meshtastic_TransparentTransmitResult_Status_UNCERTAIN;
    if (result.status == meshtastic_TransparentTransmitResult_Status_REFUSED) {
        LOG_WARN("Transparent radio: device refused 0x%08x", inFlight.id);
        if (paths == Paths::Placed && result.generation == pathsGeneration &&
            Throttle::hasElapsed(pathsAskedMs, REVALIDATE_INTERVAL_MS))
            pathsTable = 0; // it may have lost our paths: send them again
    }
    finishInFlight(onAir, result.airtime_ms ? result.airtime_ms : inFlight.airtimeMs);
}

void TransparentRadio::finishInFlight(bool onAir, uint32_t airtimeMs)
{
    inFlight.token = 0;
    if (onAir) {
        txGood++;
        if (airTime)
            airTime->logAirtime(TX_LOG, airtimeMs);
    } else {
        txDrop++;
    }
}

bool TransparentRadio::isInFlight(NodeNum from, PacketId id, const PathRef *path) const
{
    return inFlight.token && inFlight.from == from && inFlight.id == id && (!path || inFlight.path == *path);
}

/// Ask the device to drop the frame it holds. True if it is this one; its result tells whether that came in time.
bool TransparentRadio::cancelInFlight(NodeNum from, PacketId id, NodeNum to, const PathRef *path)
{
    if (!isInFlight(from, id, path) || (to && inFlight.to != to))
        return false;
    toRadio = meshtastic_ToRadio_init_zero;
    toRadio.which_payload_variant = meshtastic_ToRadio_transparent_request_tag;
    toRadio.transparent_request.which_payload_variant = meshtastic_TransparentRequest_cancel_tag;
    toRadio.transparent_request.cancel = inFlight.token;
    writeToRadio();
    return true;
}
#endif

void TransparentRadio::deliverReceived(const meshtastic_MeshPacket &p, uint8_t pathId, uint32_t reportedAirtimeMs)
{
    meshtastic_MeshPacket *mp = packetPool.allocCopy(p);
    if (!mp)
        return;
    mp->rx_time = 0; // the router stamps our own arrival time
    mp->has_rx_time = false;
    rxGood++;
#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
    const uint32_t airtimeMs = reportedAirtimeMs ? reportedAirtimeMs : RadioInterface::getPacketTime(mp, true);
    if (airTime)
        airTime->logAirtime(RX_LOG, airtimeMs);
    printPacket("Lora RX", mp);
    RxStatus status;
    status.airtimeMs = airtimeMs;
    status.detectorValid = pathId != RADIO_PATH_INVALID_ID; // else unknown: never attribute it to the home path
    status.detector = pathId;
    deliverToReceiver(mp, RadioPathHooks::captureRx(*this, status));
#else
    if (airTime)
        airTime->logAirtime(RX_LOG, RadioInterface::getPacketTime(mp, true));
    printPacket("Lora RX", mp);
    deliverToReceiver(mp);
#endif
}

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
bool TransparentRadio::scheduledFrontCurrent() const
{
    meshtastic_MeshPacket front;
    return scheduledValid && txQueue.frontSnapshot(front) && sameScheduledPacket(front, scheduledSnapshot);
}

void TransparentRadio::scheduleTx()
{
    meshtastic_MeshPacket p;
    if (!txQueue.frontSnapshot(p)) {
        scheduledValid = false;
        return;
    }
    scheduledSnapshot = p;
    scheduledValid = true;
    const uint32_t now = Time::getMillis();
    uint32_t delay;
    if (p.tx_after)
        delay = Throttle::deadlinePassedAt(now, p.tx_after) ? 0 : p.tx_after - now;
    else if (p.rx_snr == 0 && p.rx_rssi == 0) // generated here
        delay = getTxDelayMsec();
    else // a relay: SNR-weighted, so the best-placed relayer goes first and the rest can cancel
        delay = getTxDelayMsecWeighted(&p);
    const uint32_t busy = (txBusySet && !Throttle::deadlinePassedAt(now, txBusyUntilMs)) ? txBusyUntilMs - now : 0;
    // An explicit tx_after is a deadline of its own, so it overlaps the busy time rather than following it.
    txDueMs = p.tx_after ? now + std::max(busy, delay) : now + busy + delay;
}
#else
void TransparentRadio::scheduleTx()
{
    meshtastic_MeshPacket *p = txQueue.getFront();
    scheduledPacket = p;
    if (!p)
        return;
    const uint32_t now = Time::getMillis();
    uint32_t delay;
    if (p->tx_after)
        delay = Throttle::deadlinePassedAt(now, p->tx_after) ? 0 : p->tx_after - now;
    else if (p->rx_snr == 0 && p->rx_rssi == 0) // generated here
        delay = getTxDelayMsec();
    else // a relay: SNR-weighted, so the best-placed relayer goes first and the rest can cancel
        delay = getTxDelayMsecWeighted(p);
    const uint32_t busy = (txBusySet && !Throttle::deadlinePassedAt(now, txBusyUntilMs)) ? txBusyUntilMs - now : 0;
    // An explicit tx_after is a deadline of its own, so it overlaps the busy time rather than following it.
    txDueMs = p->tx_after ? now + std::max(busy, delay) : now + busy + delay;
}
#endif

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)
void TransparentRadio::serviceTxQueue()
{
    if (!scheduledFrontCurrent()) // cancelled, replaced or newly queued since we last looked
        scheduleTx();
    if (!scheduledValid)
        return;
    const uint32_t now = Time::getMillis();
    if (!Throttle::deadlinePassedAt(now, txDueMs))
        return;
    if (state == State::Ready && (paths == Paths::Asked || inFlight.token))
        return; // the device is being set up, or still has the frame before
    if (state == State::Ready && deviceQueueFree == 0) {
        txDueMs = now + POLL_INTERVAL_MS; // the device sends a QueueStatus when space frees up
        return;
    }

    meshtastic_MeshPacket *p = txQueue.dequeue();
    if (!p) {
        scheduledValid = false;
        return;
    }
    scheduledValid = false;
    if (state != State::Ready) {
        LOG_DEBUG_RADIO("Transparent radio: drop 0x%08x, device not ready", p->id);
        txDrop++;
    } else if (p->which_payload_variant != meshtastic_MeshPacket_encrypted_tag) {
        LOG_WARN("Transparent radio: drop 0x%08x, not encrypted", p->id);
        txDrop++;
    } else {
        PacketContext ctx;
        const PacketContextLookup lookup = packetPool.lookupPacketContext(p, ctx);
        if (lookup == PacketContextLookup::NotPool) {
            LOG_WARN("Transparent radio: drop 0x%08x with non-pool path context", p->id);
            txDrop++;
            releaseFrame(p);
            scheduleTx();
            return;
        }
        const bool bound = lookup == PacketContextLookup::Present && (ctx.flags & PACKET_CONTEXT_BOUND) && ctx.path.valid();
        const PathRef home = radioPathService.refFor(0);
        const PathRef path = bound ? ctx.path : home;
        if (bound && !radioPathService.validatePacketContext(ctx)) {
            LOG_WARN("Transparent radio: drop 0x%08x, its path is gone or it is too late", p->id);
            txDrop++;
        } else if (paths == Paths::Placed) {
            if ((pathsUsable & (1u << path.id)) && transmitOnPath(p, path))
                printPacket("Sent via transparent radio", p); // counted when its result comes
            else
                txDrop++;
        } else if (path != home && radioPathService.publishedPathCount() > 1) {
            LOG_WARN("Transparent radio: drop 0x%08x, the device is on one path", p->id);
            txDrop++;
        } else if (forward(p)) {
            const uint32_t airtimeMs = RadioInterface::getPacketTime(p);
            if (airTime)
                airTime->logAirtime(TX_LOG, airtimeMs);
            txBusyUntilMs = now + airtimeMs;
            txBusySet = true;
            txGood++;
            if (deviceQueueFree > 0)
                deviceQueueFree--;
            printPacket("Sent via transparent radio", p);
        } else {
            txDrop++;
        }
    }
    releaseFrame(p);
    scheduleTx();
}
#else
void TransparentRadio::serviceTxQueue()
{
    if (txQueue.getFront() != scheduledPacket) // cancelled, replaced or newly queued since we last looked
        scheduleTx();
    if (!scheduledPacket)
        return;
    const uint32_t now = Time::getMillis();
    if (!Throttle::deadlinePassedAt(now, txDueMs))
        return;
    if (state == State::Ready && deviceQueueFree == 0) {
        txDueMs = now + POLL_INTERVAL_MS; // the device sends a QueueStatus when space frees up
        return;
    }

    meshtastic_MeshPacket *p = txQueue.dequeue();
    if (state != State::Ready) {
        LOG_DEBUG_RADIO("Transparent radio: drop 0x%08x, device not ready", p->id);
        txDrop++;
    } else if (p->which_payload_variant != meshtastic_MeshPacket_encrypted_tag) {
        LOG_WARN("Transparent radio: drop 0x%08x, not encrypted", p->id);
        txDrop++;
    } else {
        bool nonLocalPhy = false;
#if !MESHTASTIC_EXCLUDE_RADIO_PATHS
        PacketContext ctx;
        const PacketContextLookup lookup = packetPool.lookupPacketContext(p, ctx);
        if (lookup == PacketContextLookup::NotPool) {
            LOG_WARN("Transparent radio: drop 0x%08x with non-pool path context", p->id);
            txDrop++;
            releaseFrame(p);
            scheduleTx();
            return;
        }
        if (lookup == PacketContextLookup::Present && (ctx.flags & PACKET_CONTEXT_BOUND) && ctx.path.valid() &&
            !(ctx.path == radioPathService.refFor(0)))
            nonLocalPhy = true;
#else
        if (MeshBeaconModule::hasTargetRadioSettings(p))
            nonLocalPhy = true;
#endif
        if (nonLocalPhy) {
            LOG_WARN("Transparent radio: drop 0x%08x, it needs its own radio settings, which the device can't switch per packet",
                     p->id);
            txDrop++;
        } else if (forward(p)) {
            const uint32_t airtimeMs = RadioInterface::getPacketTime(p);
            if (airTime)
                airTime->logAirtime(TX_LOG, airtimeMs);
            txBusyUntilMs = now + airtimeMs;
            txBusySet = true;
            txGood++;
            if (deviceQueueFree > 0)
                deviceQueueFree--;
            printPacket("Sent via transparent radio", p);
        } else {
            txDrop++;
        }
    }
    releaseFrame(p);
    scheduleTx();
}
#endif

#endif
