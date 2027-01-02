#ifdef ARCH_PORTDUINO
#if __has_include(<libwebsockets.h>)
// First, in its own block so the include sorter keeps it there: configuration.h supplies the
// variant defines mesh-pb-constants.h needs (portduino resolves MAX_NUM_NODES at runtime).
#include "configuration.h"

#include "PiWebSocketAPI.h"

#ifdef HAS_PI_WEBSOCKET_API
#include "PhoneAPI.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "concurrency/OSThread.h"
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

static constexpr uint32_t WS_IDLE_TIMEOUT_MS = 15 * 60 * 1000UL;
// One drain slice: a longer one starves loop() during a NodeDB dump.
static constexpr uint32_t WS_WRITE_BUDGET_MS = 100;
static constexpr int32_t WS_ATTACHED_INTERVAL_MS = 50;
static constexpr int32_t WS_DETACHED_INTERVAL_MS = 500;
static constexpr size_t WS_MAX_INBOUND = 32;
// FromRadio messages waiting for the socket. The main loop stops draining the PhoneAPI at this many.
static constexpr size_t WS_MAX_OUTBOUND = 64;

// Close codes, the same on the ESP32 route. 4001 tells a client it was replaced, so it can
// choose not to reconnect and take the slot straight back.
static constexpr uint16_t WS_CLOSE_NORMAL = 1000;
static constexpr uint16_t WS_CLOSE_TOO_BIG = 1009;
static constexpr uint16_t WS_CLOSE_REPLACED = 4001;

// libwebsockets runs its callbacks on the server's service thread. They only move bytes across
// this lock; the PhoneAPI itself stays on the main loop.
static std::mutex wsLock;
static bool wsAttached;
static std::deque<std::string> wsInbound;
// Each message behind LWS_PRE bytes of headroom, as lws_write() wants it.
static std::deque<std::vector<uint8_t>> wsOutbound;
// Set by the main loop to have the attached client closed with this code.
static uint16_t wsCloseCode;
// Moves whenever the attached client does, so the main loop can tell one client's session from the next.
static uint32_t wsGeneration;

static struct lws_context *wsContext;

// The rest is the service thread's alone.
struct WsConnection {
    std::string partial;    // a message still arriving
    uint16_t closeCode = 0; // close with this code at the next chance to write
};
static struct lws *wsClient;
static WsConnection *wsClientConnection;

static void setClient(struct lws *wsi, WsConnection *connection)
{
    wsClient = wsi;
    wsClientConnection = connection;
    std::lock_guard<std::mutex> guard(wsLock);
    wsAttached = wsi != nullptr;
    wsInbound.clear();
    wsOutbound.clear();
    wsCloseCode = 0;
    wsGeneration++;
}

int piWebSocketCallback(struct lws *wsi, enum lws_callback_reasons reason, void **slot, void *in, size_t len)
{
    WsConnection *connection = slot ? static_cast<WsConnection *>(*slot) : nullptr;

    switch (reason) {
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
        // No subprotocol is spoken here, and libwebsockets would accept one with its protocol's name.
        if (lws_hdr_total_length(wsi, WSI_TOKEN_PROTOCOL) > 0)
            return -1;
        char uri[32];
        return lws_hdr_copy(wsi, uri, sizeof(uri), WSI_TOKEN_GET_URI) > 0 && strcmp(uri, "/api/v1/ws") == 0 ? 0 : -1;
    }

    case LWS_CALLBACK_ESTABLISHED:
        connection = new WsConnection();
        *slot = connection;
        // A newer client takes the slot, as a new TCP client does.
        if (wsClient) {
            wsClientConnection->closeCode = WS_CLOSE_REPLACED;
            lws_callback_on_writable(wsClient);
        }
        setClient(wsi, connection);
        return 0;

    case LWS_CALLBACK_RECEIVE:
        if (wsi != wsClient || !connection || !lws_frame_is_binary(wsi))
            return 0;
        if (connection->partial.size() + len > MAX_TO_FROM_RADIO_SIZE) {
            lws_close_reason(wsi, static_cast<enum lws_close_status>(WS_CLOSE_TOO_BIG), NULL, 0);
            return -1;
        }
        connection->partial.append(static_cast<const char *>(in), len);
        if (!lws_is_final_fragment(wsi) || lws_remaining_packet_payload(wsi))
            return 0;
        if (!connection->partial.empty()) {
            std::lock_guard<std::mutex> guard(wsLock);
            if (wsInbound.size() < WS_MAX_INBOUND)
                wsInbound.push_back(std::move(connection->partial));
        }
        connection->partial.clear();
        return 0;

    case LWS_CALLBACK_SERVER_WRITEABLE: {
        if (!connection)
            return 0;
        std::vector<uint8_t> message;
        bool more = false;
        if (wsi == wsClient) {
            std::lock_guard<std::mutex> guard(wsLock);
            if (wsCloseCode) {
                connection->closeCode = wsCloseCode;
            } else if (!wsOutbound.empty()) {
                message = std::move(wsOutbound.front());
                wsOutbound.pop_front();
                more = !wsOutbound.empty();
            }
        }
        if (connection->closeCode) {
            lws_close_reason(wsi, static_cast<enum lws_close_status>(connection->closeCode), NULL, 0);
            return -1;
        }
        if (message.size() > LWS_PRE && lws_write(wsi, message.data() + LWS_PRE, message.size() - LWS_PRE, LWS_WRITE_BINARY) < 0)
            return -1;
        if (more)
            lws_callback_on_writable(wsi);
        return 0;
    }

    case LWS_CALLBACK_CLOSED:
        if (wsi == wsClient)
            setClient(nullptr, nullptr);
        delete connection;
        if (slot)
            *slot = nullptr;
        return 0;

    // The main loop's lws_cancel_service(): it has queued a message or asked for a close.
    case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
        if (!wsClient)
            return 0;
        bool pending;
        {
            std::lock_guard<std::mutex> guard(wsLock);
            pending = wsCloseCode || !wsOutbound.empty();
        }
        if (pending)
            lws_callback_on_writable(wsClient);
        return 0;
    }

    default:
        return 0;
    }
}

class PiWebSocketAPI : public PhoneAPI, private concurrency::OSThread
{
  public:
    PiWebSocketAPI() : concurrency::OSThread("WebSocketAPI") { api_type = TYPE_HTTP; }

    bool checkIsConnected() override { return true; }

  protected:
    void onNowHasData(uint32_t fromRadioNum) override { setIntervalFromNow(0); }

    int32_t runOnce() override;

  private:
    uint32_t servedGeneration = 0;
};

int32_t PiWebSocketAPI::runOnce()
{
    std::deque<std::string> inbound;
    uint32_t generation;
    bool attached;
    {
        std::lock_guard<std::mutex> guard(wsLock);
        inbound.swap(wsInbound);
        generation = wsGeneration;
        attached = wsAttached;
    }
    if (generation != servedGeneration) {
        LOG_INFO("WebSocket API client %s", attached ? "connected" : "disconnected");
        servedGeneration = generation;
        close();
        lastContactMsec = Time::skipZero(Time::getMillis());
    }
    for (const std::string &message : inbound)
        handleToRadio((const uint8_t *)message.data(), message.size());
    if (!attached)
        return WS_DETACHED_INTERVAL_MS;

    if (Throttle::hasElapsed(lastContactMsec, WS_IDLE_TIMEOUT_MS)) {
        LOG_WARN("WebSocket API client idle, closing");
        {
            std::lock_guard<std::mutex> guard(wsLock);
            // The state above belongs to the client seen at the snapshot. A different one is left alone.
            if (wsGeneration == generation)
                wsCloseCode = WS_CLOSE_NORMAL;
        }
        lws_cancel_service(wsContext);
        return WS_ATTACHED_INTERVAL_MS;
    }

    int32_t next = 1;
    bool queued = false;
    const uint32_t started = Time::getMillis();
    while (Throttle::isWithinTimespanMs(started, WS_WRITE_BUDGET_MS)) {
        {
            std::lock_guard<std::mutex> guard(wsLock);
            if (wsGeneration != generation)
                break;
            if (wsOutbound.size() >= WS_MAX_OUTBOUND) {
                next = WS_ATTACHED_INTERVAL_MS;
                break;
            }
        }
        std::vector<uint8_t> message(LWS_PRE + MAX_TO_FROM_RADIO_SIZE);
        const size_t len = getFromRadio(message.data() + LWS_PRE);
        if (len == 0) {
            next = WS_ATTACHED_INTERVAL_MS;
            break;
        }
        message.resize(LWS_PRE + len);
        std::lock_guard<std::mutex> guard(wsLock);
        // A client that left meanwhile takes its message with it.
        if (wsGeneration == generation) {
            wsOutbound.push_back(std::move(message));
            queued = true;
        }
    }
    if (queued)
        lws_cancel_service(wsContext);
    return next;
}

void initPiWebSocketAPI(struct lws_context *context)
{
    static PiWebSocketAPI *api;
    if (!api)
        api = new PiWebSocketAPI();
    wsContext = context;
}

#endif
#endif
#endif
