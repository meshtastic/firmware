#pragma once
#ifdef ARCH_PORTDUINO
#if __has_include(<libwebsockets.h>)
#include <libwebsockets.h>
#ifdef LWS_ROLE_WS

#define HAS_PI_WEBSOCKET_API 1

/// Serve the PhoneAPI at /api/v1/ws: one ToRadio or FromRadio protobuf per binary message.
/// Call once, before the context is serviced.
void initPiWebSocketAPI(struct lws_context *context);

/// The WebSocket half of the server's protocol callback. slot is the connection's pointer for this half,
/// NULL for the reasons that have no connection.
int piWebSocketCallback(struct lws *wsi, enum lws_callback_reasons reason, void **slot, void *in, size_t len);

#endif
#endif
#endif
