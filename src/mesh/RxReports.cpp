#include "RxReports.h"

#include "CryptoEngine.h"
#include "RadioInterface.h"
#include "Router.h"
#include "Throttle.h"
#include "UptimeClock.h"

RxReportStream rxReports;

#if !MESHTASTIC_EXCLUDE_RX_REPORTS

static bool isLora(meshtastic_MeshPacket_TransportMechanism t)
{
    return t >= meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA &&
           t <= meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA_ALT3;
}

RxReportStream::Client *RxReportStream::findLocked(const void *client, bool claim)
{
    Client *empty = nullptr;
    for (Client &c : clients) {
        if (c.who == client)
            return &c;
        if (!c.who && !empty)
            empty = &c;
    }
    if (claim && empty) {
        *empty = {};
        empty->who = client;
        return empty;
    }
    return nullptr;
}

void RxReportStream::recountLocked()
{
    uint8_t r = 0, t = 0;
    for (const Client &c : clients) {
        r += c.who && c.reports;
        t += c.who && c.traceroutes;
    }
    reportClients = r;
    tracerouteClients = t;
    if (!t) {
        for (meshtastic_MeshPacket *&p : traceroutes) {
            if (p)
                packetPool.release(p); // nobody is left to read them
            p = nullptr;
        }
    }
}

bool RxReportStream::subscribe(const void *client, const meshtastic_RxReportSubscription &sub)
{
    concurrency::LockGuard g(&lock);
    const bool wants = sub.rx_reports || sub.overheard_traceroutes;
    Client *c = findLocked(client, wants);
    if (!c)
        return !wants;
    if (!wants) {
        *c = {};
    } else {
        // Each stream starts at what arrives next, not at what earlier clients left in the rings
        if (sub.rx_reports && !c->reports)
            c->reportCursor = reportHead;
        if (sub.overheard_traceroutes && !c->traceroutes)
            c->tracerouteCursor = tracerouteHead;
        c->reports = sub.rx_reports;
        c->traceroutes = sub.overheard_traceroutes;
    }
    recountLocked();
    return true;
}

void RxReportStream::release(const void *client)
{
    concurrency::LockGuard g(&lock);
    if (Client *c = findLocked(client, false)) {
        *c = {};
        recountLocked();
    }
}

void RxReportStream::noteLoraRx(const meshtastic_MeshPacket *p, uint8_t codingRate, uint32_t airtimeMs)
{
    if (!reportClients)
        return;
    concurrency::LockGuard g(&lock);
    notes[noteHead++ % NOTE_SLOTS] = {p, p->from, p->id, Time::getMillis(), airtimeMs, codingRate};
}

void RxReportStream::takeNoteLocked(const meshtastic_MeshPacket &p, meshtastic_RxReport &r)
{
    // Newest first: a pool slot reused after a drop leaves an older note under the same key
    for (uint8_t i = 1; i <= NOTE_SLOTS; i++) {
        Note &n = notes[(uint8_t)(noteHead - i) % NOTE_SLOTS];
        if (n.packet != &p || n.from != p.from || n.id != p.id)
            continue;
        // A note left by a packet dropped before observe() must not lend its values to a later one in that pool slot
        if (Throttle::isWithinTimespanMs(n.notedAtMs, NOTE_MAX_AGE_MS)) {
            r.coding_rate = n.codingRate;
            r.airtime_ms = n.airtimeMs;
        }
        n.packet = nullptr;
        return;
    }
}

void RxReportStream::observe(const meshtastic_MeshPacket &p, bool repeat, NodeNum ourNode)
{
    if (!active())
        return;

    meshtastic_RxReport r = meshtastic_RxReport_init_zero;
    r.from = p.from;
    r.to = p.to;
    r.id = p.id;
    r.rx_uptime_ms = Time::getMillis();
    r.rx_snr = p.rx_snr;
    r.has_rx_rssi = p.has_rx_rssi;
    r.rx_rssi = p.rx_rssi;
    r.hop_start = p.hop_start;
    r.hop_limit = p.hop_limit;
    r.relay_node = p.relay_node;
    r.next_hop = p.next_hop;
    r.want_ack = p.want_ack;
    r.via_mqtt = p.via_mqtt;
    r.transport_mechanism = p.transport_mechanism;
    r.repeat = repeat;

    meshtastic_Data data;
    ChannelIndex chIndex = p.channel; // a packet that arrived decoded already carries its index
    if (p.which_payload_variant == meshtastic_MeshPacket_encrypted_tag) {
        r.channel = p.channel; // the hash, until something decodes it
        r.size = p.encrypted.size + (isLora(p.transport_mechanism) ? MESHTASTIC_HEADER_LENGTH : 0);
        ChannelDecodeResult result;
        {
            concurrency::LockGuard g(cryptLock);
            result = decodeWithChannelKeys(p, data, chIndex, true);
        }
        r.decode_state = result == ChannelDecodeResult::DECODED       ? meshtastic_RxReport_DecodeState_DECODED
                         : result == ChannelDecodeResult::NOT_DECODED ? meshtastic_RxReport_DecodeState_DECODE_FAILED
                                                                      : meshtastic_RxReport_DecodeState_NO_CHANNEL;
    } else {
        data = p.decoded; // arrived decoded (MQTT, UDP): no header hash or air size to report
        r.decode_state = meshtastic_RxReport_DecodeState_DECODED;
    }
    const bool decoded = r.decode_state == meshtastic_RxReport_DecodeState_DECODED;
    if (decoded) {
        r.portnum = data.portnum;
        r.request_id = data.request_id;
        r.has_channel_index = true;
        r.channel_index = chIndex;
    }

    // A copy before it is ours to change: a relay appends itself after this, and the client wants the route as heard
    meshtastic_MeshPacket *traceroute = nullptr;
    if (tracerouteClients && decoded && data.portnum == meshtastic_PortNum_TRACEROUTE_APP && p.to != ourNode) {
        traceroute = packetPool.allocCopy(p, 0);
        if (traceroute) {
            traceroute->decoded = data;
            traceroute->which_payload_variant = meshtastic_MeshPacket_decoded_tag;
            traceroute->channel = chIndex; // a decoded MeshPacket carries the channel index, not the hash
        }
    }

    {
        concurrency::LockGuard g(&lock);
        if (isLora(p.transport_mechanism))
            takeNoteLocked(p, r);
        if (reportClients) {
            r.seq = reportHead + 1; // every client reads every report, so a gap in seq is what it lost
            reports[reportHead++ % REPORT_SLOTS] = r;
        }
        if (traceroute && tracerouteClients) {
            meshtastic_MeshPacket *&slot = traceroutes[tracerouteHead++ % TRACEROUTE_SLOTS];
            if (slot)
                packetPool.release(slot);
            slot = traceroute;
            traceroute = nullptr;
        }
    }
    if (traceroute)
        packetPool.release(traceroute); // the last traceroute client left meanwhile
    ready.notifyObservers(WAKE);
}

bool RxReportStream::hasFor(const void *client)
{
    concurrency::LockGuard g(&lock);
    const Client *c = findLocked(client, false);
    return c && ((c->reports && c->reportCursor != reportHead) || (c->traceroutes && c->tracerouteCursor != tracerouteHead));
}

bool RxReportStream::nextFor(const void *client, meshtastic_FromRadio &out)
{
    concurrency::LockGuard g(&lock);
    Client *c = findLocked(client, false);
    if (!c)
        return false;
    if (c->traceroutes && c->tracerouteCursor != tracerouteHead) {
        // A client that fell a whole ring behind resumes at the oldest entry still held
        if (tracerouteHead - c->tracerouteCursor > TRACEROUTE_SLOTS)
            c->tracerouteCursor = tracerouteHead - TRACEROUTE_SLOTS;
        const meshtastic_MeshPacket *p = traceroutes[c->tracerouteCursor++ % TRACEROUTE_SLOTS];
        if (p) {
            out.which_payload_variant = meshtastic_FromRadio_packet_tag;
            out.packet = *p;
            return true;
        }
    }
    if (c->reports && c->reportCursor != reportHead) {
        if (reportHead - c->reportCursor > REPORT_SLOTS)
            c->reportCursor = reportHead - REPORT_SLOTS;
        out.which_payload_variant = meshtastic_FromRadio_rx_report_tag;
        out.rx_report = reports[c->reportCursor++ % REPORT_SLOTS];
        return true;
    }
    return false;
}
#endif
