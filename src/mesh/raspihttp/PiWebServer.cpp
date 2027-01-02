/*
Adds a WebServer and WebService callbacks to meshtastic via the Portduino/native target (Linux and
macOS). The WebServer & Webservices run in a real host thread beside the Portduino threading
emulation. It replaces the complete ESP32 Webserver libs including generation of SSL certificates,
because those libs use ESP-specific details that can't be emulated.

The WebServices adapt to the two major phoneapi functions "handleAPIv1FromRadio,handleAPIv1ToRadio"
The WebServer just adds basic support to deliver WebContent, so it can be used to
deliver the WebGui defined by the WebClient Project.

Steps to get it running:

Linux (apt):
1.) Add these libs to the compile and target machine:

    sudo apt update && \
        apt -y install openssl libssl-dev libsdl2-dev \
                     libwebsockets-dev

macOS (Homebrew):
1.) Install prerequisites via Homebrew:

    brew install libwebsockets openssl@3

    The PlatformIO env (native-macos) picks up compiler/linker flags via
    `pkg-config`. In particular, OpenSSL needs `pkg-config --cflags --libs openssl@3`
    so both the Homebrew include path and linker flags are provided; libwebsockets
    is also resolved via `pkg-config`.

2.) Configure the root directory of the web Content in the config.yaml file.
    The following tags should be included and set at your needs

    Example entry in the config.yaml
    Webserver:
        Port: 9001 # Port for Webserver & Webservices
        RootPath: /home/marc/web # Root Dir of WebServer

3.) Checkout the web project
    https://github.com/meshtastic/web.git

    Build it and copy the content of the folder web/dist/* to the folder you did set as "RootPath"

!!!The WebServer should not be used as production system or exposed to the Internet. Its a raw basic version!!!

Author: Marc Philipp Hammermann
mail:   marchammermann@googlemail.com

*/
// Mirrors the guard in PiWebServer.h - see comment there. macOS Homebrew
// provides libwebsockets; Linux pulls it via apt. Either way, this
// translation unit only compiles when the headers are present.
#ifdef ARCH_PORTDUINO
#if __has_include(<libwebsockets.h>)
// First, in its own block so the include sorter keeps it there: configuration.h supplies the
// variant defines mesh-pb-constants.h needs (portduino resolves MAX_NUM_NODES at runtime).
#include "configuration.h"

#include "NodeDB.h"
#include "PhoneAPI.h"
#include "PiWebServer.h"
#include "PiWebSocketAPI.h"
#include "PowerFSM.h"
#include "RadioLibInterface.h"
#include "airtime.h"
#include "graphics/Screen.h"
#include "main.h"
#include "mesh/StreamAPI.h"
#include "mesh/WebOrigin.h"
#include "mesh/wifi/WiFiAPClient.h"
#include "sleep.h"
#include <libwebsockets.h>
#include <openssl/bn.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <string>

#include "PortduinoFS.h"
#include "platform/portduino/MainLoopCalls.h"
#include "platform/portduino/PortduinoGlue.h"
#include <memory>
#include <vector>

#define KEY_PATH portduino_config.webserver_ssl_key_path.c_str()
#define CERT_PATH portduino_config.webserver_ssl_cert_path.c_str()

#undef str

volatile bool isWebServerReady;
volatile bool isCertReady;

PiWebServerThread *piwebServerThread;

// libwebsockets calls the handlers on its service thread; the PhoneAPI behind them runs on the main loop only.
static MainLoopCalls *webCalls;
static constexpr uint32_t WEB_CALL_TIMEOUT_MS = 5000;

static HttpAPI *httpApi;
/// The realpath() of the web root, so a root that is a symlink still contains each file it serves.
static std::string webRoot;
static char *vfsRoot;

/// One request. It lives from LWS_CALLBACK_HTTP until its response is written.
struct HttpRequest {
    std::string origin;         // the allowed Origin, echoed in the CORS headers
    bool toRadio = false;       // the body is a ToRadio upload
    bool unreadBody = false;    // replying now leaves the body on the socket, so the connection closes after
    std::vector<uint8_t> body;  // the upload so far, clamped to MAX_TO_FROM_RADIO_SIZE
    std::vector<uint8_t> reply; // LWS_PRE bytes of headroom, then the response body still to write
};

/// What libwebsockets keeps per connection: zeroed memory, so both halves are plain pointers.
struct PiWebSession {
    HttpRequest *http;
    void *ws;
};

/// The headers every API response carries. allowHeaders NULL leaves Access-Control-Allow-Headers out.
struct ApiRoute {
    const char *methods;
    const char *allowHeaders;
};
static const ApiRoute FROM_RADIO_ROUTE = {"GET", nullptr};
static const ApiRoute TO_RADIO_ROUTE = {"PUT, OPTIONS", "Content-Type"};

// The resources need the right content type to be displayed correctly in the browser
static const char *mimeType(const std::string &name)
{
    static const char *const types[][2] = {{".html", "text/html"},
                                           {".htm", "text/html"},
                                           {".tsx", "application/javascript"},
                                           {".ts", "application/javascript"},
                                           {".css", "text/css"},
                                           {".js", "application/javascript"},
                                           {".json", "application/json"},
                                           {".png", "image/png"},
                                           {".gif", "image/gif"},
                                           {".jpeg", "image/jpeg"},
                                           {".jpg", "image/jpeg"},
                                           {".ttf", "font/ttf"},
                                           {".woff", "font/woff"},
                                           {".ico", "image/x-icon"},
                                           {".svg", "image/svg+xml"}};
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos) {
        for (const auto &type : types) {
            if (strcasecmp(name.c_str() + dot, type[0]) == 0)
                return type[1];
        }
    }
    LOG_DEBUG("Static File Server - Unknown mime type for %s", name.c_str());
    return "application/octet-stream";
}

/// Copy a request header into buf. *value is NULL if the request has none. False if it does not fit.
static bool readHeader(struct lws *wsi, enum lws_token_indexes token, char *buf, int size, const char **value)
{
    *value = nullptr;
    if (lws_hdr_total_length(wsi, token) <= 0)
        return true;
    if (lws_hdr_copy(wsi, buf, size, token) < 0)
        return false;
    *value = buf;
    return true;
}

// Refuses a page from an origin this node does not allow, before any endpoint (the WebSocket upgrade included) runs.
// A page on http://<node> cannot drive the HTTPS API.
static bool requestAllowed(struct lws *wsi, std::string *allowedOrigin)
{
    char originBuf[256], hostBuf[256];
    const char *origin = nullptr, *host = nullptr;
    const bool fits = readHeader(wsi, WSI_TOKEN_ORIGIN, originBuf, sizeof(originBuf), &origin) &&
                      readHeader(wsi, WSI_TOKEN_HOST, hostBuf, sizeof(hostBuf), &host);
    // Host first: a DNS-rebinding page names a host the attacker controls, and would pass as its own origin.
    if (fits && webHostAllowed(host) && webOriginAllowed(origin, host, lws_is_ssl(wsi) != 0)) {
        if (allowedOrigin && origin)
            *allowedOrigin = origin;
        return true;
    }
    LOG_WARN("Web: refused host %.64s origin %.64s", host ? host : "", origin ? origin : "");
    return false;
}

static int finishRequest(struct lws *wsi, PiWebSession *session)
{
    const bool close = session->http && session->http->unreadBody;
    delete session->http;
    session->http = nullptr;
    return (close || lws_http_transaction_completed(wsi)) ? -1 : 0;
}

static bool addHeader(struct lws *wsi, const char *name, const char *value, unsigned char **p, unsigned char *end)
{
    return lws_add_http_header_by_name(wsi, (const unsigned char *)name, (const unsigned char *)value, (int)strlen(value), p,
                                       end) == 0;
}

/// Write the response headers now and the body once the socket takes it. route adds the API headers.
static int respond(struct lws *wsi, PiWebSession *session, unsigned int status, const char *contentType, const void *body,
                   size_t len, const ApiRoute *route = nullptr)
{
    unsigned char headers[LWS_PRE + 1024];
    unsigned char *start = headers + LWS_PRE, *p = start, *end = headers + sizeof(headers) - 1;
    HttpRequest *request = session->http;

    // A 204 has no body and so no content headers.
    bool ok = status == HTTP_STATUS_NO_CONTENT ? lws_add_http_header_status(wsi, status, &p, end) == 0
                                               : lws_add_http_common_headers(wsi, status, contentType, len, &p, end) == 0;
    if (ok && route) {
        // Lets an allowed page from another origin read the response; requestAllowed() has refused any other.
        if (!request->origin.empty())
            ok = addHeader(wsi, "access-control-allow-origin:", request->origin.c_str(), &p, end) &&
                 addHeader(wsi, "vary:", "Origin", &p, end);
        ok = ok && addHeader(wsi, "access-control-allow-methods:", route->methods, &p, end) &&
             (!route->allowHeaders || addHeader(wsi, "access-control-allow-headers:", route->allowHeaders, &p, end)) &&
             addHeader(wsi, "x-protobuf-schema:",
                       "https://raw.githubusercontent.com/meshtastic/protobufs/master/meshtastic/mesh.proto", &p, end);
    }
    if (!ok || lws_finalize_write_http_header(wsi, start, &p, end))
        return -1;
    if (len == 0)
        return finishRequest(wsi, session);

    const uint8_t *bytes = static_cast<const uint8_t *>(body);
    request->reply.assign(LWS_PRE, 0);
    request->reply.insert(request->reply.end(), bytes, bytes + len);
    lws_callback_on_writable(wsi);
    return 0;
}

static int respondText(struct lws *wsi, PiWebSession *session, unsigned int status, const char *text,
                       const ApiRoute *route = nullptr)
{
    return respond(wsi, session, status, "text/plain", text, strlen(text), route);
}

/// Whether the request carries a body libwebsockets has yet to read.
static bool hasBody(struct lws *wsi)
{
    char value[24];
    if (lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_TRANSFER_ENCODING) > 0)
        return true;
    const int n = lws_hdr_copy(wsi, value, sizeof(value), WSI_TOKEN_HTTP_CONTENT_LENGTH);
    return n < 0 || (n > 0 && strtoull(value, nullptr, 10) != 0);
}

static bool isRoute(const std::string &uri, const char *route)
{
    const size_t len = strlen(route);
    return uri.compare(0, len, route) == 0 && (uri.size() == len || uri[len] == '/');
}

/**
 * Delivers the content for WebServer calls
 */
static int serveFile(struct lws *wsi, PiWebSession *session, const std::string &uri)
{
    const size_t start = uri.find_first_not_of('/');
    const std::string name = start == std::string::npos ? "index.html" : uri.substr(start);
    const std::string path = webRoot + "/" + name;

    char *realPath = realpath(path.c_str(), NULL);
    struct stat info;
    const bool found =
        realPath && webPathInsideRoot(webRoot.c_str(), realPath) && stat(realPath, &info) == 0 && S_ISREG(info.st_mode);
    // libwebsockets streams the file from here on, a chunk each time the socket can take one.
    const int sent = found ? lws_serve_http_file(wsi, realPath, mimeType(name), NULL, 0) : 0;
    free(realPath); // realpath uses malloc
    if (!found)
        return respondText(wsi, session, HTTP_STATUS_NOT_FOUND, "File not found");
    if (sent < 0)
        return -1;
    return sent > 0 ? finishRequest(wsi, session) : 0;
}

/*
 * Adapt the radioapi to the Webservice handleAPIv1ToRadio
 * Trigger : WebGui(SAVE)->WebServcice->phoneApi
 */
static int handleAPIv1ToRadio(struct lws *wsi, PiWebSession *session)
{
    HttpRequest *request = session->http;
    request->unreadBody = false;
    // A copy the main loop owns: the request is gone if the call times out.
    auto body = std::make_shared<std::vector<uint8_t>>(std::move(request->body));
    HttpAPI *api = httpApi;

    LOG_DEBUG("Received %d bytes from PUT request", (int)body->size());
    const bool ran = webCalls->run(
        [api, body] {
            // FIXME* Problem with portdunio loosing mountpoint maybe because of running in a real sep. thread
            portduinoVFS->mountpoint(vfsRoot);
            api->handleToRadio(body->data(), body->size());
        },
        WEB_CALL_TIMEOUT_MS);
    if (!ran)
        return respondText(wsi, session, HTTP_STATUS_SERVICE_UNAVAILABLE, "busy", &TO_RADIO_ROUTE);
    return respond(wsi, session, HTTP_STATUS_OK, "application/x-protobuf", nullptr, 0, &TO_RADIO_ROUTE);
}

/*
 * Adapt the radioapi to the Webservice handleAPIv1FromRadio
 * Trigger : WebGui(POLL)->handleAPIv1FromRadio->phoneapi->Meshtastic(Radio) events
 */
static int handleAPIv1FromRadio(struct lws *wsi, PiWebSession *session)
{
    // Filled on the main loop; owned here too, so a timed-out call cannot write to a dead frame.
    struct FromRadio {
        std::vector<uint8_t> buf = std::vector<uint8_t>(MAX_STREAM_BUF_SIZE);
        uint32_t len = 0;
    };
    auto out = std::make_shared<FromRadio>();
    HttpAPI *api = httpApi;
    const bool ran = webCalls->run([api, out] { out->len = api->getFromRadio(out->buf.data()); }, WEB_CALL_TIMEOUT_MS);
    if (!ran)
        return respondText(wsi, session, HTTP_STATUS_SERVICE_UNAVAILABLE, "busy", &FROM_RADIO_ROUTE);
    return respond(wsi, session, HTTP_STATUS_OK, "application/x-protobuf", out->buf.data(), out->len, &FROM_RADIO_ROUTE);
}

static int handleRequest(struct lws *wsi, PiWebSession *session, const std::string &uri)
{
    delete session->http;
    HttpRequest *request = session->http = new HttpRequest();
    request->unreadBody = hasBody(wsi);
    if (!requestAllowed(wsi, &request->origin))
        return respondText(wsi, session, HTTP_STATUS_FORBIDDEN, "origin not allowed");

    const bool get = lws_hdr_total_length(wsi, WSI_TOKEN_GET_URI) > 0;
    bool options = false, put = false;
#if defined(LWS_WITH_HTTP_UNCOMMON_HEADERS) || defined(LWS_HTTP_HEADERS_ALL)
    options = lws_hdr_total_length(wsi, WSI_TOKEN_OPTIONS_URI) > 0;
    put = lws_hdr_total_length(wsi, WSI_TOKEN_PUT_URI) > 0;
#endif

    if (isRoute(uri, "/api/v1/fromradio") && (get || options)) {
        if (options)
            return respond(wsi, session, HTTP_STATUS_NO_CONTENT, nullptr, nullptr, 0, &FROM_RADIO_ROUTE);
        return handleAPIv1FromRadio(wsi, session);
    }
    if (isRoute(uri, "/api/v1/toradio") && (put || options)) {
        if (options)
            return respond(wsi, session, HTTP_STATUS_NO_CONTENT, nullptr, nullptr, 0, &TO_RADIO_ROUTE);
        request->toRadio = true;
        // With a body to come, the call waits for LWS_CALLBACK_HTTP_BODY_COMPLETION.
        return request->unreadBody ? 0 : handleAPIv1ToRadio(wsi, session);
    }
    // An upgrade never gets here: libwebsockets takes it before the HTTP callbacks.
    if (uri == "/api/v1/ws")
        return respondText(wsi, session, HTTP_STATUS_BAD_REQUEST, "WebSocket upgrade failed");
    if (get)
        return serveFile(wsi, session, uri);
    return respondText(wsi, session, HTTP_STATUS_NOT_FOUND, "File not found");
}

/// The one protocol of both listeners: every HTTP request, and the WebSocket at /api/v1/ws.
static int callbackWeb(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len)
{
    PiWebSession *session = static_cast<PiWebSession *>(user);
    HttpRequest *request = session ? session->http : nullptr;

    switch (reason) {
    case LWS_CALLBACK_HTTP:
        return handleRequest(wsi, session, std::string(static_cast<const char *>(in), len));

    case LWS_CALLBACK_HTTP_BODY:
        if (request && request->toRadio) {
            // The client may send more than our buffer holds, so clamp.
            const size_t room = MAX_TO_FROM_RADIO_SIZE - request->body.size();
            const uint8_t *bytes = static_cast<const uint8_t *>(in);
            request->body.insert(request->body.end(), bytes, bytes + std::min(len, room));
        }
        return 0;

    case LWS_CALLBACK_HTTP_BODY_COMPLETION:
        if (!request)
            return -1;
        if (request->toRadio)
            return handleAPIv1ToRadio(wsi, session);
        // The body of a request already answered: with it read, the connection can be kept.
        request->unreadBody = false;
        return 0;

    case LWS_CALLBACK_HTTP_WRITEABLE:
        if (!request || request->reply.size() <= LWS_PRE)
            return 0;
        if (lws_write(wsi, request->reply.data() + LWS_PRE, request->reply.size() - LWS_PRE, LWS_WRITE_HTTP_FINAL) < 0)
            return -1;
        return finishRequest(wsi, session);

    case LWS_CALLBACK_HTTP_FILE_COMPLETION:
        return session ? finishRequest(wsi, session) : -1;

    case LWS_CALLBACK_HTTP_DROP_PROTOCOL:
    case LWS_CALLBACK_CLOSED_HTTP:
        if (session) {
            delete session->http;
            session->http = nullptr;
        }
        return 0;

    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
        unsigned int refusal = HTTP_STATUS_BAD_REQUEST;
#ifdef HAS_PI_WEBSOCKET_API
        if (!requestAllowed(wsi, nullptr))
            refusal = HTTP_STATUS_FORBIDDEN;
        else if (piWebSocketCallback(wsi, reason, nullptr, in, len) == 0)
            return 0;
#endif
        // Returning nonzero only drops the connection, so say why first.
        lws_return_http_status(wsi, refusal, NULL);
        return -1;
    }

#ifdef HAS_PI_WEBSOCKET_API
    case LWS_CALLBACK_ESTABLISHED:
    case LWS_CALLBACK_RECEIVE:
    case LWS_CALLBACK_SERVER_WRITEABLE:
    case LWS_CALLBACK_CLOSED:
        return piWebSocketCallback(wsi, reason, session ? &session->ws : nullptr, in, len);

    case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
        return piWebSocketCallback(wsi, reason, nullptr, in, len);
#endif

    default:
        return lws_callback_http_dummy(wsi, reason, user, in, len);
    }
}

static const struct lws_protocols webProtocols[] = {{"http", callbackWeb, sizeof(PiWebSession), 0, 0, NULL, 0},
                                                    {NULL, NULL, 0, 0, 0, NULL, 0}};

static void logLws(int level, const char *line)
{
    // Past the timestamp libwebsockets puts first: the log line has its own.
    const char *stamp = line[0] == '[' ? strstr(line, "] ") : nullptr;
    if (stamp)
        line = stamp + 2;
    const int len = (int)strcspn(line, "\n");
    if (level & LLL_ERR)
        LOG_ERROR("Web Server: %.*s", len, line);
    else
        LOG_WARN("Web Server: %.*s", len, line);
}

/*
OpenSSL RSA Key Gen
*/
int generate_rsa_key(EVP_PKEY **pkey)
{
    EVP_PKEY_CTX *pkey_ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    if (!pkey_ctx)
        return -1;
    if (EVP_PKEY_keygen_init(pkey_ctx) <= 0 || EVP_PKEY_CTX_set_rsa_keygen_bits(pkey_ctx, 2048) <= 0 ||
        EVP_PKEY_keygen(pkey_ctx, pkey) <= 0) {
        EVP_PKEY_CTX_free(pkey_ctx);
        return -1;
    }
    EVP_PKEY_CTX_free(pkey_ctx);
    return 0; // SUCCESS
}

int generate_self_signed_x509(EVP_PKEY *pkey, X509 **x509)
{
    *x509 = X509_new();
    if (!*x509)
        return -1;
    if (X509_set_version(*x509, 2) != 1)
        return -1;
    ASN1_INTEGER_set(X509_get_serialNumber(*x509), 1);
    X509_gmtime_adj(X509_get_notBefore(*x509), 0);
    X509_gmtime_adj(X509_get_notAfter(*x509), 31536000L); // 1 YEAR ACCESS

    X509_set_pubkey(*x509, pkey);

    // SET Subject Name. Build the name standalone instead of mutating the cert's own in place:
    // OpenSSL 4.0 made X509_get_subject_name() return a const pointer, and the setters (which take
    // a const name and copy it) are the spelling that compiles against every supported version.
    X509_NAME *name = X509_NAME_new();
    if (!name)
        return -1;
    if (X509_NAME_add_entry_by_txt(name, "C", MBSTRING_ASC, (unsigned char *)"DE", -1, -1, 0) != 1 ||
        X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, (unsigned char *)"Meshtastic", -1, -1, 0) != 1 ||
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (unsigned char *)"meshtastic.local", -1, -1, 0) != 1 ||
        // Selfsigned, Issuer = Subject
        X509_set_subject_name(*x509, name) != 1 || X509_set_issuer_name(*x509, name) != 1) {
        X509_NAME_free(name);
        return -1;
    }
    X509_NAME_free(name);

    // Certificate signed with our privte key
    if (X509_sign(*x509, pkey, EVP_sha256()) <= 0)
        return -1;

    return 0;
}

int PiWebServerThread::CheckSSLFiles()
{
    // libwebsockets reads both files itself when the HTTPS listener is created.
    if (access(CERT_PATH, R_OK) != 0) {
        LOG_ERROR("SSL Certificate File can't be loaded or missing");
        return 1;
    }
    if (access(KEY_PATH, R_OK) != 0) {
        LOG_ERROR("File private_key can't be loaded or missing");
        return 2;
    }
    return 0;
}

int PiWebServerThread::CreateSSLCertificate()
{

    EVP_PKEY *pkey = NULL;
    X509 *x509 = NULL;

    if (generate_rsa_key(&pkey) != 0) {
        LOG_ERROR("Error generating RSA-Key");
        return 1;
    }

    if (generate_self_signed_x509(pkey, &x509) != 0) {
        LOG_ERROR("Error generating X509-Cert");
        // generate_self_signed_x509 can fail after allocating *x509; X509_free(NULL) is a no-op
        X509_free(x509);
        EVP_PKEY_free(pkey);
        return 2;
    }

    // Open file to write private key file
    FILE *pkey_file = fopen(KEY_PATH, "wb");
    if (!pkey_file) {
        LOG_ERROR("Error opening private key file");
        X509_free(x509);
        EVP_PKEY_free(pkey);
        return 3;
    }
    // write private key file
    PEM_write_PrivateKey(pkey_file, pkey, NULL, NULL, 0, NULL, NULL);
    fclose(pkey_file);

    // open Certificate file
    FILE *x509_file = fopen(CERT_PATH, "wb");
    if (!x509_file) {
        LOG_ERROR("Error opening cert");
        X509_free(x509);
        EVP_PKEY_free(pkey);
        return 4;
    }
    // write certificate
    PEM_write_X509(x509_file, x509);
    fclose(x509_file);

    EVP_PKEY_free(pkey);
    LOG_INFO("Create SSL Key %s successful", KEY_PATH);
    X509_free(x509);
    LOG_INFO("Create SSL Cert %s successful", CERT_PATH);
    return 0;
}
void initWebServer() {}

PiWebServerThread::PiWebServerThread()
{
    int webservport;

    if (CheckSSLFiles() != 0) {
        CreateSSLCertificate();
        if (CheckSSLFiles() != 0) {
            LOG_ERROR("Major Error Gen & Read SSL Certificate");
        }
    }

    if (portduino_config.webserverport != 0) {
        webservport = portduino_config.webserverport;
        LOG_INFO("Use webserver port from yaml config %i ", webservport);
    } else {
        LOG_INFO("Webserver port in yaml config 0, default to 9443");
        webservport = 9443;
    }

    lws_set_log_level(LLL_ERR | LLL_WARN, logLws);
    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = CONTEXT_PORT_NO_LISTEN;
    info.options = LWS_SERVER_OPTION_EXPLICIT_VHOSTS | LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    context = lws_create_context(&info);
    if (!context) {
        LOG_ERROR("Webserver start failed, abort");
        return;
    }
    LOG_INFO("Webserver started");

    // Resolved once, so a root that is a symlink still contains the realpath() of each file it serves.
    char *resolvedRoot = realpath(portduino_config.webserver_root_path.c_str(), NULL);
    if (resolvedRoot) {
        webrootpath = resolvedRoot;
        free(resolvedRoot);
    } else {
        webrootpath = portduino_config.webserver_root_path;
        LOG_WARN("Web Server root %s could not be resolved", webrootpath.c_str());
    }
    webRoot = webrootpath;
    vfsRoot = strdup(portduinoVFS->mountpoint());
    httpApi = &webAPI;
    if (!webCalls)
        webCalls = new MainLoopCalls(); // here, on the main thread, before the service thread starts calling handlers
#ifdef HAS_PI_WEBSOCKET_API
    initPiWebSocketAPI(context);
#endif

    if (addListener(webservport, NULL, true)) {
        LOG_INFO("Web Server framework started on port: %i ", webservport);
        LOG_INFO("Web Server root %s", webrootpath.c_str());
    } else {
        LOG_ERROR("Web Server framework start failed on port: %i ", webservport);
    }

    // Unencrypted and unauthenticated, so only when the config asks for it, and loopback unless HTTPBindAll.
    const int plainPort = portduino_config.webserver_http_port;
    const bool bindAll = portduino_config.webserver_http_bind_all;
    if (plainPort > 0) {
        if (addListener(plainPort, bindAll ? NULL : "127.0.0.1", false))
            LOG_INFO("Web Server framework started without TLS on %s port: %i ", bindAll ? "all interfaces" : "loopback",
                     plainPort);
        else
            LOG_ERROR("Web Server framework start without TLS failed on port: %i ", plainPort);
    }

    serviceThread = std::thread([this] {
        while (!stopping && lws_service(context, 0) >= 0) {
        }
    });
}

bool PiWebServerThread::addListener(int port, const char *iface, bool tls)
{
    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = port;
    info.iface = iface;
    info.vhost_name = tls ? "https" : "http";
    info.protocols = webProtocols;
    // IPv4 only, as the Host and Origin checks expect.
    info.options = LWS_SERVER_OPTION_DISABLE_IPV6;
    if (tls) {
        info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
        info.ssl_cert_filepath = CERT_PATH;
        info.ssl_private_key_filepath = KEY_PATH;
        // HTTP/1.1 only: the handlers read and write HTTP/1 headers.
        info.alpn = "http/1.1";
    }
    return lws_create_vhost(context, &info) != NULL;
}

PiWebServerThread::~PiWebServerThread()
{
    if (context) {
        stopping = true;
        lws_cancel_service(context);
        if (serviceThread.joinable())
            serviceThread.join();
        lws_context_destroy(context);
    }
    free(vfsRoot);
    vfsRoot = NULL;
    LOG_INFO("End framework");
}

#endif
#endif
