// Tests for webOriginAllowed() in src/mesh/WebOrigin.cpp: the decision every web server (ESP32 mesh/http,
// meshtasticd raspihttp, RP2350 eth) makes before serving a request, and before a WebSocket upgrade.
//
// The servers used to send Access-Control-Allow-Origin: * on the PhoneAPI, so any web page the operator
// opened could drive the node as a local admin client and read its private key and channel PSKs back.
// They now refuse a browser request whose Origin is not a hosted web client (https://*.meshtastic.org),
// the one extra origin an operator may configure (NetworkConfig.web_allowed_origin, e.g. a self-hosted
// client), or the node's own (scheme://<Host>). A request without an Origin header is not from a cross-site
// page and stays allowed, so the phone apps, the CLI and curl are unaffected.
//
// What each group guards against if its assertions are deleted or relaxed:
//   - no Origin: native clients locked out of the HTTP API.
//   - hosted clients: client., app., aether. and their snapshots broken, by default or once an operator
//     configures a self-hosted client; or a look-alike of meshtastic.org (other scheme, port or domain) let in.
//   - configured origin: a self-hosted client refused, or a look-alike of it (prefix, suffix, other scheme
//     or port) treated as the allowed one.
//   - own origin: the node's own web UI refused, or a non-web scheme or other port taken for it. Over TLS
//     (meshtasticd's HTTPS instance) only https://<node> counts, so a page an on-path attacker serves at
//     http://<node> cannot drive the HTTPS API; over plain HTTP https://<node> still counts, as a TLS-terminating
//     reverse proxy in front of the plain port sends it.
//   - "null": a sandboxed frame or file: page let in by a setting that happens to read "null".
//   - host: webHostAllowed() is what stops DNS rebinding, where a page on a name the attacker controls is
//     pointed at the node's address and then counts as the node's own origin. Without it any web page could
//     drive the API that way; too strict, and browsing to the node by IP or by its own name breaks.
//   - configured host: a node reached by the name its router's DNS gives it (http://meshtastic-ab12.lan) answers 403
//     with no setting to allow it, or a setting that is not an http(s) origin, or a look-alike name, lets a host in.
//   - length: a full IPv6 origin with a port (the longest a user is likely to set) cut short by the field's
//     max_size and never matching again.
//
// Tests for webStaticNameAllowed(), webStaticDeleteAllowed() and htmlEscape(), also in WebOrigin.cpp: the
// ESP32 web server's file handlers (ContentHandler.cpp) serve, accept uploads into and delete from /static.
// The request names the file, and the handler prefixes "/static/" (or "/" for a delete), so a ".." in the
// name reached /prefs: any client on the LAN could read the channel keys, overwrite config.proto (managed
// mode included) or delete it. The node list's HTML view and the upload reply put text in an HTML page, and a
// node's long name comes off the mesh, so it could carry a script that runs in the node's own origin.
//   - static names: deleting or relaxing these lets a ".." name (a GET path is URL-decoded first, so %2F
//     arrives as '/') out of /static again; too strict, and the web client's own files stop loading.
//   - delete: the file listing names files "static/<name>", and the client sends that back. Without the
//     prefix check a delete reaches any file on the filesystem, /prefs included.
//   - web root: meshtasticd resolves the requested file with realpath() and serves it only inside its web
//     root. A bare prefix match let "../web-old/x" out to a sibling directory named like the root.
//   - escape: a node named "<script>" runs in the page again if any of the five characters is dropped.
#include "TestUtil.h"
#include "mesh/NodeDB.h"
#include "mesh/WebOrigin.h"
#include <cstring>
#include <unity.h>

static void setAllowedOrigin(const char *origin)
{
    strncpy(config.network.web_allowed_origin, origin, sizeof(config.network.web_allowed_origin) - 1);
    config.network.web_allowed_origin[sizeof(config.network.web_allowed_origin) - 1] = '\0';
}

void setUp(void)
{
    setAllowedOrigin("");
}
void tearDown(void) {}

void test_request_without_origin_is_allowed()
{
    TEST_ASSERT_TRUE(webOriginAllowed(nullptr, "192.168.1.5"));
    TEST_ASSERT_TRUE(webOriginAllowed("", "192.168.1.5"));
    TEST_ASSERT_TRUE(webOriginAllowed(nullptr, nullptr));
}

static const char *const kHostedClients[] = {
    "https://client.meshtastic.org",          "https://app.meshtastic.org",
    "https://app-snapshot.meshtastic.org",    "https://aether.meshtastic.org",
    "https://aether-snapshot.meshtastic.org", "HTTPS://App.Meshtastic.ORG",
};

void test_empty_setting_allows_the_hosted_clients()
{
    for (const char *origin : kHostedClients)
        TEST_ASSERT_TRUE_MESSAGE(webOriginAllowed(origin, "192.168.1.5"), origin);
    TEST_ASSERT_FALSE(webOriginAllowed("https://evil.example", "192.168.1.5"));
}

void test_set_origin_adds_to_the_hosted_clients()
{
    setAllowedOrigin("https://mesh.example.org");
    TEST_ASSERT_TRUE(webOriginAllowed("https://mesh.example.org", "192.168.1.5"));
    for (const char *origin : kHostedClients)
        TEST_ASSERT_TRUE_MESSAGE(webOriginAllowed(origin, "192.168.1.5"),
                                 "a self-hosted client must not lock out the hosted ones");
    TEST_ASSERT_FALSE(webOriginAllowed("https://other.example.org", "192.168.1.5"));
}

void test_only_hosted_clients_on_meshtastic_org_match()
{
    const char *const lookalikes[] = {
        "http://app.meshtastic.org",               // other scheme
        "https://app.meshtastic.org:8443",         // other port
        "https://meshtastic.org",                  // the domain itself is not a web client
        "https://evilmeshtastic.org",              // other domain ending the same way
        "https://app.meshtastic.org.evil.example", // hosted origin as a prefix
        "https://.meshtastic.org",                 // empty name
        "https://app.meshtastic.org/",             // not an origin
        "https://evil.example/.meshtastic.org",    // a path, not a host
        "https://evil.example@app.meshtastic.org", // userinfo, never in an origin
    };
    for (const char *origin : lookalikes)
        TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed(origin, "192.168.1.5"), origin);
}

void test_set_origin_ignores_case_and_a_trailing_slash()
{
    setAllowedOrigin("HTTPS://Mesh.Example.org/");
    TEST_ASSERT_TRUE(webOriginAllowed("https://mesh.example.org", "192.168.1.5"));
}

void test_only_the_exact_configured_origin_matches()
{
    setAllowedOrigin("https://mesh.example.org");
    const char *const lookalikes[] = {
        "https://mesh.example.org.evil.example", // configured origin as a prefix
        "https://mesh.example.or",               // configured origin minus its last character
        "http://mesh.example.org",               // other scheme
        "https://mesh.example.org:8443",         // other port
        "https://evilmesh.example.org",          // other host ending the same way
    };
    for (const char *origin : lookalikes)
        TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed(origin, "192.168.1.5"), origin);
}

void test_own_origin_is_allowed_for_web_schemes()
{
    TEST_ASSERT_TRUE(webOriginAllowed("http://192.168.1.5", "192.168.1.5"));
    TEST_ASSERT_TRUE(webOriginAllowed("https://192.168.1.5", "192.168.1.5"));
    TEST_ASSERT_TRUE(webOriginAllowed("http://Meshtastic.local", "meshtastic.local"));
    TEST_ASSERT_TRUE(webOriginAllowed("http://127.0.0.1:9443", "127.0.0.1:9443"));

    TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed("http://192.168.1.5:8080", "192.168.1.5"), "other port is another origin");
    TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed("ftp://192.168.1.5", "192.168.1.5"), "only http and https pages");
    TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed("http://192.168.1.5", ""), "no Host, nothing to be the node's own");
    TEST_ASSERT_FALSE(webOriginAllowed("http://192.168.1.5", nullptr));
}

void test_own_origin_over_tls_must_be_https()
{
    TEST_ASSERT_TRUE(webOriginAllowed("https://192.168.1.5", "192.168.1.5", true));
    TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed("http://192.168.1.5", "192.168.1.5", true),
                              "a page on http://<node> must not drive the HTTPS API");
    TEST_ASSERT_TRUE(webOriginAllowed("HTTP://192.168.1.5", "192.168.1.5", false));
    TEST_ASSERT_TRUE_MESSAGE(webOriginAllowed("https://mesh.example.org", "mesh.example.org", false),
                             "plain HTTP behind a TLS-terminating proxy gets the https page");
    TEST_ASSERT_TRUE_MESSAGE(webOriginAllowed("https://app.meshtastic.org", "192.168.1.5", true),
                             "TLS limits the node's own origin only");
}

void test_null_origin_is_never_allowed()
{
    setAllowedOrigin("null");
    TEST_ASSERT_FALSE(webOriginAllowed("null", "192.168.1.5"));
    TEST_ASSERT_FALSE(webOriginAllowed("null", "null"));
}

void test_explicit_allowed_argument_is_used_as_given()
{
    TEST_ASSERT_TRUE(webOriginAllowed("https://a.example", "192.168.1.5", "https://a.example", false));
    TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed("https://a.example", "192.168.1.5", "", false),
                              "an empty allowed origin adds nothing to the hosted clients and the node's own pages");
    TEST_ASSERT_FALSE(webOriginAllowed("https://a.example", "192.168.1.5", nullptr, false));
    TEST_ASSERT_TRUE(webOriginAllowed("https://app.meshtastic.org", "192.168.1.5", nullptr, false));
}

void test_full_ipv6_origin_with_port_fits_the_setting()
{
    const char *ipv6 = "http://[2001:db8:1234:5678:9abc:def0:1234:5678]:5173";
    setAllowedOrigin(ipv6);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(ipv6, config.network.web_allowed_origin, "the setting must hold the whole origin");
    TEST_ASSERT_TRUE(webOriginAllowed(ipv6, "192.168.1.5"));
}

static const char *const kNames[] = {"Meshtastic", "Meshtastic-ab12"};
static bool hostOk(const char *host)
{
    return webHostAllowed(host, kNames, sizeof(kNames) / sizeof(kNames[0]));
}

void test_host_addresses_and_localhost_are_allowed()
{
    TEST_ASSERT_TRUE_MESSAGE(hostOk(nullptr), "no Host header: not a browser");
    TEST_ASSERT_TRUE(hostOk(""));
    TEST_ASSERT_TRUE(hostOk("192.168.1.5"));
    TEST_ASSERT_TRUE(hostOk("192.168.1.5:9443"));
    TEST_ASSERT_TRUE(hostOk("[fe80::1]"));
    TEST_ASSERT_TRUE(hostOk("[2001:db8::5]:9443"));
    TEST_ASSERT_TRUE(hostOk("localhost"));
    TEST_ASSERT_TRUE(hostOk("LOCALHOST:9080"));
}

void test_host_own_names_are_allowed()
{
    TEST_ASSERT_TRUE(hostOk("meshtastic.local"));
    TEST_ASSERT_TRUE(hostOk("Meshtastic"));
    TEST_ASSERT_TRUE(hostOk("meshtastic-AB12.local:80"));
}

void test_host_other_names_are_refused()
{
    const char *const refused[] = {
        "evil.example",            // a rebinding attacker's own name
        "meshtastic.evil.example", // starts like ours
        "evilmeshtastic.local",    // ends like ours
        "meshtastic.lan",          // ours under another suffix: only .local is ours
        "fe80::1",                 // an IPv6 address must be bracketed in Host
        "[fe80::1",                // unterminated
        "[fe80::zz]",              // not an address
        "meshtastic:abc",          // a port must be digits
        "1.2.3",                   // not a full IPv4 address, and not one of our names
        "256.1.1.1",               // part out of range
    };
    for (const char *host : refused)
        TEST_ASSERT_FALSE_MESSAGE(hostOk(host), host);
}

void test_host_of_the_configured_origin_is_allowed()
{
    TEST_ASSERT_FALSE_MESSAGE(webHostAllowed("meshtastic-ab12.lan"), "refused until it is configured");

    setAllowedOrigin("http://Meshtastic-ab12.lan/");
    TEST_ASSERT_TRUE(webHostAllowed("meshtastic-ab12.lan"));
    TEST_ASSERT_TRUE(webHostAllowed("meshtastic-ab12.lan:80"));
    TEST_ASSERT_TRUE(webOriginAllowed("http://meshtastic-ab12.lan", "meshtastic-ab12.lan"));

    setAllowedOrigin("https://node.example.org:8443");
    TEST_ASSERT_TRUE_MESSAGE(webHostAllowed("node.example.org:8443"), "the port is not part of the name");
}

void test_only_the_configured_host_name_is_added()
{
    setAllowedOrigin("http://meshtastic-ab12.lan");
    const char *const refused[] = {
        "evil.example",
        "meshtastic-ab12.lan.evil.example", // configured name as a prefix
        "evilmeshtastic-ab12.lan",          // configured name as a suffix
        "meshtastic-ab12.la",               // minus its last character
    };
    for (const char *host : refused)
        TEST_ASSERT_FALSE_MESSAGE(webHostAllowed(host), host);

    const char *const notOrigins[] = {"node.lan", "ftp://node.lan", "http://", "null"};
    for (const char *setting : notOrigins) {
        setAllowedOrigin(setting);
        TEST_ASSERT_FALSE_MESSAGE(webHostAllowed("node.lan"), setting);
    }
}

void test_static_names_stay_inside_static()
{
    static const char *const allowed[] = {"index.html", "assets/app.js", "/index.html", "a..b.js", "..hidden", "x/y"};
    for (const char *name : allowed)
        TEST_ASSERT_TRUE_MESSAGE(webStaticNameAllowed(name), name);

    static const char *const refused[] = {
        "",
        "..",
        "../prefs/config.proto",
        "assets/../../prefs/channels.proto",
        "..\\prefs\\config.proto", // a backslash counts as a separator too
        "assets/..",
    };
    for (const char *name : refused)
        TEST_ASSERT_FALSE_MESSAGE(webStaticNameAllowed(name), name);
    TEST_ASSERT_FALSE(webStaticNameAllowed(nullptr));
}

void test_static_delete_only_under_static()
{
    TEST_ASSERT_TRUE(webStaticDeleteAllowed("static/index.html"));
    TEST_ASSERT_TRUE(webStaticDeleteAllowed("static/assets/app.js.gz"));

    static const char *const refused[] = {
        "prefs/config.proto",           // outside /static
        "static/../prefs/config.proto", // in by its prefix, out by its path
        "static/",                      // the directory itself
        "static",
        "staticfiles/x.js", // a sibling that only starts with "static"
        "/static/index.html",
        "",
    };
    for (const char *name : refused)
        TEST_ASSERT_FALSE_MESSAGE(webStaticDeleteAllowed(name), name);
    TEST_ASSERT_FALSE(webStaticDeleteAllowed(nullptr));
}

void test_resolved_path_must_be_inside_web_root()
{
    const char *root = "/usr/share/meshtasticd/web";
    TEST_ASSERT_TRUE(webPathInsideRoot(root, "/usr/share/meshtasticd/web/index.html"));
    TEST_ASSERT_TRUE(webPathInsideRoot(root, "/usr/share/meshtasticd/web/assets/app.js"));
    TEST_ASSERT_TRUE(webPathInsideRoot(root, "/usr/share/meshtasticd/web"));
    TEST_ASSERT_TRUE(webPathInsideRoot("/usr/share/meshtasticd/web/", "/usr/share/meshtasticd/web/index.html"));
    TEST_ASSERT_TRUE(webPathInsideRoot("/", "/index.html"));

    TEST_ASSERT_FALSE(webPathInsideRoot(root, "/usr/share/meshtasticd/web-old/secret")); // a sibling, not inside
    TEST_ASSERT_FALSE(webPathInsideRoot(root, "/usr/share/meshtasticd/webx"));
    TEST_ASSERT_FALSE(webPathInsideRoot(root, "/etc/meshtasticd/config.yaml"));
    TEST_ASSERT_FALSE(webPathInsideRoot(root, nullptr)); // realpath() fails for a file that does not exist
    TEST_ASSERT_FALSE(webPathInsideRoot(nullptr, "/index.html"));
    TEST_ASSERT_FALSE(webPathInsideRoot("", "/index.html"));
}

void test_html_escape_neutralises_markup()
{
    TEST_ASSERT_EQUAL_STRING("&lt;svg onload=&quot;x()&quot;&gt;", htmlEscape("<svg onload=\"x()\">").c_str());
    TEST_ASSERT_EQUAL_STRING("a &amp; b &#39;c&#39;", htmlEscape("a & b 'c'").c_str());
    TEST_ASSERT_EQUAL_STRING("Node \xc3\xa9 1", htmlEscape("Node \xc3\xa9 1").c_str()); // UTF-8 unchanged
    TEST_ASSERT_EQUAL_STRING("", htmlEscape("").c_str());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_request_without_origin_is_allowed);
    RUN_TEST(test_empty_setting_allows_the_hosted_clients);
    RUN_TEST(test_set_origin_adds_to_the_hosted_clients);
    RUN_TEST(test_only_hosted_clients_on_meshtastic_org_match);
    RUN_TEST(test_set_origin_ignores_case_and_a_trailing_slash);
    RUN_TEST(test_only_the_exact_configured_origin_matches);
    RUN_TEST(test_own_origin_is_allowed_for_web_schemes);
    RUN_TEST(test_null_origin_is_never_allowed);
    RUN_TEST(test_own_origin_over_tls_must_be_https);
    RUN_TEST(test_explicit_allowed_argument_is_used_as_given);
    RUN_TEST(test_full_ipv6_origin_with_port_fits_the_setting);
    RUN_TEST(test_host_addresses_and_localhost_are_allowed);
    RUN_TEST(test_host_own_names_are_allowed);
    RUN_TEST(test_host_other_names_are_refused);
    RUN_TEST(test_host_of_the_configured_origin_is_allowed);
    RUN_TEST(test_only_the_configured_host_name_is_added);
    RUN_TEST(test_static_names_stay_inside_static);
    RUN_TEST(test_static_delete_only_under_static);
    RUN_TEST(test_resolved_path_must_be_inside_web_root);
    RUN_TEST(test_html_escape_neutralises_markup);
    exit(UNITY_END());
}

void loop() {}
