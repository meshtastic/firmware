#pragma once

#include "MeshTypes.h"
#include "Observer.h"
#include "concurrency/Lock.h"
#include "mesh/generated/meshtastic/mesh.pb.h"

#if !MESHTASTIC_EXCLUDE_RX_REPORTS
/**
 * Streams what the radio hears to the client connections that asked for it (ToRadio.rx_report_subscription): an RxReport
 * per received copy, repeats included, and traceroutes addressed to other nodes as MeshPackets. Each client keeps its own
 * cursor into shared rings, so a slow client loses its oldest entries and nothing else waits on it.
 */
class RxReportStream
{
  public:
#if ARCH_PORTDUINO
    static constexpr size_t REPORT_SLOTS = 64;
    static constexpr size_t TRACEROUTE_SLOTS = 8;
#else
    static constexpr size_t REPORT_SLOTS = 8;
    static constexpr size_t TRACEROUTE_SLOTS = 2;
#endif
    static constexpr size_t MAX_CLIENTS = 4;
    static constexpr size_t NOTE_SLOTS = 4; // divides 256, so the uint8_t ring index wraps cleanly
    static constexpr uint32_t NOTE_MAX_AGE_MS = 5000;
    /// ready's only value; PhoneAPI::onNotify also hears fromNum, xmodem packet numbers and ScreenMirror::FRAME_WAKE.
    static constexpr uint32_t WAKE = UINT32_MAX - 1;

    /// Apply a client's subscription, replacing its previous one; false when every client slot is taken.
    bool subscribe(const void *client, const meshtastic_RxReportSubscription &sub);
    /// Forget a client; its connection closed.
    void release(const void *client);
    bool active() const { return reportClients > 0 || tracerouteClients > 0; }

    /// The coding rate (x of 4/x, 0 unknown) and airtime the radio measured for a LoRa copy, for observe() to attach.
    void noteLoraRx(const meshtastic_MeshPacket *p, uint8_t codingRate, uint32_t airtimeMs);
    /// One copy as received, ahead of duplicate filtering; repeat when that packet is already in the history.
    void observe(const meshtastic_MeshPacket &p, bool repeat, NodeNum ourNode);

    bool hasFor(const void *client);
    /// Fill out with the client's next traceroute or report; false when it has none.
    bool nextFor(const void *client, meshtastic_FromRadio &out);

    Observable<uint32_t> ready;

  private:
    struct Client {
        const void *who;
        bool reports, traceroutes;
        uint32_t reportCursor, tracerouteCursor;
    };
    struct Note {
        const meshtastic_MeshPacket *packet;
        uint32_t from, id, notedAtMs, airtimeMs;
        uint8_t codingRate;
    };

    Client *findLocked(const void *client, bool claim);
    void recountLocked();
    void takeNoteLocked(const meshtastic_MeshPacket &p, meshtastic_RxReport &r);

    concurrency::Lock lock;
    volatile uint8_t reportClients = 0, tracerouteClients = 0;
    Client clients[MAX_CLIENTS] = {};
    Note notes[NOTE_SLOTS] = {}; // a ring; noteHead counts notes written
    uint8_t noteHead = 0;
    meshtastic_RxReport reports[REPORT_SLOTS] = {};
    uint32_t reportHead = 0; // reports pushed so far; the newest is at (reportHead - 1) % REPORT_SLOTS
    meshtastic_MeshPacket *traceroutes[TRACEROUTE_SLOTS] = {};
    uint32_t tracerouteHead = 0;
};
#else
// Compiled out to fit small flash: the call sites stay and do nothing, and subscriptions are refused.
class RxReportStream
{
  public:
    static constexpr uint32_t WAKE = UINT32_MAX - 1;
    bool subscribe(const void *, const meshtastic_RxReportSubscription &) { return false; }
    void release(const void *) {}
    bool active() const { return false; }
    void noteLoraRx(const meshtastic_MeshPacket *, uint8_t, uint32_t) {}
    void observe(const meshtastic_MeshPacket &, bool, NodeNum) {}
    bool hasFor(const void *) { return false; }
    bool nextFor(const void *, meshtastic_FromRadio &) { return false; }
    Observable<uint32_t> ready;
};
#endif

extern RxReportStream rxReports;
