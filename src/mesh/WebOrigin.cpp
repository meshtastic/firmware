#include "WebOrigin.h"
#include "FSCommon.h"
#include "NodeDB.h"
#include <cctype>
#include <cstdio>
#include <cstring>
#include <strings.h>
#ifdef ARCH_PORTDUINO
#include "platform/portduino/PortduinoGlue.h"
#ifndef _WIN32
#include <unistd.h>
#endif
#elif defined(ARCH_ESP32) && HAS_WIFI
#include "target_specific.h"
#endif

// Equal ignoring case, with a trailing '/' on `configured` ignored (an origin never has one; a typed setting might).
static bool sameOrigin(const char *origin, const char *configured)
{
    size_t len = strlen(configured);
    if (len > 0 && configured[len - 1] == '/')
        len--;
    return len > 0 && strlen(origin) == len && strncasecmp(origin, configured, len) == 0;
}

// The node's own pages: the origin's authority is the Host the request was sent to, over https if it came over TLS.
static bool isOwnOrigin(const char *origin, const char *host, bool overTls)
{
    if (!host || !*host)
        return false;
    const char *authority = strstr(origin, "://");
    if (!authority)
        return false;
    authority += 3;
    const size_t schemeLen = authority - origin;
    const bool https = schemeLen == 8 && strncasecmp(origin, "https://", 8) == 0;
    const bool http = schemeLen == 7 && strncasecmp(origin, "http://", 7) == 0;
    return (https || (http && !overTls)) && strcasecmp(authority, host) == 0;
}

// https://<label>[.<label>...].meshtastic.org with no port: the hosted web clients (client., app., aether. ...).
static bool isHostedClientOrigin(const char *origin)
{
    static const char scheme[] = "https://";
    if (strncasecmp(origin, scheme, sizeof(scheme) - 1) != 0)
        return false;
    const char *name = origin + sizeof(scheme) - 1;
    const size_t nameLen = strlen(name), domainLen = strlen(WEB_HOSTED_ORIGIN_DOMAIN);
    if (nameLen <= domainLen || strcasecmp(name + nameLen - domainLen, WEB_HOSTED_ORIGIN_DOMAIN) != 0)
        return false;
    const size_t labelsLen = nameLen - domainLen;
    if (name[0] == '.' || name[labelsLen - 1] == '.')
        return false;
    for (size_t i = 0; i < labelsLen; i++)
        if (!isalnum((unsigned char)name[i]) && name[i] != '-' && name[i] != '.')
            return false;
    return true;
}

bool webOriginAllowed(const char *origin, const char *host, const char *allowed, bool overTls)
{
    if (!origin || !*origin)
        return true;
    // A sandboxed frame or file: page sends the literal origin "null", which no setting may match.
    if (strcmp(origin, "null") == 0)
        return false;
    return isOwnOrigin(origin, host, overTls) || isHostedClientOrigin(origin) || (allowed && sameOrigin(origin, allowed));
}

bool webOriginAllowed(const char *origin, const char *host, bool overTls)
{
    return webOriginAllowed(origin, host, config.network.web_allowed_origin, overTls);
}

// Dotted-quad IPv4, each part 0-255.
static bool isIpv4(const char *s, size_t len)
{
    int parts = 0, value = -1;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || s[i] == '.') {
            if (value < 0 || value > 255)
                return false;
            parts++;
            value = -1;
        } else if (isdigit((unsigned char)s[i])) {
            value = (value < 0 ? 0 : value * 10) + (s[i] - '0');
            if (value > 255)
                return false;
        } else {
            return false;
        }
    }
    return parts == 4;
}

static bool isPort(const char *s)
{
    if (!*s)
        return false;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s))
            return false;
    return true;
}

static bool sameName(const char *a, size_t aLen, const char *b)
{
    return strlen(b) == aLen && strncasecmp(a, b, aLen) == 0;
}

bool webHostAllowed(const char *host, const char *const *ownNames, size_t ownNameCount)
{
    if (!host || !*host)
        return true;

    const char *name = host;
    size_t nameLen;
    if (host[0] == '[') { // IPv6 literal, optionally with a port
        const char *close = strchr(host, ']');
        if (!close || close == host + 1)
            return false;
        for (const char *c = host + 1; c < close; c++)
            if (!isxdigit((unsigned char)*c) && *c != ':' && *c != '.')
                return false;
        return close[1] == '\0' || (close[1] == ':' && isPort(close + 2));
    }
    const char *colon = strchr(host, ':');
    if (colon) {
        if (!isPort(colon + 1)) // also refuses a second colon: an unbracketed IPv6 address is not a valid Host
            return false;
        nameLen = colon - host;
    } else {
        nameLen = strlen(host);
    }

    if (isIpv4(name, nameLen) || sameName(name, nameLen, "localhost"))
        return true;
    const size_t suffixLen = strlen(".local");
    const bool local = nameLen > suffixLen && strncasecmp(name + nameLen - suffixLen, ".local", suffixLen) == 0;
    for (size_t i = 0; i < ownNameCount; i++) {
        if (!ownNames[i] || !*ownNames[i])
            continue;
        if (sameName(name, nameLen, ownNames[i]) || (local && sameName(name, nameLen - suffixLen, ownNames[i])))
            return true;
    }
    return false;
}

// The host name in an http(s)://<name>[:port] setting; empty when it has none.
static void configuredHostName(const char *configured, char *name, size_t size)
{
    name[0] = '\0';
    const char *start;
    if (strncasecmp(configured, "https://", 8) == 0)
        start = configured + 8;
    else if (strncasecmp(configured, "http://", 7) == 0)
        start = configured + 7;
    else
        return;
    const size_t len = strcspn(start, ":/");
    if (len < size) {
        memcpy(name, start, len);
        name[len] = '\0';
    }
}

bool webHostAllowed(const char *host)
{
    char configuredName[sizeof(config.network.web_allowed_origin)];
    configuredHostName(config.network.web_allowed_origin, configuredName, sizeof(configuredName));
#ifdef ARCH_PORTDUINO
    char hostname[256] = {0};
#ifndef _WIN32 // Windows builds have no web server (PiWebServer needs libwebsockets)
    if (gethostname(hostname, sizeof(hostname) - 1) != 0)
        hostname[0] = '\0';
#endif
    const char *names[] = {hostname, portduino_config.webserver_hostname.c_str(), configuredName};
    return webHostAllowed(host, names, sizeof(names) / sizeof(names[0]));
#elif defined(ARCH_ESP32) && HAS_WIFI
    // The mDNS name (WiFiAPClient) and the DHCP hostname it registers, "Meshtastic-" and the last two MAC bytes.
    uint8_t dmac[6];
    getMacAddr(dmac);
    char dhcpName[16];
    snprintf(dhcpName, sizeof(dhcpName), "Meshtastic-%02x%02x", dmac[4], dmac[5]);
    const char *names[] = {"Meshtastic", dhcpName, configuredName};
    return webHostAllowed(host, names, sizeof(names) / sizeof(names[0]));
#else
    const char *names[] = {configuredName};
    return webHostAllowed(host, names, sizeof(names) / sizeof(names[0]));
#endif
}

bool webStaticNameAllowed(const char *name)
{
    return isValidFilename(name);
}

bool webPathInsideRoot(const char *root, const char *path)
{
    if (!root || !path)
        return false;
    size_t len = strlen(root);
    while (len > 1 && root[len - 1] == '/')
        len--;
    if (len == 0 || strncmp(root, path, len) != 0)
        return false;
    return path[len] == '\0' || path[len] == '/' || (len == 1 && root[0] == '/');
}

bool webStaticDeleteAllowed(const char *name)
{
    return name && strncmp(name, "static/", 7) == 0 && webStaticNameAllowed(name + 7);
}

std::string htmlEscape(const std::string &text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&#39;";
            break;
        default:
            out += c;
        }
    }
    return out;
}
