#if !MESHTASTIC_EXCLUDE_WEBSERVER
#include "modules/RS485Module.h"
#if !MESHTASTIC_EXCLUDE_GPS
#include "modules/PositionModule.h"
#endif
#include "Default.h"
#include "NodeDB.h"
#include "gps/RTC.h"
#include "PowerFSM.h"
#include "RadioLibInterface.h"
#include "airtime.h"
#include "main.h"
#include "mesh/MeshService.h"
#include "mesh/Router.h"
#include "mesh/http/ContentHelper.h"
#include "mesh/http/WebMsgBuffer.h"
#include "mesh/http/WebServer.h"
#include <memory>
#if HAS_WIFI
#include "mesh/wifi/WiFiAPClient.h"
#endif
#include "Power.h"
#include "SPILock.h"
#include <FSCommon.h>
#include <HTTPBodyParser.hpp>
#include <HTTPMultipartBodyParser.hpp>
#include <HTTPURLEncodedBodyParser.hpp>
#include <cctype>
#include <cmath>
#include <sstream>
#include "freertos/semphr.h"

#ifdef ARCH_ESP32
#include "esp_task_wdt.h"
#include "esp_random.h"
#endif

/*
  Including the esp32_https_server library will trigger a compile time error. I've
  tracked it down to a reoccurrance of this bug:
    https://gcc.gnu.org/bugzilla/show_bug.cgi?id=57824
  The work around is described here:
    https://forums.xilinx.com/t5/Embedded-Development-Tools/Error-with-Standard-Libaries-in-Zynq/td-p/450032

  Long story short is we need "#undef str" before including the esp32_https_server.
    - Jm Casler (jm@casler.org) Oct 2020
*/
#undef str

// Includes for the https server
//   https://github.com/fhessel/esp32_https_server
#include <HTTPRequest.hpp>
#include <HTTPResponse.hpp>
#include <HTTPSServer.hpp>
#include <HTTPServer.hpp>
#include <SSLCert.hpp>

// The HTTPS Server comes in a separate namespace. For easier use, include it here.
using namespace httpsserver;

#include "mesh/http/ContentHandler.h"

#define DEST_FS_USES_LITTLEFS

// We need to specify some content-type mapping, so the resources get delivered with the
// right content type and are displayed correctly in the browser
char const *contentTypes[][2] = {{".txt", "text/plain"},     {".html", "text/html"},
                                 {".js", "text/javascript"}, {".png", "image/png"},
                                 {".jpg", "image/jpg"},      {".gz", "application/gzip"},
                                 {".gif", "image/gif"},      {".json", "application/json"},
                                 {".css", "text/css"},       {".ico", "image/vnd.microsoft.icon"},
                                 {".svg", "image/svg+xml"},  {"", ""}};

// const char *certificate = NULL; // change this as needed, leave as is for no TLS check (yolo security)

// Our API to handle messages to and from the radio.
HttpAPI webAPI;

void registerHandlers(HTTPServer *insecureServer, HTTPSServer *secureServer)
{

    // For every resource available on the server, we need to create a ResourceNode
    // The ResourceNode links URL and HTTP method to a handler function

    ResourceNode *nodeAPIv1ToRadioOptions = new ResourceNode("/api/v1/toradio", "OPTIONS", &handleAPIv1ToRadio);
    ResourceNode *nodeAPIv1ToRadio = new ResourceNode("/api/v1/toradio", "PUT", &handleAPIv1ToRadio);
    ResourceNode *nodeAPIv1FromRadioOptions = new ResourceNode("/api/v1/fromradio", "OPTIONS", &handleAPIv1FromRadio);
    ResourceNode *nodeAPIv1FromRadio = new ResourceNode("/api/v1/fromradio", "GET", &handleAPIv1FromRadio);

    ResourceNode *nodeAdmin = new ResourceNode("/admin", "GET", &handleAdmin);

    ResourceNode *nodeRestart = new ResourceNode("/restart", "POST", &handleRestart);
    ResourceNode *nodeFormUpload = new ResourceNode("/upload", "POST", &handleFormUpload);

    ResourceNode *nodeJsonScanNetworks = new ResourceNode("/json/scanNetworks", "GET", &handleScanNetworks);
    ResourceNode *nodeJsonReport = new ResourceNode("/json/report", "GET", &handleReport);
    ResourceNode *nodeJsonNodes = new ResourceNode("/json/nodes", "GET", &handleNodes);
    ResourceNode *nodeJsonFsBrowseStatic = new ResourceNode("/json/fs/browse/static", "GET", &handleFsBrowseStatic);
    ResourceNode *nodeJsonDelete = new ResourceNode("/json/fs/delete/static", "DELETE", &handleFsDeleteStatic);

    ResourceNode *nodeJsonConfigOptions = new ResourceNode("/json/config", "OPTIONS", &handleJsonConfigGet);
    ResourceNode *nodeJsonConfigGet = new ResourceNode("/json/config", "GET", &handleJsonConfigGet);
    ResourceNode *nodeJsonConfigPost = new ResourceNode("/json/config", "POST", &handleJsonConfigPost);

    ResourceNode *nodeJsonFactoryResetOptions = new ResourceNode("/json/factoryreset", "OPTIONS", &handleJsonFactoryReset);
    ResourceNode *nodeJsonFactoryReset = new ResourceNode("/json/factoryreset", "POST", &handleJsonFactoryReset);

    ResourceNode *nodeJsonMqttTestOptions = new ResourceNode("/json/mqtt/test", "OPTIONS", &handleJsonMqttTest);
    ResourceNode *nodeJsonMqttTest = new ResourceNode("/json/mqtt/test", "POST", &handleJsonMqttTest);

    ResourceNode *nodeJsonApApplyOptions = new ResourceNode("/json/ap/apply", "OPTIONS", &handleJsonApApply);
    ResourceNode *nodeJsonApApply = new ResourceNode("/json/ap/apply", "POST", &handleJsonApApply);

    ResourceNode *nodeJsonSendOptions = new ResourceNode("/json/send", "OPTIONS", &handleJsonSend);
    ResourceNode *nodeJsonSend = new ResourceNode("/json/send", "POST", &handleJsonSend);

    ResourceNode *nodeJsonMessages = new ResourceNode("/json/messages", "GET", &handleJsonMessages);

    ResourceNode *nodeJsonModbusGet  = new ResourceNode("/json/serial", "GET",  &handleJsonModbusGet);
    ResourceNode *nodeJsonModbusPost = new ResourceNode("/json/serial", "POST", &handleJsonModbusPost);

    ResourceNode *nodeJsonSetPosOptions     = new ResourceNode("/json/setpos",         "OPTIONS", &handleJsonSetPos);
    ResourceNode *nodeJsonSetPos            = new ResourceNode("/json/setpos",         "POST",    &handleJsonSetPos);
    ResourceNode *nodeJsonBroadcastPosOpts  = new ResourceNode("/json/broadcastpos",   "OPTIONS", &handleJsonBroadcastPos);
    ResourceNode *nodeJsonBroadcastPos      = new ResourceNode("/json/broadcastpos",   "POST",    &handleJsonBroadcastPos);
    ResourceNode *nodeJsonPackets           = new ResourceNode("/json/packets",        "GET",     &handleJsonPackets);

    ResourceNode *nodeRoot = new ResourceNode("/*", "GET", &handleStatic);
    ResourceNode *nodeRootRedirect = new ResourceNode("/", "GET", [](HTTPRequest *req, HTTPResponse *res) {
        res->setHeader("Location", "/index.html");
        res->setStatusCode(302);
        res->print("");
    });

    // Secure nodes
    secureServer->registerNode(nodeAPIv1ToRadioOptions);
    secureServer->registerNode(nodeAPIv1ToRadio);
    secureServer->registerNode(nodeAPIv1FromRadioOptions);
    secureServer->registerNode(nodeAPIv1FromRadio);
    secureServer->registerNode(nodeRestart);
    secureServer->registerNode(nodeFormUpload);
    secureServer->registerNode(nodeJsonScanNetworks);
    secureServer->registerNode(nodeJsonFsBrowseStatic);
    secureServer->registerNode(nodeJsonDelete);
    secureServer->registerNode(nodeJsonReport);
    secureServer->registerNode(nodeJsonNodes);
    secureServer->registerNode(nodeJsonConfigOptions);
    secureServer->registerNode(nodeJsonConfigGet);
    secureServer->registerNode(nodeJsonConfigPost);
    secureServer->registerNode(nodeJsonFactoryResetOptions);
    secureServer->registerNode(nodeJsonFactoryReset);
    secureServer->registerNode(nodeJsonMqttTestOptions);
    secureServer->registerNode(nodeJsonMqttTest);
    secureServer->registerNode(nodeJsonApApplyOptions);
    secureServer->registerNode(nodeJsonApApply);
    secureServer->registerNode(nodeJsonSendOptions);
    secureServer->registerNode(nodeJsonSend);
    secureServer->registerNode(nodeJsonMessages);
    secureServer->registerNode(nodeJsonModbusGet);
    secureServer->registerNode(nodeJsonModbusPost);
    secureServer->registerNode(nodeJsonSetPosOptions);
    secureServer->registerNode(nodeJsonSetPos);
    secureServer->registerNode(nodeJsonBroadcastPosOpts);
    secureServer->registerNode(nodeJsonBroadcastPos);
    secureServer->registerNode(nodeJsonPackets);
    secureServer->registerNode(nodeAdmin);
    secureServer->registerNode(nodeRootRedirect);
    secureServer->registerNode(nodeRoot); // This has to be last

    // Insecure nodes
    insecureServer->registerNode(nodeAPIv1ToRadioOptions);
    insecureServer->registerNode(nodeAPIv1ToRadio);
    insecureServer->registerNode(nodeAPIv1FromRadioOptions);
    insecureServer->registerNode(nodeAPIv1FromRadio);
    insecureServer->registerNode(nodeRestart);
    insecureServer->registerNode(nodeFormUpload);
    insecureServer->registerNode(nodeJsonScanNetworks);
    insecureServer->registerNode(nodeJsonFsBrowseStatic);
    insecureServer->registerNode(nodeJsonDelete);
    insecureServer->registerNode(nodeJsonReport);
    insecureServer->registerNode(nodeJsonNodes);
    insecureServer->registerNode(nodeJsonConfigOptions);
    insecureServer->registerNode(nodeJsonConfigGet);
    insecureServer->registerNode(nodeJsonConfigPost);
    insecureServer->registerNode(nodeJsonFactoryResetOptions);
    insecureServer->registerNode(nodeJsonFactoryReset);
    insecureServer->registerNode(nodeJsonMqttTestOptions);
    insecureServer->registerNode(nodeJsonMqttTest);
    insecureServer->registerNode(nodeJsonApApplyOptions);
    insecureServer->registerNode(nodeJsonApApply);
    insecureServer->registerNode(nodeJsonSendOptions);
    insecureServer->registerNode(nodeJsonSend);
    insecureServer->registerNode(nodeJsonMessages);
    insecureServer->registerNode(nodeJsonModbusGet);
    insecureServer->registerNode(nodeJsonModbusPost);
    insecureServer->registerNode(nodeJsonSetPosOptions);
    insecureServer->registerNode(nodeJsonSetPos);
    insecureServer->registerNode(nodeJsonBroadcastPosOpts);
    insecureServer->registerNode(nodeJsonBroadcastPos);
    insecureServer->registerNode(nodeJsonPackets);
    insecureServer->registerNode(nodeAdmin);
    insecureServer->registerNode(nodeRootRedirect);
    insecureServer->registerNode(nodeRoot); // This has to be last
}

void handleAPIv1FromRadio(HTTPRequest *req, HTTPResponse *res)
{
    if (webServerThread)
        webServerThread->markActivity();

    LOG_DEBUG("webAPI handleAPIv1FromRadio");

    /*
        For documentation, see:
            https://meshtastic.org/docs/development/device/http-api
            https://meshtastic.org/docs/development/device/client-api
    */

    // Get access to the parameters
    ResourceParameters *params = req->getParams();

    // std::string paramAll = "all";
    std::string valueAll;

    // Status code is 200 OK by default.
    res->setHeader("Content-Type", "application/x-protobuf");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "GET");
    res->setHeader("X-Protobuf-Schema", "https://raw.githubusercontent.com/meshtastic/protobufs/master/meshtastic/mesh.proto");

    if (req->getMethod() == "OPTIONS") {
        res->setStatusCode(204); // Success with no content
        res->print("");
        return;
    }

    uint8_t txBuf[MAX_STREAM_BUF_SIZE];
    uint32_t len = 1;

    if (params->getQueryParameter("all", valueAll)) {

        // If all is true, return all the buffers we have available
        //   to us at this point in time.
        if (valueAll == "true") {
            while (len) {
                len = webAPI.getFromRadio(txBuf);
                res->write(txBuf, len);
            }

            // Otherwise, just return one protobuf
        } else {
            len = webAPI.getFromRadio(txBuf);
            res->write(txBuf, len);
        }

        // the param "all" was not specified. Return just one protobuf
    } else {
        len = webAPI.getFromRadio(txBuf);
        res->write(txBuf, len);
    }

    LOG_DEBUG("webAPI handleAPIv1FromRadio, len %d", len);
}

void handleAPIv1ToRadio(HTTPRequest *req, HTTPResponse *res)
{
    LOG_DEBUG("webAPI handleAPIv1ToRadio");

    /*
        For documentation, see:
            https://meshtastic.org/docs/development/device/http-api
            https://meshtastic.org/docs/development/device/client-api
    */

    res->setHeader("Content-Type", "application/x-protobuf");
    res->setHeader("Access-Control-Allow-Headers", "Content-Type");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "PUT, OPTIONS");
    res->setHeader("X-Protobuf-Schema", "https://raw.githubusercontent.com/meshtastic/protobufs/master/meshtastic/mesh.proto");

    if (req->getMethod() == "OPTIONS") {
        res->setStatusCode(204); // Success with no content
        res->print("");
        return;
    }

    byte buffer[MAX_TO_FROM_RADIO_SIZE];
    size_t s = req->readBytes(buffer, MAX_TO_FROM_RADIO_SIZE);

    LOG_DEBUG("Received %d bytes from PUT request", s);
    webAPI.handleToRadio(buffer, s);

    res->write(buffer, s);
    LOG_DEBUG("webAPI handleAPIv1ToRadio");
}

// Escape a string into a JSON double-quoted literal. Matches the previous
// SimpleJSON StringifyString behavior (0x00-0x1F and 0x7F -> \u00xx lowercase,
// escapes " \ / \b \f \n \r \t, UTF-8 passes through unchanged).
static std::string jsonEscape(const std::string &str)
{
    std::string out = "\"";
    for (size_t i = 0; i < str.size(); ++i) {
        char chr = str[i];
        if (chr == '"' || chr == '\\' || chr == '/') {
            out += '\\';
            out += chr;
        } else if (chr == '\b') {
            out += "\\b";
        } else if (chr == '\f') {
            out += "\\f";
        } else if (chr == '\n') {
            out += "\\n";
        } else if (chr == '\r') {
            out += "\\r";
        } else if (chr == '\t') {
            out += "\\t";
        } else if ((unsigned char)chr < 0x20 || chr == 0x7F) {
            char buf[8];
            snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)chr);
            out += buf;
        } else {
            out += chr;
        }
    }
    out += "\"";
    return out;
}

// Format a numeric value the way the previous SimpleJSON serializer did
// (std::stringstream with precision 15, NaN/Inf -> "null").
static std::string jsonNum(double v)
{
    if (std::isinf(v) || std::isnan(v))
        return "null";
    std::ostringstream ss;
    ss.precision(15);
    ss << v;
    return ss.str();
}

// One TLS record per write(); loop until the whole body is sent.
static bool writeAll(HTTPResponse *res, const std::string &body)
{
    size_t sent = 0;
    while (sent < body.size()) {
        const size_t remaining = body.size() - sent;
        const size_t written = res->write(reinterpret_cast<const uint8_t *>(body.data()) + sent, remaining);
        // An error code arrives as a huge count, write() returning mbedtls' int through a size_t.
        if (written == 0 || written > remaining)
            return false;
        sent += written;
    }
    return true;
}

// Build a serialized JSON array string listing files in `dirname`.
// Subdirectories recurse as nested arrays (up to `levels` deep).
std::string htmlListDir(const char *dirname, uint8_t levels)
{
    File root = FSCom.open(dirname, FILE_O_READ);
    std::string out = "[";
    bool first = true;
    if (!root) {
        out += "]";
        return out;
    }
    if (!root.isDirectory()) {
        out += "]";
        return out;
    }

    // iterate over the file list
    File file = root.openNextFile();
    while (file) {
        std::string element;
        bool haveElement = false;
        if (file.isDirectory() && !String(file.name()).endsWith(".")) {
            if (levels) {
#ifdef ARCH_ESP32
                element = htmlListDir(file.path(), levels - 1);
#else
                element = htmlListDir(file.name(), levels - 1);
#endif
                haveElement = true;
                file.close();
            }
        } else {
#ifdef ARCH_ESP32
            String fileName = String(file.path()).substring(1);
#else
            String fileName = String(file.name()).substring(1);
#endif
            String tempName = String(file.name()).substring(1);
            // Keys in the previous std::map<string,...> were emitted in
            // alphabetical order: name, nameModified, size.
            element = "{";
            element += jsonEscape("name");
            element += ":";
            element += jsonEscape(fileName.c_str());
            if (tempName.endsWith(".gz")) {
#ifdef ARCH_ESP32
                String modifiedFile = String(file.path()).substring(1);
#else
                String modifiedFile = String(file.name()).substring(1);
#endif
                modifiedFile.remove((modifiedFile.length() - 3), 3);
                element += ",";
                element += jsonEscape("nameModified");
                element += ":";
                element += jsonEscape(modifiedFile.c_str());
            }
            element += ",";
            element += jsonEscape("size");
            element += ":";
            element += jsonNum((int)file.size());
            element += "}";
            haveElement = true;
        }
        if (haveElement) {
            if (!first)
                out += ",";
            out += element;
            first = false;
        }
        file.close();
        file = root.openNextFile();
    }
    root.close();
    out += "]";
    return out;
}

void handleFsBrowseStatic(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "GET");

    std::string fileList;
    uint64_t total, used;
    {
        concurrency::LockGuard g(spiLock);
        fileList = htmlListDir("/static", 10);
        total = FSCom.totalBytes();
        used = FSCom.usedBytes();
    }

    // Key order matches the previous std::map-based emission (alphabetical).
    std::string out;
    out.reserve(fileList.size() + 128);
    out += "{\"data\":{\"files\":";
    out += fileList;
    out += ",\"filesystem\":{\"free\":";
    out += jsonNum((int)(total - used));
    out += ",\"total\":";
    out += jsonNum((int)total);
    out += ",\"used\":";
    out += jsonNum((int)used);
    out += "}},\"status\":\"ok\"}";

    writeAll(res, out);
}

void handleFsDeleteStatic(HTTPRequest *req, HTTPResponse *res)
{
    ResourceParameters *params = req->getParams();
    std::string paramValDelete;

    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "DELETE");

    if (params->getQueryParameter("delete", paramValDelete)) {
        std::string pathDelete = "/" + paramValDelete;
        // Restrict deletions to /static/ to prevent wiping device prefs or other LittleFS files
        if (pathDelete.rfind("/static/", 0) != 0) {
            writeAll(res, "{\"status\":\"Error\"}");
            return;
        }
        bool removed;
        {
            concurrency::LockGuard g(spiLock);
            removed = FSCom.remove(pathDelete.c_str());
        }
        LOG_INFO("%s", pathDelete.c_str());
        std::string out = "{\"status\":";
        out += jsonEscape(removed ? "ok" : "Error");
        out += "}";
        writeAll(res, out);
        return;
    }
}

void handleStatic(HTTPRequest *req, HTTPResponse *res)
{
    if (webServerThread)
        webServerThread->markActivity();

    // Get access to the parameters
    ResourceParameters *params = req->getParams();

    std::string parameter1;
    // Print the first parameter value
    if (params->getPathParameter(0, parameter1)) {

        std::string filename = "/static/" + parameter1;
        std::string filenameGzip = "/static/" + parameter1 + ".gz";

        // Try to open the file
        File file;

        bool has_set_content_type = false;

        if (filename == "/static/") {
            filename = "/static/index.html";
            filenameGzip = "/static/index.html.gz";
        }

        // spiLock covers filesystem calls only: a socket write or a syslog line can need the lock itself on a
        // shared-bus Ethernet board, and the lock is not recursive.
        bool exists;
        bool gzipExists = false;
        bool available;
        size_t size;
        {
            concurrency::LockGuard g(spiLock);
            exists = FSCom.exists(filename.c_str());
            if (!exists) {
                gzipExists = FSCom.exists(filenameGzip.c_str());
                if (!gzipExists)
                    filenameGzip = "/static/index.html.gz";
            }
            file = FSCom.open(exists ? filename.c_str() : filenameGzip.c_str());
            available = file.available();
            size = file.size();
            if (!available && !exists && !gzipExists)
                file.close();
        }

        if (!available)
            LOG_WARN("File not available - %s", exists ? filename.c_str() : filenameGzip.c_str());
        if (!exists && !gzipExists) {
            has_set_content_type = true;
            res->setHeader("Content-Type", "text/html");
            if (!available) {
                res->println("Web server is running.<br><br>The content you are looking for can't be found. Please see: <a "
                             "href=https://meshtastic.org/docs/software/web-client/>FAQ</a>.<br><br><a "
                             "href=/admin>admin</a>");
                return;
            }
        }
        if (!exists)
            res->setHeader("Content-Encoding", "gzip");

        res->setHeader("Content-Length", httpsserver::intToString(size));

        // Content-Type is guessed using the definition of the contentTypes-table defined above
        int cTypeIdx = 0;
        do {
            if (filename.rfind(contentTypes[cTypeIdx][0]) != std::string::npos) {
                res->setHeader("Content-Type", contentTypes[cTypeIdx][1]);
                has_set_content_type = true;
                break;
            }
            cTypeIdx += 1;
        } while (strlen(contentTypes[cTypeIdx][0]) > 0);

        if (!has_set_content_type) {
            // Set a default content type
            res->setHeader("Content-Type", "application/octet-stream");
        }

        // Read the file and write it to the HTTP response body
        size_t length = 0;
        do {
            uint8_t buffer[256];
            {
                concurrency::LockGuard g(spiLock);
                length = file.read(buffer, sizeof(buffer));
            }
            res->write(buffer, length);
        } while (length > 0);

        {
            concurrency::LockGuard g(spiLock);
            file.close();
        }

        return;
    } else {
        LOG_ERROR("This should not have happened");
        res->println("ERROR: This should not have happened");
    }
}

void handleFormUpload(HTTPRequest *req, HTTPResponse *res)
{

    LOG_DEBUG("Form Upload - Disable keep-alive");
    res->setHeader("Connection", "close");

    // First, we need to check the encoding of the form that we have received.
    // The browser will set the Content-Type request header, so we can use it for that purpose.
    // Then we select the body parser based on the encoding.
    // Actually we do this only for documentary purposes, we know the form is going
    // to be multipart/form-data.
    LOG_DEBUG("Form Upload - Creating body parser reference");
    std::unique_ptr<HTTPBodyParser> parser;
    std::string contentType = req->getHeader("Content-Type");

    // The content type may have additional properties after a semicolon, for example:
    // Content-Type: text/html;charset=utf-8
    // Content-Type: multipart/form-data;boundary=------s0m3w31rdch4r4c73rs
    // As we're interested only in the actual mime _type_, we strip everything after the
    // first semicolon, if one exists:
    size_t semicolonPos = contentType.find(";");
    if (semicolonPos != std::string::npos) {
        contentType.resize(semicolonPos);
    }

    // Now, we can decide based on the content type:
    if (contentType == "multipart/form-data") {
        LOG_DEBUG("Form Upload - multipart/form-data");
        parser.reset(new HTTPMultipartBodyParser(req));
    } else {
        LOG_DEBUG("Unknown POST Content-Type: %s", contentType.c_str());
        return;
    }

    res->println("<html><head><meta http-equiv=\"refresh\" content=\"1;url=/static\" /><title>File "
                 "Upload</title></head><body><h1>File Upload</h1>");

    // We iterate over the fields. Any field with a filename is uploaded.
    // Note that the BodyParser consumes the request body, meaning that you can iterate over the request's
    // fields only a single time. The reason for this is that it allows you to handle large requests
    // which would not fit into memory.
    bool didwrite = false;

    // parser->nextField() will move the parser to the next field in the request body (field meaning a
    // form field, if you take the HTML perspective). After the last field has been processed, nextField()
    // returns false and the while loop ends.
    while (parser->nextField()) {
        // For Multipart data, each field has three properties:
        // The name ("name" value of the <input> tag)
        // The filename (If it was a <input type="file">, this is the filename on the machine of the
        //   user uploading it)
        // The mime type (It is determined by the client. So do not trust this value and blindly start
        //   parsing files only if the type matches)
        std::string name = parser->getFieldName();
        std::string filename = parser->getFieldFilename();
        std::string mimeType = parser->getFieldMimeType();
        // We log all three values, so that you can observe the upload on the serial monitor:
        LOG_DEBUG("handleFormUpload: field name='%s', filename='%s', mimetype='%s'", name.c_str(), filename.c_str(),
                  mimeType.c_str());

        // Double check that it is what we expect
        if (name != "file") {
            LOG_DEBUG("Skip unexpected field");
            res->println("<p>No file found.</p>");
            return;
        }

        // Double check that it is what we expect
        if (filename == "") {
            LOG_DEBUG("Skip unexpected field");
            res->println("<p>No file found.</p>");
            return;
        }

        // Reject filenames containing path separators or dot-components to prevent traversal attacks
        if (filename.find('/') != std::string::npos || filename.find("..") != std::string::npos) {
            LOG_WARN("handleFormUpload: rejected unsafe filename '%s'", filename.c_str());
            res->println("<p>Invalid filename.</p>");
            return;
        }
        std::string pathname = "/static/" + filename;

        // spiLock covers filesystem calls only: the body is read from a socket, and on a shared-bus Ethernet board
        // the receive path needs the lock. Free space is taken once, as nothing else writes while this runs.
        File file;
        size_t freeBytes;
        {
            concurrency::LockGuard g(spiLock);
            // Ensure /static directory exists before writing
            if (!FSCom.exists("/static"))
                FSCom.mkdir("/static");
            // Create a new file to stream the data into
            file = FSCom.open(pathname.c_str(), FILE_O_WRITE);
            freeBytes = FSCom.totalBytes() - FSCom.usedBytes();
        }
        size_t fileLength = 0;
        didwrite = true;

        // With endOfField you can check whether the end of field has been reached or if there's
        // still data pending. With multipart bodies, you cannot know the field size in advance.
        while (!parser->endOfField()) {
            esp_task_wdt_reset();

            byte buf[512];
            size_t readLength = parser->read(buf, 512);

            // Abort the transfer if there is less than 50k space left on the filesystem, or a write comes up short.
            const bool full = fileLength + readLength + 51200 > freeBytes;
            size_t written = 0;
            if (!full) {
                concurrency::LockGuard g(spiLock);
                written = file.write(buf, readLength);
            }
            if (full || written != readLength) {
                {
                    concurrency::LockGuard g(spiLock);
                    file.flush();
                    file.close();
                }
                res->println(full ? "<p>Write aborted! Reserving 50k on filesystem.</p>" : "<p>Write failed.</p>");
                return;
            }
            fileLength += readLength;
            LOG_DEBUG("File Length %i", fileLength);
        }

        {
            concurrency::LockGuard g(spiLock);
            file.flush();
            file.close();
        }

        res->printf("<p>Saved %d bytes to %s</p>", (int)fileLength, pathname.c_str());
    }
    if (!didwrite) {
        res->println("<p>Did not write any file</p>");
    }
    res->println("</body></html>");
}

void handleReport(HTTPRequest *req, HTTPResponse *res)
{
    ResourceParameters *params = req->getParams();
    std::string content;

    if (!params->getQueryParameter("content", content)) {
        content = "json";
    }

    if (content == "json") {
        res->setHeader("Content-Type", "application/json");
        res->setHeader("Access-Control-Allow-Origin", "*");
        res->setHeader("Access-Control-Allow-Methods", "GET");
    } else {
        res->setHeader("Content-Type", "text/html");
        res->println("<pre>");
    }

    auto arrayFromLog = [](const uint32_t *logArray, int count) -> std::string {
        std::string s = "[";
        for (int i = 0; i < count; i++) {
            if (i)
                s += ",";
            s += jsonNum((int)logArray[i]);
        }
        s += "]";
        return s;
    };

    // One constant sizes the buffer and the count, so they cannot drift. Buffer is per call, so a
    // report that fails emits zeros rather than the previous type's data.
    constexpr size_t periods = AirTime::getPeriodsToLog();
    auto reportFor = [&](reportTypes reportType) {
        uint32_t logArray[periods] = {0};
        (void)airTime->airtimeReport(reportType, logArray, periods);
        return arrayFromLog(logArray, (int)periods);
    };

    std::string txLog = reportFor(TX_LOG);
    std::string rxLog = reportFor(RX_LOG);
    std::string rxAllLog = reportFor(RX_ALL_LOG);

    String wifiIPString = WiFi.localIP().toString();
    std::string wifiIP = wifiIPString.c_str();

    spiLock->lock();
    uint64_t fsTotal = FSCom.totalBytes();
    uint64_t fsUsed = FSCom.usedBytes();
    spiLock->unlock();

    // Emit keys in the same alphabetical order as the previous
    // std::map-based JSON output to keep responses byte-compatible.
    std::string out;
    out.reserve(1024);
    out += "{\"data\":{";

    // airtime
    out += "\"airtime\":{";
    out += "\"channel_utilization\":";
    out += jsonNum(airTime->channelUtilizationPercent());
    out += ",\"periods_to_log\":";
    out += jsonNum(airTime->getPeriodsToLog());
    out += ",\"rx_all_log\":";
    out += rxAllLog;
    out += ",\"rx_log\":";
    out += rxLog;
    out += ",\"seconds_per_period\":";
    out += jsonNum((int)airTime->getSecondsPerPeriod());
    out += ",\"seconds_since_boot\":";
    out += jsonNum((int)airTime->getSecondsSinceBoot());
    out += ",\"tx_log\":";
    out += txLog;
    out += ",\"utilization_tx\":";
    out += jsonNum(airTime->utilizationTXPercent());
    out += "}";

    // device
    out += ",\"device\":{\"reboot_counter\":";
    out += jsonNum((int)myNodeInfo.reboot_count);
    out += "}";

    // memory
    out += ",\"memory\":{";
    out += "\"fs_free\":";
    out += jsonNum((int)(fsTotal - fsUsed));
    out += ",\"fs_total\":";
    out += jsonNum((int)fsTotal);
    out += ",\"fs_used\":";
    out += jsonNum((int)fsUsed);
    out += ",\"heap_free\":";
    out += jsonNum((int)memGet.getFreeHeap());
    out += ",\"heap_total\":";
    out += jsonNum((int)memGet.getHeapSize());
    out += ",\"psram_free\":";
    out += jsonNum((int)memGet.getFreePsram());
    out += ",\"psram_total\":";
    out += jsonNum((int)memGet.getPsramSize());
    out += "}";

    // power (has_* / is_charging were serialized as the strings "true"/"false")
    out += ",\"power\":{";
    out += "\"battery_percent\":";
    out += jsonNum(powerStatus->getBatteryChargePercent());
    out += ",\"battery_voltage_mv\":";
    out += jsonNum(powerStatus->getBatteryVoltageMv());
    out += ",\"has_battery\":";
    out += jsonEscape(BoolToString(powerStatus->getHasBattery()));
    out += ",\"has_usb\":";
    out += jsonEscape(BoolToString(powerStatus->getHasUSB()));
    out += ",\"is_charging\":";
    out += jsonEscape(BoolToString(powerStatus->getIsCharging()));
    out += "}";

    // radio
    out += ",\"radio\":{\"frequency\":";
    out += RadioLibInterface::instance ? jsonNum(RadioLibInterface::instance->getFreq()) : "0";
    out += ",\"lora_channel\":";
    out += RadioLibInterface::instance ? jsonNum((int)RadioLibInterface::instance->getChannelNum() + 1) : "0";
    out += "}";

    // wifi — STA runtime info + AP status
    out += ",\"wifi\":{\"ip\":";
    out += jsonEscape(wifiIP);
    out += ",\"subnet\":";
    out += jsonEscape(WiFi.subnetMask().toString().c_str());
    out += ",\"gateway\":";
    out += jsonEscape(WiFi.gatewayIP().toString().c_str());
    out += ",\"dns\":";
    out += jsonEscape(WiFi.dnsIP().toString().c_str());
    out += ",\"rssi\":";
    out += jsonNum(WiFi.RSSI());
    out += ",\"bssid\":";
    out += jsonEscape(WiFi.BSSIDstr().c_str());
    out += ",\"channel\":";
    out += jsonNum((int)WiFi.channel());
    out += ",\"ap_ip\":";
    out += jsonEscape(WiFi.softAPIP().toString().c_str());
    out += ",\"ap_clients\":";
    out += jsonNum((int)WiFi.softAPgetStationNum());
    out += "}";

    // firmware version and hardware model
    out += ",\"firmware_version\":";
    out += jsonEscape(optstr(APP_VERSION));
    out += ",\"hw_model\":";
    out += jsonNum((int)HW_VENDOR);

    out += "},\"status\":\"ok\"}";

    writeAll(res, out);
}

void handleNodes(HTTPRequest *req, HTTPResponse *res)
{
    ResourceParameters *params = req->getParams();
    std::string content;

    if (!params->getQueryParameter("content", content)) {
        content = "json";
    }

    if (content == "json") {
        res->setHeader("Content-Type", "application/json");
        res->setHeader("Access-Control-Allow-Origin", "*");
        res->setHeader("Access-Control-Allow-Methods", "GET");
    } else {
        res->setHeader("Content-Type", "text/html");
        res->println("<pre>");
    }

    // A couple of kB at a time: the whole body at once asked for a 64 kB block, one write per node
    // asks mbedTLS for a record per node.
    static const size_t NODES_FLUSH_BYTES = 2048;
    std::string out;
    out.reserve(NODES_FLUSH_BYTES + 1024); // a node's worth of headroom past the mark, so no regrowth
    out += "{\"data\":{\"nodes\":[";

    bool firstNode = true;
    uint32_t readIndex = 0;
    const meshtastic_NodeInfoLite *tempNodeInfo = nodeDB->readNextMeshNode(readIndex);
    while (tempNodeInfo != NULL) {
        if (nodeInfoLiteHasUser(tempNodeInfo)) {
            char id[16];
            snprintf(id, sizeof(id), "!%08x", tempNodeInfo->num);

            std::string position;
            if (nodeDB->hasValidPosition(tempNodeInfo)) {
                meshtastic_PositionLite posLite;
                if (nodeDB->copyNodePosition(tempNodeInfo->num, posLite)) {
                    position = "{\"altitude\":";
                    position += jsonNum((int)posLite.altitude);
                    position += ",\"latitude\":";
                    position += jsonNum((float)posLite.latitude_i * 1e-7);
                    position += ",\"longitude\":";
                    position += jsonNum((float)posLite.longitude_i * 1e-7);
                    position += "}";
                } else {
                    position = "null";
                }
            } else {
                position = "null";
            }

            if (!firstNode)
                out += ",";
            firstNode = false;

            // Alphabetical key order matches previous std::map-based output.
            out += "{\"hw_model\":";
            out += jsonNum(tempNodeInfo->hw_model);
            out += ",\"id\":";
            out += jsonEscape(id);
            out += ",\"last_heard\":";
            out += jsonNum((int)tempNodeInfo->last_heard);
            out += ",\"long_name\":";
            out += jsonEscape(tempNodeInfo->long_name);
            out += ",\"mac_address\":";
            out += jsonEscape("00:00:00:00:00:00");
            out += ",\"position\":";
            out += position;
            out += ",\"short_name\":";
            out += jsonEscape(tempNodeInfo->short_name);
            out += ",\"hops_away\":";
            out += tempNodeInfo->has_hops_away ? jsonNum((int)tempNodeInfo->hops_away) : std::string("null");
            out += ",\"snr\":";
            out += jsonNum(tempNodeInfo->snr);
            out += ",\"via_mqtt\":";
            out += jsonEscape(BoolToString(nodeInfoLiteViaMqtt(tempNodeInfo)));
            out += "}";
            if (out.size() >= NODES_FLUSH_BYTES) {
                if (!writeAll(res, out))
                    return;
                out.clear(); // keeps the capacity, so the buffer never grows past the mark
            }
        }
        tempNodeInfo = nodeDB->readNextMeshNode(readIndex);
    }

    out += "]},\"status\":\"ok\"}";
    writeAll(res, out);
}

void handleAdmin(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "text/html");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "GET");

    res->println("<h1>Meshtastic</h1>");
    //    res->println("<a href=/admin/settings>Settings</a><br>");
    //    res->println("<a href=/admin/fs>Manage Web Content</a><br>");
    res->println("<a href=/json/report>Device Report</a><br>");
}

void handleRestart(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "text/html");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "GET");

    res->println("<h1>Meshtastic</h1>");
    res->println("Restarting");

    LOG_DEBUG("Restarted on HTTP(s) Request");
    webServerThread->requestRestart = (millis() / 1000) + 5;
}

static std::string b64Enc(const uint8_t *d, size_t n)
{
    static const char *tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((n + 2) / 3) * 4);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16;
        if (i + 1 < n) v |= (uint32_t)d[i + 1] << 8;
        if (i + 2 < n) v |= (uint32_t)d[i + 2];
        out += tbl[(v >> 18) & 0x3f];
        out += tbl[(v >> 12) & 0x3f];
        out += (i + 1 < n) ? tbl[(v >> 6) & 0x3f] : '=';
        out += (i + 2 < n) ? tbl[v & 0x3f] : '=';
    }
    return out;
}

void handleJsonConfigGet(HTTPRequest *req, HTTPResponse *res)
{
    if (webServerThread)
        webServerThread->markActivity();
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    res->setHeader("Access-Control-Allow-Headers", "Content-Type");
    if (req->getMethod() == "OPTIONS") {
        res->setStatusCode(204);
        res->print("");
        return;
    }
    std::string out = "{\"owner\":{";
    out += "\"id\":" + jsonEscape(owner.id);
    out += ",\"long_name\":" + jsonEscape(owner.long_name);
    out += ",\"short_name\":" + jsonEscape(owner.short_name);
    out += "},\"device\":{\"role\":";
    out += jsonNum((int)config.device.role);
    out += "},\"lora\":{\"region\":";
    out += jsonNum((int)config.lora.region);
    out += ",\"modem_preset\":";
    out += jsonNum((int)config.lora.modem_preset);
    out += ",\"hop_limit\":";
    out += jsonNum((int)config.lora.hop_limit);
    out += ",\"tx_power\":";
    out += jsonNum((int)config.lora.tx_power);
    out += ",\"channel_num\":";
    out += jsonNum((int)config.lora.channel_num);
    out += "},\"network\":{\"wifi_enabled\":";
    out += config.network.wifi_enabled ? "true" : "false";
    out += ",\"wifi_ssid\":" + jsonEscape(config.network.wifi_ssid);
    out += ",\"ap_enabled\":";
    out += getApEnabled() ? "true" : "false";
    out += ",\"ap_ssid\":";
    out += jsonEscape(getApSsid());
    out += ",\"ap_psk_set\":";
    out += (*getApPsk()) ? "true" : "false";
    out += ",\"ntp_server\":" + jsonEscape(config.network.ntp_server);
    out += ",\"address_mode\":";
    out += jsonNum((int)config.network.address_mode);
#if HAS_ETHERNET
    out += ",\"eth_enabled\":";
    out += config.network.eth_enabled ? "true" : "false";
    // Static IP fields (always present so the dashboard can display them)
    char ipbuf[16];
    const auto &ip4 = config.network.ipv4_config;
    snprintf(ipbuf, sizeof(ipbuf), "%u.%u.%u.%u", ip4.ip & 0xFF, (ip4.ip >> 8) & 0xFF, (ip4.ip >> 16) & 0xFF, (ip4.ip >> 24) & 0xFF);
    out += ",\"eth_ip\":" + jsonEscape(ipbuf);
    snprintf(ipbuf, sizeof(ipbuf), "%u.%u.%u.%u", ip4.subnet & 0xFF, (ip4.subnet >> 8) & 0xFF, (ip4.subnet >> 16) & 0xFF, (ip4.subnet >> 24) & 0xFF);
    out += ",\"eth_subnet\":" + jsonEscape(ipbuf);
    snprintf(ipbuf, sizeof(ipbuf), "%u.%u.%u.%u", ip4.gateway & 0xFF, (ip4.gateway >> 8) & 0xFF, (ip4.gateway >> 16) & 0xFF, (ip4.gateway >> 24) & 0xFF);
    out += ",\"eth_gateway\":" + jsonEscape(ipbuf);
    snprintf(ipbuf, sizeof(ipbuf), "%u.%u.%u.%u", ip4.dns & 0xFF, (ip4.dns >> 8) & 0xFF, (ip4.dns >> 16) & 0xFF, (ip4.dns >> 24) & 0xFF);
    out += ",\"eth_dns\":" + jsonEscape(ipbuf);
#else
    out += ",\"eth_enabled\":false";
#endif
    out += "}";
    // bluetooth
    out += ",\"bluetooth\":{\"enabled\":";
    out += config.bluetooth.enabled ? "true" : "false";
    out += ",\"mode\":";
    out += jsonNum((int)config.bluetooth.mode);
    out += ",\"fixed_pin\":";
    out += jsonNum((int)config.bluetooth.fixed_pin);
    out += "}";
    // position
    out += ",\"position\":{\"gps_enabled\":";
    out += config.position.gps_enabled ? "true" : "false";
    out += ",\"gps_mode\":";
    out += jsonNum((int)config.position.gps_mode);
    out += ",\"fixed_position\":";
    out += config.position.fixed_position ? "true" : "false";
    out += ",\"position_broadcast_secs\":";
    out += jsonNum((int)config.position.position_broadcast_secs);
    out += ",\"gps_update_interval\":";
    out += jsonNum((int)config.position.gps_update_interval);
    out += "}";
    // power
    out += ",\"power\":{\"is_power_saving\":";
    out += config.power.is_power_saving ? "true" : "false";
    out += ",\"on_battery_shutdown_after_secs\":";
    out += jsonNum((int)config.power.on_battery_shutdown_after_secs);
    out += ",\"wait_bluetooth_secs\":";
    out += jsonNum((int)config.power.wait_bluetooth_secs);
    out += ",\"ls_secs\":";
    out += jsonNum((int)config.power.ls_secs);
    out += ",\"min_wake_secs\":";
    out += jsonNum((int)config.power.min_wake_secs);
    out += "}";
    // mqtt
    out += ",\"mqtt\":{\"enabled\":";
    out += moduleConfig.mqtt.enabled ? "true" : "false";
    out += ",\"address\":" + jsonEscape(moduleConfig.mqtt.address);
    out += ",\"username\":" + jsonEscape(moduleConfig.mqtt.username);
    out += ",\"encryption_enabled\":";
    out += moduleConfig.mqtt.encryption_enabled ? "true" : "false";
    out += ",\"tls_enabled\":";
    out += moduleConfig.mqtt.tls_enabled ? "true" : "false";
    out += ",\"root\":" + jsonEscape(moduleConfig.mqtt.root);
    out += ",\"map_reporting_enabled\":";
    out += moduleConfig.mqtt.map_reporting_enabled ? "true" : "false";
    out += ",\"proxy_to_client_enabled\":";
    out += moduleConfig.mqtt.proxy_to_client_enabled ? "true" : "false";
    out += "}";
    // telemetry
    out += ",\"telemetry\":{\"device_update_interval\":";
    out += jsonNum((int)moduleConfig.telemetry.device_update_interval);
    out += ",\"environment_update_interval\":";
    out += jsonNum((int)moduleConfig.telemetry.environment_update_interval);
    out += ",\"environment_measurement_enabled\":";
    out += moduleConfig.telemetry.environment_measurement_enabled ? "true" : "false";
    out += ",\"air_quality_enabled\":";
    out += moduleConfig.telemetry.air_quality_enabled ? "true" : "false";
    out += ",\"air_quality_interval\":";
    out += jsonNum((int)moduleConfig.telemetry.air_quality_interval);
    out += ",\"device_telemetry_enabled\":";
    out += moduleConfig.telemetry.device_telemetry_enabled ? "true" : "false";
    out += "}";
    // store_forward
    out += ",\"store_forward\":{\"enabled\":";
    out += moduleConfig.store_forward.enabled ? "true" : "false";
    out += ",\"is_server\":";
    out += moduleConfig.store_forward.is_server ? "true" : "false";
    out += ",\"heartbeat\":";
    out += moduleConfig.store_forward.heartbeat ? "true" : "false";
    out += ",\"records\":";
    out += jsonNum((int)moduleConfig.store_forward.records);
    out += ",\"history_return_max\":";
    out += jsonNum((int)moduleConfig.store_forward.history_return_max);
    out += ",\"history_return_window\":";
    out += jsonNum((int)moduleConfig.store_forward.history_return_window);
    out += "}";
    // map_report
    out += ",\"map_report\":{\"publish_telemetry_over_mqtt\":";
    out += moduleConfig.mqtt.map_report_settings.should_report_location ? "true" : "false";
    out += ",\"publish_interval_secs\":";
    out += jsonNum((int)moduleConfig.mqtt.map_report_settings.publish_interval_secs);
    out += ",\"position_precision\":";
    out += jsonNum((int)moduleConfig.mqtt.map_report_settings.position_precision);
    out += "}";
    // range_test
    out += ",\"range_test\":{\"enabled\":";
    out += moduleConfig.range_test.enabled ? "true" : "false";
    out += ",\"sender\":";
    out += jsonNum((int)moduleConfig.range_test.sender);
    out += ",\"save\":";
    out += moduleConfig.range_test.save ? "true" : "false";
    out += "}";
    // channels
    out += ",\"channels\":[";
    bool firstCh = true;
    for (int i = 0; i < 8; i++) {
        const auto &ch = channelFile.channels[i];
        if (ch.role == meshtastic_Channel_Role_DISABLED)
            continue;
        if (!firstCh)
            out += ",";
        firstCh = false;
        out += "{\"index\":";
        out += jsonNum(i);
        out += ",\"role\":";
        out += jsonNum((int)ch.role);
        if (ch.has_settings) {
            out += ",\"name\":" + jsonEscape(ch.settings.name);
            out += ",\"uplink_enabled\":";
            out += ch.settings.uplink_enabled ? "true" : "false";
            out += ",\"downlink_enabled\":";
            out += ch.settings.downlink_enabled ? "true" : "false";
            out += ",\"psk_b64\":\"";
            out += b64Enc(ch.settings.psk.bytes, ch.settings.psk.size);
            out += "\"";
            // psk as byte array for JS _pskLabel()
            out += ",\"psk\":[";
            for (pb_size_t b = 0; b < ch.settings.psk.size; b++) {
                if (b > 0) out += ",";
                out += jsonNum((int)ch.settings.psk.bytes[b]);
            }
            out += "]";
        }
        out += "}";
    }
    out += "]";
    out += ",\"status\":\"ok\"}";
    writeAll(res, out);
}

void handleJsonConfigPost(HTTPRequest *req, HTTPResponse *res)
{
    if (webServerThread)
        webServerThread->markActivity();
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");

    HTTPURLEncodedBodyParser parser(req);
    bool ownerChanged = false;
    bool configChanged = false;
    bool moduleConfigChanged = false;
    bool channelsChanged = false;
    double fixedLat = 0, fixedLon = 0;
    int32_t fixedAlt = 0;
    bool fixedLatSet = false, fixedLonSet = false;

    while (parser.nextField()) {
        std::string name = parser.getFieldName();
        char val[128] = {0};
        size_t total = 0;
        while (!parser.endOfField()) {
            byte buf[64];
            size_t n = parser.read(buf, sizeof(buf) - 1);
            if (n > 0 && total + n < sizeof(val) - 1) {
                memcpy(val + total, buf, n);
                total += n;
            }
        }
        val[total] = 0;

        if (name == "long_name") {
            strncpy(owner.long_name, val, sizeof(owner.long_name) - 1);
            owner.long_name[sizeof(owner.long_name) - 1] = 0;
            ownerChanged = true;
        } else if (name == "short_name") {
            strncpy(owner.short_name, val, sizeof(owner.short_name) - 1);
            owner.short_name[sizeof(owner.short_name) - 1] = 0;
            ownerChanged = true;
        } else if (name == "role") {
            config.device.role = (meshtastic_Config_DeviceConfig_Role)atoi(val);
            configChanged = true;
        } else if (name == "wifi_enabled") {
            config.network.wifi_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            configChanged = true;
        } else if (name == "wifi_ssid") {
            strncpy(config.network.wifi_ssid, val, sizeof(config.network.wifi_ssid) - 1);
            config.network.wifi_ssid[sizeof(config.network.wifi_ssid) - 1] = 0;
            configChanged = true;
        } else if (name == "wifi_psk") {
            if (strlen(val) > 0) {
                strncpy(config.network.wifi_psk, val, sizeof(config.network.wifi_psk) - 1);
                config.network.wifi_psk[sizeof(config.network.wifi_psk) - 1] = 0;
                configChanged = true;
            }
        } else if (name == "ap_psk") {
            setApPsk(val);
        } else if (name == "ntp_server") {
            strncpy(config.network.ntp_server, val, sizeof(config.network.ntp_server) - 1);
            config.network.ntp_server[sizeof(config.network.ntp_server) - 1] = 0;
            configChanged = true;
        } else if (name == "address_mode") {
            config.network.address_mode = (meshtastic_Config_NetworkConfig_AddressMode)atoi(val);
            configChanged = true;
#if HAS_ETHERNET
        } else if (name == "eth_enabled") {
            config.network.eth_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            configChanged = true;
        } else if (name == "eth_ip") {
            uint32_t a,b,c,d; if(sscanf(val,"%u.%u.%u.%u",&a,&b,&c,&d)==4) config.network.ipv4_config.ip=a|(b<<8)|(c<<16)|(d<<24);
            configChanged = true;
        } else if (name == "eth_subnet") {
            uint32_t a,b,c,d; if(sscanf(val,"%u.%u.%u.%u",&a,&b,&c,&d)==4) config.network.ipv4_config.subnet=a|(b<<8)|(c<<16)|(d<<24);
            configChanged = true;
        } else if (name == "eth_gateway") {
            uint32_t a,b,c,d; if(sscanf(val,"%u.%u.%u.%u",&a,&b,&c,&d)==4) config.network.ipv4_config.gateway=a|(b<<8)|(c<<16)|(d<<24);
            configChanged = true;
        } else if (name == "eth_dns") {
            uint32_t a,b,c,d; if(sscanf(val,"%u.%u.%u.%u",&a,&b,&c,&d)==4) config.network.ipv4_config.dns=a|(b<<8)|(c<<16)|(d<<24);
            configChanged = true;
#endif
        } else if (name == "region") {
            config.lora.region = (meshtastic_Config_LoRaConfig_RegionCode)atoi(val);
            configChanged = true;
        } else if (name == "modem_preset") {
            config.lora.modem_preset = (meshtastic_Config_LoRaConfig_ModemPreset)atoi(val);
            configChanged = true;
        } else if (name == "hop_limit") {
            config.lora.hop_limit = (uint32_t)atoi(val);
            configChanged = true;
        } else if (name == "tx_power") {
            config.lora.tx_power = (int8_t)atoi(val);
            configChanged = true;
        } else if (name == "ble_enabled") {
            config.bluetooth.enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            configChanged = true;
        } else if (name == "ble_mode") {
            config.bluetooth.mode = (meshtastic_Config_BluetoothConfig_PairingMode)atoi(val);
            configChanged = true;
        } else if (name == "ble_fixed_pin") {
            config.bluetooth.fixed_pin = (uint32_t)atol(val);
            configChanged = true;
        } else if (name == "gps_enabled") {
            config.position.gps_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            configChanged = true;
        } else if (name == "gps_mode") {
            config.position.gps_mode = (meshtastic_Config_PositionConfig_GpsMode)atoi(val);
            configChanged = true;
        } else if (name == "fixed_position") {
            config.position.fixed_position = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            configChanged = true;
        } else if (name == "fixed_lat") {
            fixedLat = strtod(val, nullptr); fixedLatSet = true;
        } else if (name == "fixed_lon") {
            fixedLon = strtod(val, nullptr); fixedLonSet = true;
        } else if (name == "fixed_alt") {
            fixedAlt = (int32_t)atol(val);
        } else if (name == "position_broadcast_secs") {
            config.position.position_broadcast_secs = (uint32_t)atol(val);
            configChanged = true;
        } else if (name == "gps_update_interval") {
            config.position.gps_update_interval = (uint32_t)atol(val);
            configChanged = true;
        } else if (name == "is_power_saving") {
            config.power.is_power_saving = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            configChanged = true;
        } else if (name == "on_battery_shutdown_after_secs") {
            config.power.on_battery_shutdown_after_secs = (uint32_t)atol(val);
            configChanged = true;
        } else if (name == "wait_bluetooth_secs") {
            config.power.wait_bluetooth_secs = (uint32_t)atol(val);
            configChanged = true;
        } else if (name == "ls_secs") {
            config.power.ls_secs = (uint32_t)atol(val);
            configChanged = true;
        } else if (name == "min_wake_secs") {
            config.power.min_wake_secs = (uint32_t)atol(val);
            configChanged = true;
        } else if (name == "mqtt_enabled") {
            moduleConfig.mqtt.enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "mqtt_address") {
            strncpy(moduleConfig.mqtt.address, val, sizeof(moduleConfig.mqtt.address) - 1);
            moduleConfig.mqtt.address[sizeof(moduleConfig.mqtt.address) - 1] = 0;
            moduleConfigChanged = true;
        } else if (name == "mqtt_username") {
            strncpy(moduleConfig.mqtt.username, val, sizeof(moduleConfig.mqtt.username) - 1);
            moduleConfig.mqtt.username[sizeof(moduleConfig.mqtt.username) - 1] = 0;
            moduleConfigChanged = true;
        } else if (name == "mqtt_password") {
            if (strlen(val) > 0) {
                strncpy(moduleConfig.mqtt.password, val, sizeof(moduleConfig.mqtt.password) - 1);
                moduleConfig.mqtt.password[sizeof(moduleConfig.mqtt.password) - 1] = 0;
                moduleConfigChanged = true;
            }
        } else if (name == "mqtt_encryption_enabled") {
            moduleConfig.mqtt.encryption_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "mqtt_tls_enabled") {
            moduleConfig.mqtt.tls_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "mqtt_root") {
            strncpy(moduleConfig.mqtt.root, val, sizeof(moduleConfig.mqtt.root) - 1);
            moduleConfig.mqtt.root[sizeof(moduleConfig.mqtt.root) - 1] = 0;
            moduleConfigChanged = true;
        } else if (name == "mqtt_map_reporting_enabled") {
            moduleConfig.mqtt.map_reporting_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "telemetry_device_update_interval") {
            moduleConfig.telemetry.device_update_interval = (uint32_t)atol(val);
            moduleConfigChanged = true;
        } else if (name == "telemetry_environment_update_interval") {
            moduleConfig.telemetry.environment_update_interval = (uint32_t)atol(val);
            moduleConfigChanged = true;
        } else if (name == "telemetry_environment_enabled") {
            moduleConfig.telemetry.environment_measurement_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "telemetry_air_quality_enabled") {
            moduleConfig.telemetry.air_quality_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "telemetry_device_enabled") {
            moduleConfig.telemetry.device_telemetry_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "sf_enabled") {
            moduleConfig.store_forward.enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "sf_is_server") {
            moduleConfig.store_forward.is_server = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "sf_heartbeat") {
            moduleConfig.store_forward.heartbeat = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "sf_records") {
            moduleConfig.store_forward.records = (uint32_t)atol(val);
            moduleConfigChanged = true;
        } else if (name == "sf_history_return_max") {
            moduleConfig.store_forward.history_return_max = (uint32_t)atol(val);
            moduleConfigChanged = true;
        } else if (name == "sf_history_return_window") {
            moduleConfig.store_forward.history_return_window = (uint32_t)atol(val);
            moduleConfigChanged = true;
        } else if (name == "rt_enabled") {
            moduleConfig.range_test.enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "rt_sender") {
            moduleConfig.range_test.sender = (uint32_t)atol(val);
            moduleConfigChanged = true;
        } else if (name == "rt_save") {
            moduleConfig.range_test.save = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfigChanged = true;
        } else if (name == "map_report_location") {
            moduleConfig.mqtt.map_report_settings.should_report_location = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
            moduleConfig.mqtt.has_map_report_settings = true;
            moduleConfigChanged = true;
        } else if (name == "map_report_interval") {
            moduleConfig.mqtt.map_report_settings.publish_interval_secs = (uint32_t)atol(val);
            moduleConfig.mqtt.has_map_report_settings = true;
            moduleConfigChanged = true;
        } else if (name == "map_report_precision") {
            moduleConfig.mqtt.map_report_settings.position_precision = (uint32_t)atol(val);
            moduleConfig.mqtt.has_map_report_settings = true;
            moduleConfigChanged = true;
        } else if (name.size() > 3 && name[0] == 'c' && name[1] == 'h' && isdigit(name[2])) {
            // ch{idx}_name / ch{idx}_role / ch{idx}_uplink / ch{idx}_downlink / ch{idx}_psk
            int idx = name[2] - '0';
            if (idx >= 0 && idx < 8) {
                std::string field = name.substr(4); // skip "ch0_"
                auto &ch = channelFile.channels[idx];
                ch.has_settings = true;
                if (field == "name") {
                    strncpy(ch.settings.name, val, sizeof(ch.settings.name) - 1);
                    ch.settings.name[sizeof(ch.settings.name) - 1] = 0;
                    channelsChanged = true;
                } else if (field == "role") {
                    ch.role = (meshtastic_Channel_Role)atoi(val);
                    channelsChanged = true;
                } else if (field == "uplink") {
                    ch.settings.uplink_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
                    channelsChanged = true;
                } else if (field == "downlink") {
                    ch.settings.downlink_enabled = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
                    channelsChanged = true;
                } else if (field == "psk") {
                    if (strcmp(val, "default") == 0) {
                        ch.settings.psk.bytes[0] = 1;
                        ch.settings.psk.size = 1;
                        channelsChanged = true;
                    } else if (strcmp(val, "none") == 0) {
                        ch.settings.psk.size = 0;
                        channelsChanged = true;
                    } else if (strcmp(val, "random") == 0) {
                        esp_fill_random(ch.settings.psk.bytes, 32);
                        ch.settings.psk.size = 32;
                        channelsChanged = true;
                    } else if (strlen(val) > 0) {
                        // base64 custom PSK
                        static const int8_t dtbl[256] = {
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
                            52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
                            -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
                            15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
                            -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
                            41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                            -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
                        };
                        size_t vlen = strlen(val);
                        pb_size_t out_sz = 0;
                        uint8_t psk_buf[32];
                        for (size_t bi = 0; bi + 3 < vlen && out_sz < 32; bi += 4) {
                            int8_t a=dtbl[(uint8_t)val[bi]], b=dtbl[(uint8_t)val[bi+1]];
                            int8_t c=dtbl[(uint8_t)val[bi+2]], d=dtbl[(uint8_t)val[bi+3]];
                            if (a<0||b<0) break;
                            psk_buf[out_sz++] = (uint8_t)((a<<2)|(b>>4));
                            if (c>=0 && out_sz<32) psk_buf[out_sz++] = (uint8_t)((b<<4)|(c>>2));
                            if (d>=0 && out_sz<32) psk_buf[out_sz++] = (uint8_t)((c<<6)|d);
                        }
                        if (out_sz > 0) {
                            memcpy(ch.settings.psk.bytes, psk_buf, out_sz);
                            ch.settings.psk.size = out_sz;
                            channelsChanged = true;
                        }
                    }
                }
            }
        }
    }

    // Apply fixed position coordinates if both lat and lon were provided
    if (fixedLatSet && fixedLonSet && fixedLat >= -90.0 && fixedLat <= 90.0 &&
        fixedLon >= -180.0 && fixedLon <= 180.0) {
        meshtastic_Position fixPos = meshtastic_Position_init_default;
        fixPos.latitude_i  = (int32_t)(fixedLat * 1e7);
        fixPos.longitude_i = (int32_t)(fixedLon * 1e7);
        fixPos.altitude    = fixedAlt;
        fixPos.has_altitude = fixedAlt != 0;
        fixPos.time        = getValidTime(RTCQualityFromNet, false);
        fixPos.timestamp   = fixPos.time;
        meshtastic_NodeInfoLite *myNode = nodeDB->getMeshNode(nodeDB->getNodeNum());
        if (myNode) {
            nodeDB->updatePosition(nodeDB->getNodeNum(), fixPos, RX_SRC_LOCAL);
            nodeDB->setLocalPosition(fixPos);
        }
        config.position.fixed_position = true;
        configChanged = true;
        nodeDB->saveToDisk(SEGMENT_NODEDATABASE); // persist nodePositions so coords survive reboot
#if !MESHTASTIC_EXCLUDE_GPS
        if (positionModule)
            positionModule->sendOurPosition(); // immediate LoRa broadcast; don't wait the 6h stationary floor
#endif
    }

    int saved = 0;
    if (ownerChanged) {
        nodeDB->saveToDisk(SEGMENT_DEVICESTATE);
        saved++;
    }
    if (configChanged) {
        nodeDB->saveToDisk(SEGMENT_CONFIG);
        saved++;
    }
    if (moduleConfigChanged) {
        nodeDB->saveToDisk(SEGMENT_MODULECONFIG);
        saved++;
    }
    if (channelsChanged) {
        nodeDB->saveToDisk(SEGMENT_CHANNELS);
        saved++;
    }

    std::string out = "{\"saved\":";
    out += jsonNum(saved);
    out += ",\"status\":\"ok\",\"note\":\"Reboot device to apply changes\"}";
    writeAll(res, out);
}

void handleJsonMqttTest(HTTPRequest *req, HTTPResponse *res)
{
    if (webServerThread)
        webServerThread->markActivity();
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
    if (req->getMethod() == "OPTIONS") {
        res->setStatusCode(204);
        res->print("");
        return;
    }
#if HAS_WIFI
    // Read optional address/tls overrides from POST body (form values not yet saved)
    char bodyAddr[256] = {0};
    bool bodyTls = false;
    bool hasTlsOverride = false;
    {
        HTTPURLEncodedBodyParser parser(req);
        while (parser.nextField()) {
            std::string name = parser.getFieldName();
            char val[256] = {0};
            size_t total = 0;
            while (!parser.endOfField()) {
                byte buf[64];
                size_t n = parser.read(buf, sizeof(buf) - 1);
                if (n > 0 && total + n < sizeof(val) - 1) {
                    memcpy(val + total, buf, n);
                    total += n;
                }
            }
            val[total] = 0;
            if (name == "address" && val[0]) {
                strncpy(bodyAddr, val, sizeof(bodyAddr) - 1);
            } else if (name == "tls_enabled") {
                bodyTls = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
                hasTlsOverride = true;
            }
        }
    }
    const char *addr = bodyAddr[0] ? bodyAddr : (moduleConfig.mqtt.address[0] ? moduleConfig.mqtt.address : "mqtt.meshtastic.org");
    bool tlsOn = hasTlsOverride ? bodyTls : moduleConfig.mqtt.tls_enabled;
    uint16_t port = tlsOn ? 8883 : 1883;
    WiFiClient client;
    uint32_t t0 = millis();
    bool ok = client.connect(addr, port, 4000);
    uint32_t latency = millis() - t0;
    if (ok) client.stop();
    std::string out = "{\"reachable\":";
    out += ok ? "true" : "false";
    out += ",\"latency_ms\":";
    out += jsonNum((int)latency);
    out += ",\"host\":";
    out += jsonEscape(addr);
    out += ",\"port\":";
    out += jsonNum((int)port);
    out += ",\"status\":\"ok\"}";
    writeAll(res, out);
#else
    writeAll(res, "{\"reachable\":false,\"status\":\"ok\",\"note\":\"WiFi not available\"}");
#endif
}

void handleJsonApApply(HTTPRequest *req, HTTPResponse *res)
{
    if (webServerThread)
        webServerThread->markActivity();
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
    if (req->getMethod() == "OPTIONS") {
        res->setStatusCode(204);
        res->print("");
        return;
    }
#if HAS_WIFI
    bool en = getApEnabled();
    char psk[65] = {0};
    bool hasPsk = false;

    HTTPURLEncodedBodyParser parser(req);
    while (parser.nextField()) {
        std::string name = parser.getFieldName();
        char val[128] = {0};
        size_t total = 0;
        while (!parser.endOfField()) {
            byte buf[64];
            size_t n = parser.read(buf, sizeof(buf) - 1);
            if (n > 0 && total + n < sizeof(val) - 1) {
                memcpy(val + total, buf, n);
                total += n;
            }
        }
        val[total] = 0;
        if (name == "enabled") {
            en = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
        } else if (name == "psk") {
            strncpy(psk, val, sizeof(psk) - 1);
            hasPsk = true;
        }
    }

    applyApLive(en, hasPsk ? psk : nullptr);

    std::string out = "{\"status\":\"ok\",\"enabled\":";
    out += en ? "true" : "false";
    out += ",\"ssid\":";
    out += jsonEscape(getApSsid());
    out += ",\"psk_set\":";
    out += (*getApPsk()) ? "true" : "false";
    out += ",\"ap_ip\":";
    out += jsonEscape(WiFi.softAPIP().toString().c_str());
    out += ",\"ap_clients\":";
    out += jsonNum((int)WiFi.softAPgetStationNum());
    out += "}";
    writeAll(res, out);
#else
    writeAll(res, "{\"status\":\"error\",\"note\":\"WiFi not available\"}");
#endif
}

void handleJsonFactoryReset(HTTPRequest *req, HTTPResponse *res)
{
    if (webServerThread)
        webServerThread->markActivity();
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
    if (req->getMethod() == "OPTIONS") {
        res->setStatusCode(204);
        res->print("");
        return;
    }
    nodeDB->factoryReset();
    writeAll(res, "{\"status\":\"ok\",\"note\":\"Factory reset complete, rebooting\"}");
    webServerThread->requestRestart = (millis() / 1000) + 3;
}

void handleScanNetworks(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "GET");
    // res->setHeader("Content-Type", "text/html");

    int n = WiFi.scanNetworks();

    std::string out = "{\"data\":[";
    bool firstNet = true;
    if (n > 0) {
        for (int i = 0; i < n; ++i) {
            char ssidArray[50];
            // The previous implementation pre-escaped quotes before handing
            // the value to the JSON serializer; preserve that (byte-compatible
            // even if it double-encodes a quote) so existing clients are not
            // affected by this refactor.
            String ssidString = String(WiFi.SSID(i));
            ssidString.replace("\"", "\\\"");
            ssidString.toCharArray(ssidArray, 50);

            if (WiFi.encryptionType(i) != WIFI_AUTH_OPEN) {
                if (!firstNet)
                    out += ",";
                firstNet = false;
                out += "{\"rssi\":";
                out += jsonNum((int)WiFi.RSSI(i));
                out += ",\"ssid\":";
                out += jsonEscape(ssidArray);
                out += "}";
            }
            // Yield some cpu cycles to IP stack.
            //   This is important in case the list is large and it takes us time to return
            //   to the main loop.
            yield();
        }
    }
    out += "],\"status\":\"ok\"}";
    writeAll(res, out);
}

// POST /json/send  — {"text":"hello","channel":0,"to":4294967295}
void handleJsonSend(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
    res->setHeader("Access-Control-Allow-Headers", "Content-Type");

    if (req->getMethod() == "OPTIONS") {
        res->setStatusCode(204);
        res->print("");
        return;
    }

    // Read raw request body
    std::string body;
    uint8_t buf[64];
    while (!req->requestComplete()) {
        size_t n = req->readBytes(buf, sizeof(buf));
        if (n == 0) break;
        body.append((char *)buf, n);
    }

    // Extract fields from JSON (minimal parser — avoids pulling in ArduinoJson)
    auto jsonStr = [&](const char *key) -> std::string {
        std::string k = std::string("\"") + key + "\":\"";
        size_t p = body.find(k);
        if (p == std::string::npos) return "";
        p += k.size();
        // Scan for closing quote, respecting backslash escapes
        std::string val;
        while (p < body.size() && body[p] != '"') {
            if (body[p] == '\\' && p + 1 < body.size()) {
                char esc = body[p + 1];
                if (esc == '"' || esc == '\\' || esc == '/')  val += esc;
                else if (esc == 'n') val += '\n';
                else if (esc == 'r') val += '\r';
                else if (esc == 't') val += '\t';
                else { val += '\\'; val += esc; }
                p += 2;
            } else {
                val += body[p++];
            }
        }
        return val;
    };
    auto jsonNum = [&](const char *key, long def) -> long {
        std::string k = std::string("\"") + key + "\":";
        size_t p = body.find(k);
        if (p == std::string::npos) return def;
        p += k.size();
        while (p < body.size() && body[p] == ' ') p++;
        if (p < body.size() && body[p] == '"') { p++; }
        // strtol overflows for NODENUM_BROADCAST (0xFFFFFFFF) on 32-bit long; use strtoul.
        return (long)strtoul(body.c_str() + p, nullptr, 10);
    };

    std::string text = jsonStr("text");
    if (text.empty()) {
        writeAll(res, "{\"rc\":1,\"error\":\"text field required\"}");
        return;
    }

    uint8_t channel = (uint8_t)jsonNum("channel", 0);
    uint32_t to     = (uint32_t)jsonNum("to", NODENUM_BROADCAST);

    // Build the packet — use router->allocForSending() so from/id/hop_limit/rx_time are set correctly.
    // allocZeroed() leaves id=0 which the mesh dedup cache treats as a repeated packet, silently
    // dropping every message after the first one sent via this endpoint.
    meshtastic_MeshPacket *p = router->allocForSending();
    if (!p) {
        writeAll(res, "{\"rc\":1,\"error\":\"packet pool exhausted\"}");
        return;
    }

    p->to         = to;
    p->channel    = channel;
    p->want_ack   = false;
    p->hop_limit  = Default::getConfiguredOrDefaultHopLimit(config.lora.hop_limit);
    p->decoded.has_bitfield = true;
    p->decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    size_t len = text.size();
    if (len > sizeof(p->decoded.payload.bytes) - 1)
        len = sizeof(p->decoded.payload.bytes) - 1;
    memcpy(p->decoded.payload.bytes, text.c_str(), len);
    p->decoded.payload.size = len;
    p->which_payload_variant = meshtastic_MeshPacket_decoded_tag;

    service->sendToMesh(p, RX_SRC_LOCAL, true);

    writeAll(res, "{\"rc\":0,\"status\":\"ok\"}");
}

// ---------------------------------------------------------------------------
// GET /json/messages — ring buffer of recently received text messages
// ---------------------------------------------------------------------------

#define WEB_MSG_BUF_SIZE 32

struct WebMsg {
    uint32_t from;
    uint32_t to;
    uint8_t  channel;
    uint32_t rxTime;
    char     text[241];
};

static WebMsg webMsgBuf[WEB_MSG_BUF_SIZE];
static uint8_t webMsgHead = 0; // next write slot
static uint8_t webMsgCount = 0;

void webMsgStore(const meshtastic_MeshPacket *p)
{
    if (!p || p->which_payload_variant != meshtastic_MeshPacket_decoded_tag)
        return;
    if (p->decoded.portnum != meshtastic_PortNum_TEXT_MESSAGE_APP)
        return;
    size_t len = p->decoded.payload.size;
    if (len == 0 || len > 240)
        return;

    WebMsg &m = webMsgBuf[webMsgHead];
    m.from    = p->from;
    m.to      = p->to;
    m.channel = p->channel;
    m.rxTime  = p->rx_time;
    memcpy(m.text, p->decoded.payload.bytes, len);
    m.text[len] = '\0';

    webMsgHead = (webMsgHead + 1) % WEB_MSG_BUF_SIZE;
    if (webMsgCount < WEB_MSG_BUF_SIZE)
        webMsgCount++;
}

static std::string jsonEscStr(const char *s)
{
    std::string out;
    out.reserve(256);
    out += '"';
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"')       out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c < 0x20)  { out += "\\u00"; char h[3]; snprintf(h, sizeof(h), "%02x", c); out += h; }
        else                out += (char)c;
    }
    out += '"';
    return out;
}

void handleJsonMessages(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");

    std::string out = "{\"messages\":[";
    // Reconstruct in chronological order from the ring buffer
    uint8_t start = webMsgCount < WEB_MSG_BUF_SIZE ? 0 : webMsgHead;
    for (uint8_t i = 0; i < webMsgCount; i++) {
        uint8_t idx = (start + i) % WEB_MSG_BUF_SIZE;
        const WebMsg &m = webMsgBuf[idx];
        char tmp[128];
        if (i > 0) out += ',';
        out += "{\"from\":";
        snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)m.from);
        out += tmp;
        out += ",\"to\":";
        snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)m.to);
        out += tmp;
        out += ",\"ch\":";
        snprintf(tmp, sizeof(tmp), "%u", m.channel);
        out += tmp;
        out += ",\"t\":";
        snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)m.rxTime);
        out += tmp;
        out += ",\"text\":";
        out += jsonEscStr(m.text);
        out += '}';
    }
    out += "],\"status\":\"ok\"}";
    writeAll(res, out);
}

void handleJsonSetPos(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    res->setHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
    if (req->getMethod() == "OPTIONS") {
        res->setStatusCode(204);
        res->print("");
        return;
    }

    // Parse JSON body: {"lat": 43.123, "lon": -80.456, "alt": 0, "fixed": true}
    std::string body;
    {
        byte buf[512];
        size_t readLen = 0;
        while ((readLen = req->readChars((char *)buf, sizeof(buf) - 1)) > 0)
            body.append((char *)buf, readLen);
    }

    auto getNum = [&](const char *key) -> double {
        std::string k = std::string("\"") + key + "\"";
        auto pos = body.find(k);
        if (pos == std::string::npos) return 0.0;
        pos = body.find_first_of("-0123456789.", pos + k.size() + 1);
        if (pos == std::string::npos) return 0.0;
        return strtod(body.c_str() + pos, nullptr);
    };
    auto getBool = [&](const char *key) -> bool {
        std::string k = std::string("\"") + key + "\"";
        auto pos = body.find(k);
        if (pos == std::string::npos) return false;
        pos = body.find_first_not_of(" \t\r\n:", pos + k.size());
        if (pos == std::string::npos) return false;
        return body.compare(pos, 4, "true") == 0;
    };

    double lat = getNum("lat");
    double lon = getNum("lon");
    int32_t alt = (int32_t)getNum("alt");
    bool fixedEnable = getBool("fixed");

    // Clamp coordinates
    if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
        res->setStatusCode(400);
        res->print("{\"status\":\"error\",\"error\":\"invalid coordinates\"}");
        return;
    }

    meshtastic_Position pos = meshtastic_Position_init_default;
    pos.latitude_i  = (int32_t)(lat * 1e7);
    pos.longitude_i = (int32_t)(lon * 1e7);
    pos.altitude    = alt;
    pos.has_altitude = alt != 0;
    pos.time        = getValidTime(RTCQualityFromNet, false);
    pos.timestamp   = pos.time;

    meshtastic_NodeInfoLite *node = nodeDB->getMeshNode(nodeDB->getNodeNum());
    if (node) {
        nodeDB->updatePosition(nodeDB->getNodeNum(), pos, RX_SRC_LOCAL);
        nodeDB->setLocalPosition(pos);
    }
    if (fixedEnable) {
        config.position.fixed_position = true;
        nodeDB->saveToDisk(SEGMENT_CONFIG);
    }
    nodeDB->saveToDisk(SEGMENT_DEVICESTATE | SEGMENT_NODEDATABASE);

    // Broadcast the new position immediately so nearby nodes see it without waiting for the
    // stationary broadcast floor (~6 h). Reset lastGpsSend so the next scheduled tick fires.
#if !MESHTASTIC_EXCLUDE_GPS
    if (positionModule)
        positionModule->sendOurPosition();
#endif

    res->print("{\"status\":\"ok\",\"lat_i\":");
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%d,\"lon_i\":%d,\"alt\":%d}", pos.latitude_i, pos.longitude_i, pos.altitude);
    res->print(tmp);
}

void handleJsonBroadcastPos(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
#if !MESHTASTIC_EXCLUDE_GPS
    if (!positionModule) {
        res->println("{\"status\":\"error\",\"error\":\"position module not running\"}");
        return;
    }
    bool ok = positionModule->sendOurPositionDirect();
    res->print(ok ? "{\"status\":\"ok\"}" : "{\"status\":\"error\",\"error\":\"no valid position\"}");
#else
    res->println("{\"status\":\"error\",\"error\":\"GPS excluded\"}");
#endif
}

void handleJsonModbusGet(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    if (!RS485Module::instance) {
        res->print("{\"channels\":[],\"readings\":[],\"status\":\"ok\"}");
        return;
    }
    std::string out = "{\"channels\":";
    out += RS485Module::instance->jsonChannels();
    out += ",\"readings\":";
    out += RS485Module::instance->jsonReadings();
    out += ",\"status\":\"ok\"}";
    writeAll(res, out);
}

void handleJsonModbusPost(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");
    if (!RS485Module::instance) {
        res->print("{\"error\":\"Serial module not loaded\"}");
        return;
    }
    std::string body;
    uint8_t buf[256];
    size_t n;
    while ((n = req->readBytes(buf, sizeof(buf))) > 0)
        body.append(reinterpret_cast<char *>(buf), n);

    if (!RS485Module::instance->applyConfigJson(body.c_str(), body.size())) {
        res->print("{\"error\":\"invalid config\"}");
        return;
    }
    res->print("{\"status\":\"ok\"}");
}

// ---------------------------------------------------------------------------
// GET /json/packets — raw packet log for the Debug Mode console
// ---------------------------------------------------------------------------

#define WEB_PKT_LOG_SIZE 64
#define WEB_PKT_RAW_MAX  128 // raw payload bytes stored per packet (rest is truncated)

struct WebPkt {
    uint32_t from;
    uint32_t to;
    uint32_t ts;
    uint32_t pkt_id;
    uint32_t seq;        // monotonic counter — used for ?since= polling
    int32_t  rssi;
    float    snr;
    uint16_t payload_size;
    uint8_t  raw[WEB_PKT_RAW_MAX];
    uint8_t  channel;
    uint8_t  portnum;
    uint8_t  hop_limit;
    uint8_t  hop_start;
    uint8_t  priority;
    bool     is_tx;
    bool     opaque;
    bool     want_ack;
    bool     via_mqtt;
};

static WebPkt webPktLog[WEB_PKT_LOG_SIZE];
static uint8_t  webPktHead  = 0;
static uint8_t  webPktCount = 0;
static uint32_t webPktSeq   = 0;
static SemaphoreHandle_t _webPktMutex = NULL;

static inline void _ensureWebPktMutex()
{
    if (!_webPktMutex) _webPktMutex = xSemaphoreCreateMutex();
}

void webPktStore(const meshtastic_MeshPacket *p, bool is_tx)
{
    if (!p) return;
    _ensureWebPktMutex();
    bool decoded = (p->which_payload_variant == meshtastic_MeshPacket_decoded_tag);
    xSemaphoreTake(_webPktMutex, portMAX_DELAY);
    WebPkt &e      = webPktLog[webPktHead];
    e.from         = p->from;
    e.to           = p->to;
    e.ts           = p->rx_time;
    e.pkt_id       = p->id;
    e.seq          = ++webPktSeq;
    e.rssi         = is_tx ? 0 : p->rx_rssi;
    e.snr          = is_tx ? 0.0f : p->rx_snr;
    e.channel      = p->channel;
    e.portnum      = decoded ? (uint8_t)p->decoded.portnum : 0;
    e.hop_limit    = p->hop_limit;
    e.hop_start    = p->hop_start;
    e.priority     = (uint8_t)p->priority;
    e.is_tx        = is_tx;
    e.opaque       = !decoded;
    e.want_ack     = p->want_ack;
    e.via_mqtt     = p->via_mqtt;
    if (decoded) {
        e.payload_size = (uint16_t)p->decoded.payload.size;
        uint16_t copy  = e.payload_size < WEB_PKT_RAW_MAX ? e.payload_size : WEB_PKT_RAW_MAX;
        memcpy(e.raw, p->decoded.payload.bytes, copy);
        if (copy < WEB_PKT_RAW_MAX) memset(e.raw + copy, 0, WEB_PKT_RAW_MAX - copy);
    } else {
        e.payload_size = (uint16_t)p->encrypted.size;
        uint16_t copy  = e.payload_size < WEB_PKT_RAW_MAX ? e.payload_size : WEB_PKT_RAW_MAX;
        memcpy(e.raw, p->encrypted.bytes, copy);
        if (copy < WEB_PKT_RAW_MAX) memset(e.raw + copy, 0, WEB_PKT_RAW_MAX - copy);
    }
    webPktHead = (webPktHead + 1) % WEB_PKT_LOG_SIZE;
    if (webPktCount < WEB_PKT_LOG_SIZE) webPktCount++;
    xSemaphoreGive(_webPktMutex);
}

void handleJsonPackets(HTTPRequest *req, HTTPResponse *res)
{
    res->setHeader("Content-Type", "application/json");
    res->setHeader("Access-Control-Allow-Origin", "*");

    // Parse query parameters
    ResourceParameters *params = req->getParams();
    std::string sinceVal, clearVal;
    params->getQueryParameter("since", sinceVal);
    params->getQueryParameter("clear", clearVal);
    uint32_t sinceSeq = sinceVal.empty() ? 0 : (uint32_t)strtoul(sinceVal.c_str(), nullptr, 10);

    _ensureWebPktMutex();
    xSemaphoreTake(_webPktMutex, portMAX_DELAY);

    if (!clearVal.empty() && clearVal != "0") {
        webPktHead  = 0;
        webPktCount = 0;
        webPktSeq   = 0;
        xSemaphoreGive(_webPktMutex);
        res->setStatusCode(200);
        res->print("{\"ok\":true,\"cleared\":true}");
        return;
    }

    std::string out = "{\"packets\":[";
    uint8_t start = webPktCount < WEB_PKT_LOG_SIZE ? 0 : webPktHead;
    bool first = true;
    for (uint8_t i = 0; i < webPktCount; i++) {
        uint8_t idx = (start + i) % WEB_PKT_LOG_SIZE;
        const WebPkt &e = webPktLog[idx];
        if (e.seq <= sinceSeq) continue; // skip already-seen packets
        char tmp[320];
        if (!first) out += ',';
        first = false;
        snprintf(tmp, sizeof(tmp),
                 "{\"dir\":\"%s\",\"from\":%lu,\"to\":%lu,\"ch\":%u,\"port\":%u,"
                 "\"hop_l\":%u,\"hop_s\":%u,\"enc\":%s,\"rssi\":%ld,\"snr\":%.1f,"
                 "\"id\":%lu,\"sz\":%u,\"want_ack\":%s,\"via_mqtt\":%s,"
                 "\"prio\":%u,\"ts\":%lu,\"seq\":%lu,\"hex\":\"",
                 e.is_tx ? "TX" : "RX",
                 (unsigned long)e.from, (unsigned long)e.to,
                 (unsigned)e.channel,   (unsigned)e.portnum,
                 (unsigned)e.hop_limit, (unsigned)e.hop_start,
                 e.opaque ? "true" : "false",
                 (long)e.rssi, (double)e.snr,
                 (unsigned long)e.pkt_id, (unsigned)e.payload_size,
                 e.want_ack ? "true" : "false",
                 e.via_mqtt ? "true" : "false",
                 (unsigned)e.priority,
                 (unsigned long)e.ts, (unsigned long)e.seq);
        out += tmp;
        uint16_t hexLen = e.payload_size < WEB_PKT_RAW_MAX ? e.payload_size : WEB_PKT_RAW_MAX;
        char hx[3];
        for (uint16_t b = 0; b < hexLen; b++) {
            snprintf(hx, sizeof(hx), "%02x", e.raw[b]);
            out += hx;
        }
        if (e.payload_size > WEB_PKT_RAW_MAX) out += "..";
        out += "\"}";
    }
    out += "]}";
    xSemaphoreGive(_webPktMutex);
    res->setStatusCode(200);
    res->print(out.c_str());
}
#endif
