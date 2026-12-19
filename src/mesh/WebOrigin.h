#pragma once

#include <stddef.h>

/// The hosted web clients are always allowed: https://<name>.meshtastic.org on the default port.
#define WEB_HOSTED_ORIGIN_DOMAIN ".meshtastic.org"

/// Whether a request with this Origin and Host header may use the web API. No Origin means no cross-site page sent it.
/// Otherwise the origin must be a hosted web client, `allowed` (case-insensitive, a trailing '/' ignored), or the
/// node's own: ownScheme://<Host>. ownScheme is the scheme the request arrived over ("http" or "https"), or null for
/// a handler that serves both, where a page on one scheme could use the API over the other directly anyway.
bool webOriginAllowed(const char *origin, const char *host, const char *allowed, const char *ownScheme);

/// webOriginAllowed() with config.network.web_allowed_origin as the one extra origin.
bool webOriginAllowed(const char *origin, const char *host, const char *ownScheme = nullptr);

/// Whether a Host header names this node: an IP literal, "localhost", or one of ownNames, each also with ".local".
/// A page that reached us through a DNS name the attacker controls (DNS rebinding) sends that name and is refused.
/// No Host header is allowed: browsers always send one.
bool webHostAllowed(const char *host, const char *const *ownNames, size_t ownNameCount);

/// webHostAllowed() with this node's names: its mDNS and DHCP names, or on meshtasticd the machine's hostname and
/// the configured Webserver Hostname.
bool webHostAllowed(const char *host);
