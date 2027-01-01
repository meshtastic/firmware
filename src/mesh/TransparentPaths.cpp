#include "TransparentPaths.h"

#if !(MESHTASTIC_EXCLUDE_RADIO_PATHS) && !(MESHTASTIC_EXCLUDE_RADIO_PATHS_TRANSPARENT)

#include "MeshRadio.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "PacketPool.h"
#include "RadioInterface.h"
#include "RadioListenSet.h"
#include "Router.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "concurrency/LockGuard.h"
#include "detect/LoRaRadioType.h"
#include <algorithm>
#include <cmath>
#include <iterator>

using Result = meshtastic_TransparentTransmitResult_Status;
using PlaceStatus = meshtastic_TransparentPlacement_Status;

TransparentPaths transparentPaths;

namespace
{
constexpr uint8_t MAX_ATTEMPTS = 8;
constexpr uint8_t MAX_RESULTS = 16;
constexpr uint8_t MAX_HEARD = 8;
constexpr uint32_t PLACE_RETRY_MS = 3000;           // a frame on the air holds the old paths until it ends
constexpr uint32_t ATTEMPT_LIFETIME_MS = 60 * 1000; // a frame still waiting for a clear channel by then is of no use
constexpr uint8_t NO_PATH = 0xff;

/// A bandwidth a LoRa chip can be set to. The radio driver only finds out by failing, which turns the radio off.
bool knownBandwidth(uint32_t hz)
{
    static constexpr uint32_t known[] = {7800,   10400,  15600,  20800,  31250,  41700,   62500,  125000,
                                         203125, 250000, 406250, 500000, 812500, 1000000, 1625000};
    return std::find(std::begin(known), std::end(known), hz) != std::end(known);
}

/// The client's path in this device's terms, or false if this radio or region does not allow it.
bool fromTransparentPath(const meshtastic_TransparentPath &in, const RadioPath &lead, RadioPath &out)
{
    const RegionInfo *region = getRegion(in.region);
    RadioInterface *iface = router ? router->getRadioIface() : nullptr;
    if (region->code != in.region || region->code == meshtastic_Config_LoRaConfig_RegionCode_UNSET || !iface)
        return false;
#ifdef REGULATORY_LORA_REGIONCODE
    if (region->code != REGULATORY_LORA_REGIONCODE)
        return false;
#endif
    if (region->profile->licensedOnly && !devicestate.owner.is_licensed)
        return false;
    if (region->wideLora ? !iface->wideLora() : !iface->supportsSubGhz())
        return false;
    const float mhz = in.frequency / 1e6f, khz = in.bandwidth / 1e3f;
    if (!knownBandwidth(in.bandwidth) || mhz - khz / 2000 < region->freqStart - 1e-3f ||
        mhz + khz / 2000 > region->freqEnd + 1e-3f)
        return false;
    if (in.spread_factor < LORA_SF_MIN || in.spread_factor > LORA_SF_MAX || in.coding_rate < LORA_CR_MIN ||
        in.coding_rate > LORA_CR_MAX || in.sync_word > 0xff || in.preamble_length < 6)
        return false;

    out = lead; // front end, frequency offset and header settings are this device's
    out.region = region->code;
    out.frequencyMHz = mhz + lead.frequencyOffsetMHz;
    out.bandwidthKHz = khz;
    out.slot = RADIO_PATH_SLOT_OVERRIDE;
    out.spreadFactor = in.spread_factor;
    out.codingRate = in.coding_rate;
    out.syncWord = in.sync_word;
    out.preambleLength = in.preamble_length;
    out.usePreset = false;
    out.flags &= (uint16_t)~(RADIO_PATH_FLAG_LDRO | RADIO_PATH_FLAG_WIDE_LORA);
    if (radioPathLdroEnabled(out.spreadFactor, khz))
        out.flags |= RADIO_PATH_FLAG_LDRO;
    if (region->wideLora)
        out.flags |= RADIO_PATH_FLAG_WIDE_LORA;
    out.nominalPower = in.tx_power;
    out.power = in.tx_power;
    if (out.power == 0 || (out.power > region->powerLimit && !devicestate.owner.is_licensed))
        out.power = region->powerLimit;
    if (out.power == 0)
        out.power = 17;
    return true;
}

bool sameChannel(const RadioPath &a, const RadioPath &b)
{
    return std::fabs(a.frequencyMHz - b.frequencyMHz) < 1e-3f && std::fabs(a.bandwidthKHz - b.bandwidthKHz) < 0.5f;
}
} // namespace

meshtastic_TransparentPath toTransparentPath(const RadioPath &path, uint8_t id, bool receive)
{
    meshtastic_TransparentPath out = meshtastic_TransparentPath_init_zero;
    out.id = id;
    out.region = path.region;
    out.frequency = (uint32_t)std::lround((double)(path.frequencyMHz - path.frequencyOffsetMHz) * 1e6);
    out.bandwidth = (uint32_t)std::lround((double)path.bandwidthKHz * 1e3);
    out.spread_factor = path.spreadFactor;
    out.coding_rate = path.codingRate;
    out.sync_word = path.syncWord;
    out.preamble_length = path.preambleLength;
    out.tx_power = path.power;
    out.receive = receive;
    return out;
}

struct TransparentPaths::State {
    struct Attempt {
        uint32_t token = 0; // 0: free
        uint32_t airtimeMs = 0;
        NodeNum from = 0;
        PacketId id = 0;
        PathRef path;
        bool queued = false; // handed to the radio, so missing from its queue means gone
    };
    struct Heard {
        meshtastic_MeshPacket *packet = nullptr;
        uint32_t airtimeMs = 0;
        uint8_t pathId = NO_PATH;
    };

    const void *client = nullptr;
    uint32_t generation = 0; // 0: no paths placed
    uint8_t count = 0;
    uint8_t ids[MAX_RADIO_PATHS] = {}; // our path number to the client's

    bool requested = false;
    uint32_t requestedAtMs = 0;
    meshtastic_TransparentRequest_SetPaths request = meshtastic_TransparentRequest_SetPaths_init_zero;

    bool placementReady = false;
    meshtastic_TransparentPlacement placement = meshtastic_TransparentPlacement_init_zero;

    Attempt attempts[MAX_ATTEMPTS];
    meshtastic_TransparentTransmitResult results[MAX_RESULTS] = {};
    uint8_t resultHead = 0, resultCount = 0;
    Heard heard[MAX_HEARD];
    uint8_t heardHead = 0, heardCount = 0;

    void dropHeard()
    {
        for (; heardCount; heardCount--, heardHead = (heardHead + 1) % MAX_HEARD)
            packetPool.release(heard[heardHead].packet);
    }
};

TransparentPaths::TransparentPaths() = default;
TransparentPaths::~TransparentPaths() = default;

void TransparentPaths::handleRequest(const void *client, const meshtastic_TransparentRequest &request)
{
    switch (request.which_payload_variant) {
    case meshtastic_TransparentRequest_set_paths_tag: {
        concurrency::LockGuard guard(&lock);
        if (!state)
            state.reset(new State());
        state->client = client;
        state->request = request.set_paths;
        state->requested = true; // the radio is reprogrammed from the main loop, never from a client's task
        state->requestedAtMs = Time::getMillis();
        state->placementReady = false;
        break;
    }
    case meshtastic_TransparentRequest_transmit_tag:
        transmit(client, request.transmit);
        break;
    case meshtastic_TransparentRequest_cancel_tag:
        cancel(client, request.cancel);
        break;
    default:
        break;
    }
}

void TransparentPaths::clientGone(const void *client)
{
    concurrency::LockGuard guard(&lock);
    if (!state || state->client != client)
        return;
    state->client = nullptr; // loop() takes the paths down
    state->requested = false;
    state->placementReady = false;
    state->resultCount = 0;
    state->dropHeard();
}

bool TransparentPaths::hasResponse(const void *client)
{
    concurrency::LockGuard guard(&lock);
    return state && state->client == client && (state->placementReady || state->resultCount || state->heardCount);
}

bool TransparentPaths::takeResponse(const void *client, meshtastic_TransparentResponse &out)
{
    concurrency::LockGuard guard(&lock);
    if (!state || state->client != client)
        return false;
    State &s = *state;
    if (s.placementReady) {
        out.which_payload_variant = meshtastic_TransparentResponse_placement_tag;
        out.placement = s.placement;
        s.placementReady = false;
    } else if (s.resultCount) { // before frames heard, so an ACK never overtakes the result of what it answers
        out.which_payload_variant = meshtastic_TransparentResponse_transmit_result_tag;
        out.transmit_result = s.results[s.resultHead];
        s.resultHead = (s.resultHead + 1) % MAX_RESULTS;
        s.resultCount--;
    } else if (s.heardCount) {
        State::Heard &h = s.heard[s.heardHead];
        out.which_payload_variant = meshtastic_TransparentResponse_receive_tag;
        out.receive.generation = s.generation;
        out.receive.has_path_id = h.pathId != NO_PATH;
        out.receive.path_id = out.receive.has_path_id ? h.pathId : 0;
        out.receive.airtime_ms = h.airtimeMs;
        out.receive.has_packet = true;
        out.receive.packet = *h.packet;
        packetPool.release(h.packet);
        s.heardHead = (s.heardHead + 1) % MAX_HEARD;
        s.heardCount--;
    } else {
        return false;
    }
    return true;
}

bool TransparentPaths::deliver(meshtastic_MeshPacket *p)
{
    const RxContext rx = radioPathService.rxContextFor(p);
    concurrency::LockGuard guard(&lock);
    if (!state || !state->client || !state->generation)
        return false;
    State &s = *state;
    uint8_t pathId = NO_PATH;
    if (rxContextIsValid(rx) && radioPathService.isLive(rx.path) && rx.path.id < s.count)
        pathId = s.ids[rx.path.id];
    else if (radioPathService.singlePath())
        pathId = s.ids[0]; // with one detector there is nothing to tell apart
    const uint32_t airtimeMs = rx.airtimeMs ? rx.airtimeMs : router->getRadioIface()->getPacketTime(p, true);
    radioPathService.releasePacket(p); // a frame waiting for a slow client must not hold the paths in use
    if (s.heardCount == MAX_HEARD) {
        LOG_WARN("Transparent: client is slow, drop oldest frame");
        packetPool.release(s.heard[s.heardHead].packet);
        s.heardHead = (s.heardHead + 1) % MAX_HEARD;
        s.heardCount--;
    }
    State::Heard &h = s.heard[(s.heardHead + s.heardCount++) % MAX_HEARD];
    h.packet = p;
    h.pathId = pathId;
    h.airtimeMs = airtimeMs;
    if (service)
        service->nudgeFromNum();
    return true;
}

/// Caller holds the lock.
void TransparentPaths::report(uint32_t generation, uint32_t token, Result status, uint32_t airtimeMs)
{
    State &s = *state;
    if (s.resultCount == MAX_RESULTS) {
        s.resultHead = (s.resultHead + 1) % MAX_RESULTS;
        s.resultCount--;
    }
    meshtastic_TransparentTransmitResult &r = s.results[(s.resultHead + s.resultCount++) % MAX_RESULTS];
    r = meshtastic_TransparentTransmitResult_init_zero;
    r.generation = generation;
    r.token = token;
    r.status = status;
    r.airtime_ms = airtimeMs;
    if (service)
        service->nudgeFromNum();
}

void TransparentPaths::transmit(const void *client, const meshtastic_TransparentRequest_Transmit &request)
{
    const meshtastic_MeshPacket &in = request.packet;
    meshtastic_MeshPacket *p = nullptr;
    State::Attempt *attempt = nullptr;
    {
        concurrency::LockGuard guard(&lock);
        if (!state || state->client != client)
            return; // never set paths, so it expects no answers
        State &s = *state;
        uint8_t row = NO_PATH;
        for (uint8_t i = 0; i < s.count; i++)
            if (s.ids[i] == request.path_id)
                row = i;
        for (auto &a : s.attempts)
            if (!a.token && !attempt)
                attempt = &a;
        const bool valid = s.generation && request.generation == s.generation && row != NO_PATH && attempt && request.token &&
                           request.has_packet && in.which_payload_variant == meshtastic_MeshPacket_encrypted_tag && in.from &&
                           in.hop_limit <= HOP_MAX && in.hop_start <= HOP_MAX;
        if (valid)
            p = packetPool.allocCopy(in);
        if (!p) {
            report(request.generation, request.token, meshtastic_TransparentTransmitResult_Status_REFUSED, 0);
            return;
        }
        p->tx_after = 0; // local scheduling hints, as in MeshService::handleTransparentToRadio()
        p->rx_snr = 0;
        p->rx_rssi = 0;
        p->has_rx_rssi = false;
        const PathRef path = radioPathService.refFor(row);
        // The expiry also marks the frame as one to retune for, on a radio that listens on one path
        if (!radioPathService.bindPacket(p, path, RADIO_PATH_CHANNEL_INVALID, -1, 0xff,
                                         Time::timerEndsAtMillis(ATTEMPT_LIFETIME_MS))) {
            packetPool.release(p);
            report(request.generation, request.token, meshtastic_TransparentTransmitResult_Status_REFUSED, 0);
            return;
        }
        attempt->queued = false;
        attempt->token = request.token;
        attempt->from = in.from;
        attempt->id = in.id;
        attempt->path = path;
        attempt->airtimeMs = radioPathService.txPacketTimeMsec(*router->getRadioIface(), *p);
    }
    // Outside the lock: the radio may finish with the packet, and report it, before this returns
    const ErrorCode res = router->sendTransparent(p);
    concurrency::LockGuard guard(&lock);
    if (attempt->token != request.token)
        return; // already reported
    attempt->queued = res == ERRNO_OK;
    if (res != ERRNO_OK) {
        attempt->token = 0;
        report(request.generation, request.token, meshtastic_TransparentTransmitResult_Status_REFUSED, 0);
    }
}

void TransparentPaths::cancel(const void *client, uint32_t token)
{
    State::Attempt found;
    {
        concurrency::LockGuard guard(&lock);
        if (!state || state->client != client || !token)
            return;
        for (const auto &a : state->attempts)
            if (a.token == token)
                found = a;
    }
    if (!found.token || !router->getRadioIface()->cancelSendingOnPath(found.from, found.id, found.path))
        return; // on the air or already done: its own result says so
    concurrency::LockGuard guard(&lock);
    for (auto &a : state->attempts)
        if (a.token == token) {
            a.token = 0;
            report(state->generation, token, meshtastic_TransparentTransmitResult_Status_CANCELLED, 0);
        }
}

void TransparentPaths::noteTxFinished(const meshtastic_MeshPacket &p, TxOutcome outcome)
{
    if (outcome == TxOutcome::Deferred || !state)
        return;
    PacketContext ctx;
    if (packetPool.lookupPacketContext(&p, ctx) != PacketContextLookup::Present)
        return;
    concurrency::LockGuard guard(&lock);
    for (auto &a : state->attempts) {
        if (!a.token || a.from != p.from || a.id != p.id || a.path != ctx.path)
            continue;
        const Result status = outcome == TxOutcome::Sent      ? meshtastic_TransparentTransmitResult_Status_SENT
                              : outcome == TxOutcome::Aborted ? meshtastic_TransparentTransmitResult_Status_UNCERTAIN
                                                              : meshtastic_TransparentTransmitResult_Status_NOT_SENT;
        report(state->generation, a.token, status, outcome == TxOutcome::Dropped ? 0 : a.airtimeMs);
        a.token = 0;
        return;
    }
}

void TransparentPaths::loop()
{
    if (!state)
        return;
    bool ended;
    {
        concurrency::LockGuard guard(&lock);
        State &s = *state;
        ended = s.generation && (!s.client || !config.lora.transparent_mode || !radioPathService.clientPathsApply());
        if (!ended && !s.requested) {
            // Frames the TX queue dropped, evicted or drained never reach noteTxFinished()
            RadioInterface *iface = router->getRadioIface();
            for (auto &a : s.attempts)
                if (a.token && a.queued && !iface->findInTxQueueOnPath(a.from, a.id, a.path) &&
                    !radioPathService.txAttemptActiveOn(a.path)) {
                    report(s.generation, a.token, meshtastic_TransparentTransmitResult_Status_NOT_SENT, 0);
                    a.token = 0;
                }
            return;
        }
    }
    if (ended)
        endSession();
    if (state->requested)
        place();
}

void TransparentPaths::endSession()
{
    LOG_INFO("Transparent: client paths ended");
    {
        concurrency::LockGuard guard(&lock);
        state->generation = 0;
        state->count = 0;
        state->dropHeard();
        for (auto &a : state->attempts)
            a.token = 0;
    }
    radioPathService.setClientPaths(nullptr, 0, 0);
    if (nodeDB)
        nodeDB->applyCommittedRadioConfig();
}

void TransparentPaths::place()
{
    meshtastic_TransparentRequest_SetPaths req;
    uint32_t requestedAtMs;
    {
        concurrency::LockGuard guard(&lock);
        req = state->request;
        requestedAtMs = state->requestedAtMs;
    }

    meshtastic_TransparentPlacement placement = meshtastic_TransparentPlacement_init_zero;
    placement.generation = req.generation;
    placement.max_paths = MAX_RADIO_PATHS;
    placement.max_listening = radioType == LR2021_RADIO ? LR2021_MAX_DETECTORS : 1;
    placement.paths_count = req.paths_count;

    RadioPath paths[MAX_RADIO_PATHS];
    RadioPath lead;
    uint8_t transmitOnly = 0;
    bool ok = req.generation && config.lora.transparent_mode && req.paths_count > 0 && req.paths_count <= MAX_RADIO_PATHS &&
              radioPathService.resolve(radioPathService.refFor(0), lead);
    for (uint8_t i = 0; i < req.paths_count; i++) {
        placement.paths[i].id = req.paths[i].id;
        bool valid = false;
        if (i < MAX_RADIO_PATHS && ok) {
            valid = fromTransparentPath(req.paths[i], lead, paths[i]);
            if (i == 0) { // the LoRa config decides path 0, so the two must agree
                valid = valid && req.paths[0].id == 0 && sameChannel(paths[0], lead) &&
                        paths[0].spreadFactor == lead.spreadFactor && paths[0].codingRate == lead.codingRate;
                paths[0] = lead;
            }
            for (uint8_t j = 0; j < i; j++)
                valid = valid && req.paths[j].id != req.paths[i].id;
            if (!req.paths[i].receive)
                transmitOnly |= (uint8_t)(1u << i);
        }
        placement.paths[i].status =
            valid ? meshtastic_TransparentPlacement_Status_TRANSMIT_ONLY : meshtastic_TransparentPlacement_Status_INVALID;
    }
    for (uint8_t i = 0; i < req.paths_count; i++)
        ok = ok && placement.paths[i].status != meshtastic_TransparentPlacement_Status_INVALID;

    if (ok) {
        bool busy = false;
        radioPathService.setClientPaths(paths, req.paths_count, transmitOnly);
        ok = nodeDB->applyCommittedRadioConfig(nullptr, &busy);
        if (!ok && busy && !Throttle::hasElapsed(requestedAtMs, PLACE_RETRY_MS))
            return; // try again on the next loop
        if (!ok) {
            LOG_WARN("Transparent: can't place the client's paths, back to one");
            radioPathService.setClientPaths(nullptr, 0, 0);
            nodeDB->applyCommittedRadioConfig();
        }
    }

    uint8_t listening = 0;
    for (uint8_t i = 0; ok && i < req.paths_count; i++)
        listening += radioPathService.pathReceives(radioPathService.refFor(i));
    for (uint8_t i = 0; ok && i < req.paths_count; i++) {
        PlaceStatus &status = placement.paths[i].status;
        if (radioPathService.pathReceives(radioPathService.refFor(i)))
            status = meshtastic_TransparentPlacement_Status_LISTENING;
        else if (req.paths[i].receive)
            status = sameChannel(paths[i], lead) && listening >= placement.max_listening
                         ? meshtastic_TransparentPlacement_Status_NO_FREE_DETECTOR
                         : meshtastic_TransparentPlacement_Status_CANNOT_LISTEN_TOGETHER;
    }
    placement.accepted = ok;
    LOG_INFO("Transparent: client paths %s, %u set, %u listening", ok ? "placed" : "refused", (unsigned)req.paths_count,
             (unsigned)listening);

    concurrency::LockGuard guard(&lock);
    State &s = *state;
    if (s.request.generation != req.generation)
        return; // the client has asked again meanwhile
    s.requested = false;
    // Whatever was queued on the old paths went with them
    for (auto &a : s.attempts)
        if (a.token && !(ok && radioPathService.isLive(a.path))) {
            report(s.generation, a.token, meshtastic_TransparentTransmitResult_Status_NOT_SENT, 0);
            a.token = 0;
        }
    s.generation = ok ? req.generation : 0;
    s.count = ok ? req.paths_count : 0;
    for (uint8_t i = 0; i < s.count; i++)
        s.ids[i] = req.paths[i].id;
    s.placement = placement;
    s.placementReady = true;
    if (service)
        service->nudgeFromNum();
}

#endif
