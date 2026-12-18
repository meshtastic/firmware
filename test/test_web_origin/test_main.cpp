// Tests for webOriginAllowed() in src/mesh/WebOrigin.cpp: the decision every web server (ESP32 mesh/http,
// meshtasticd raspihttp, RP2350 eth) makes before serving a request, and before a WebSocket upgrade.
//
// The servers used to send Access-Control-Allow-Origin: * on the PhoneAPI, so any web page the operator
// opened could drive the node as a local admin client and read its private key and channel PSKs back.
// They now refuse a browser request whose Origin is neither the configured one
// (NetworkConfig.web_allowed_origin, or the hosted client https://client.meshtastic.org when that is empty)
// nor the node's own (scheme://<Host>). A request without an Origin header is not from a cross-site page
// and stays allowed, so the phone apps, the CLI and curl are unaffected.
//
// What each group guards against if its assertions are deleted or relaxed:
//   - no Origin: native clients locked out of the HTTP API.
//   - default and replacement: the hosted client broken by default, or a set origin failing to lock it out.
//   - exact match: a look-alike origin (prefix, suffix, other scheme or port) treated as the allowed one.
//   - own origin: the node's own web UI refused, or a non-web scheme or other port taken for it.
//   - "null": a sandboxed frame or file: page let in by a setting that happens to read "null".
//   - host: webHostAllowed() is what stops DNS rebinding, where a page on a name the attacker controls is
//     pointed at the node's address and then counts as the node's own origin. Without it any web page could
//     drive the API that way; too strict, and browsing to the node by IP or by its own name breaks.
//   - length: a full IPv6 origin with a port (the longest a user is likely to set) cut short by the field's
//     max_size and never matching again.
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

void test_empty_setting_allows_only_the_hosted_client()
{
    TEST_ASSERT_TRUE(webOriginAllowed(WEB_DEFAULT_ALLOWED_ORIGIN, "192.168.1.5"));
    TEST_ASSERT_FALSE(webOriginAllowed("https://evil.example", "192.168.1.5"));
}

void test_set_origin_replaces_the_hosted_client()
{
    setAllowedOrigin("https://mesh.example.org");
    TEST_ASSERT_TRUE(webOriginAllowed("https://mesh.example.org", "192.168.1.5"));
    TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed(WEB_DEFAULT_ALLOWED_ORIGIN, "192.168.1.5"),
                              "a set origin must lock the hosted client out, not add to it");
}

void test_set_origin_ignores_case_and_a_trailing_slash()
{
    setAllowedOrigin("HTTPS://Mesh.Example.org/");
    TEST_ASSERT_TRUE(webOriginAllowed("https://mesh.example.org", "192.168.1.5"));
}

void test_only_the_exact_origin_matches()
{
    const char *const lookalikes[] = {
        "https://client.meshtastic.org.evil.example", // allowed origin as a prefix
        "https://client.meshtastic.or",               // allowed origin minus its last character
        "http://client.meshtastic.org",               // other scheme
        "https://client.meshtastic.org:8443",         // other port
        "https://evilclient.meshtastic.org",          // other host ending the same way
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

void test_null_origin_is_never_allowed()
{
    setAllowedOrigin("null");
    TEST_ASSERT_FALSE(webOriginAllowed("null", "192.168.1.5"));
    TEST_ASSERT_FALSE(webOriginAllowed("null", "null"));
}

void test_explicit_allowed_argument_is_used_as_given()
{
    TEST_ASSERT_TRUE(webOriginAllowed("https://a.example", "192.168.1.5", "https://a.example"));
    TEST_ASSERT_FALSE_MESSAGE(webOriginAllowed(WEB_DEFAULT_ALLOWED_ORIGIN, "192.168.1.5", ""),
                              "an empty allowed origin admits only the node's own pages");
    TEST_ASSERT_FALSE(webOriginAllowed(WEB_DEFAULT_ALLOWED_ORIGIN, "192.168.1.5", nullptr));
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

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_request_without_origin_is_allowed);
    RUN_TEST(test_empty_setting_allows_only_the_hosted_client);
    RUN_TEST(test_set_origin_replaces_the_hosted_client);
    RUN_TEST(test_set_origin_ignores_case_and_a_trailing_slash);
    RUN_TEST(test_only_the_exact_origin_matches);
    RUN_TEST(test_own_origin_is_allowed_for_web_schemes);
    RUN_TEST(test_null_origin_is_never_allowed);
    RUN_TEST(test_explicit_allowed_argument_is_used_as_given);
    RUN_TEST(test_full_ipv6_origin_with_port_fits_the_setting);
    RUN_TEST(test_host_addresses_and_localhost_are_allowed);
    RUN_TEST(test_host_own_names_are_allowed);
    RUN_TEST(test_host_other_names_are_refused);
    exit(UNITY_END());
}

void loop() {}
