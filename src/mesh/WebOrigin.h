#pragma once

#include <stddef.h>

/// The hosted web clients are always allowed: https://<name>.meshtastic.org on the default port.
#define WEB_HOSTED_ORIGIN_DOMAIN ".meshtastic.org"

/// Whether a request with this Origin and Host header may use the web API. No Origin means no cross-site page sent it.
/// Otherwise the origin must be a hosted web client, `allowed` (case-insensitive, a trailing '/' ignored), or the
/// node's own: http(s)://<Host>. overTls is whether the request arrived over TLS; there the own origin must be https,
/// since a page an on-path attacker serves at http://<Host> must not drive the TLS API. Over plain HTTP either counts:
/// an https page is no weaker (a TLS-terminating proxy in front of the node sends one).
bool webOriginAllowed(const char *origin, const char *host, const char *allowed, bool overTls);

/// webOriginAllowed() with config.network.web_allowed_origin as the one extra origin.
bool webOriginAllowed(const char *origin, const char *host, bool overTls = false);

/// Whether a Host header names this node: an IP literal, "localhost", or one of ownNames, each also with ".local".
/// A page that reached us through a DNS name the attacker controls (DNS rebinding) sends that name and is refused.
/// No Host header is allowed: browsers always send one.
bool webHostAllowed(const char *host, const char *const *ownNames, size_t ownNameCount);

/// webHostAllowed() with this node's names: its mDNS and DHCP names, or on meshtasticd the machine's hostname and
/// the configured Webserver Hostname. The host in config.network.web_allowed_origin counts too, so a name the router's
/// DNS gives the node (http://meshtastic-ab12.lan) works once it is set there.
bool webHostAllowed(const char *host);
