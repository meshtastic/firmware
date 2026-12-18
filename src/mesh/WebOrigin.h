#pragma once

#include <stddef.h>

/// The browser origin the web API allows when NetworkConfig.web_allowed_origin is empty: the hosted web client.
#define WEB_DEFAULT_ALLOWED_ORIGIN "https://client.meshtastic.org"

/// Whether a request with this Origin and Host header may use the web API. No Origin means no cross-site page sent it.
/// Otherwise the origin must be `allowed` (case-insensitive, a trailing '/' ignored) or the node's own: scheme://<Host>.
bool webOriginAllowed(const char *origin, const char *host, const char *allowed);

/// webOriginAllowed() against config.network.web_allowed_origin, or WEB_DEFAULT_ALLOWED_ORIGIN when that is empty.
bool webOriginAllowed(const char *origin, const char *host);

/// Whether a Host header names this node: an IP literal, "localhost", or one of ownNames, each also with ".local".
/// A page that reached us through a DNS name the attacker controls (DNS rebinding) sends that name and is refused.
/// No Host header is allowed: browsers always send one.
bool webHostAllowed(const char *host, const char *const *ownNames, size_t ownNameCount);

/// webHostAllowed() with this node's names: its mDNS and DHCP names, or on meshtasticd the machine's hostname and
/// the configured Webserver Hostname.
bool webHostAllowed(const char *host);
