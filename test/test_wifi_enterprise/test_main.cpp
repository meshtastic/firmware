// wifiEnterprise::prepare() and apply() in mesh/wifi/WiFiEnterprise.h keep 802.1X
// credentials separate from the network PSK. A masked read/write must not leak
// the password or reuse it against a different server. The largest local admin
// request must still fit a single Data.payload, without affecting older configs.
#include "Arduino.h"
#include "TestUtil.h"
#include "mesh/wifi/WiFiEnterprise.h"
#include "meshtastic/admin.pb.h"
#include <cstdlib>
#include <cstring>
#include <pb_decode.h>
#include <pb_encode.h>

using namespace wifiEnterprise;

void setUp() {}
void tearDown() {}

static Profile example()
{
    Profile p{};
    p.method = meshtastic_Config_WifiEnterpriseConfig_Method_PEAP_MSCHAPV2;
    strcpy(p.username, "student@example.test");
    strcpy(p.password, "x");
    strcpy(p.domain, "radius.example.test");
    return p;
}

void test_enterprise_is_explicit_and_never_uses_the_personal_password()
{
    meshtastic_LocalConfig cfg{};
    cfg.network.wifi_enabled = true;
    strcpy(cfg.network.wifi_psk, "personal");
    Profile p = example();
    TEST_ASSERT_FALSE(prepare(cfg, p));
    strcpy(cfg.network.wifi_ssid, "campus");
    p.password[0] = 0;
    TEST_ASSERT_FALSE(prepare(cfg, p));
    p = example();
    TEST_ASSERT_TRUE(prepare(cfg, p));
    apply(cfg, p);
    TEST_ASSERT_TRUE(cfg.has_wifi_enterprise);
    TEST_ASSERT_TRUE(cfg.network.wifi_enabled);
    TEST_ASSERT_EQUAL_STRING("", cfg.network.wifi_psk);
    TEST_ASSERT_EQUAL_STRING("x", cfg.wifi_enterprise.password);
    TEST_ASSERT_FALSE(canUpdateNetwork(cfg, "other", ""));
    TEST_ASSERT_FALSE(canUpdateNetwork(cfg, "campus", "personal"));
    TEST_ASSERT_TRUE(canUpdateNetwork(cfg, "campus", ""));
    p.method = meshtastic_Config_WifiEnterpriseConfig_Method_DISABLED;
    TEST_ASSERT_TRUE(prepare(cfg, p));
    apply(cfg, p);
    TEST_ASSERT_FALSE(cfg.has_wifi_enterprise);
    TEST_ASSERT_FALSE(cfg.network.wifi_enabled);
    TEST_ASSERT_EQUAL_STRING("", cfg.wifi_enterprise.password);
    TEST_ASSERT_TRUE(canUpdateNetwork(cfg, "other", "personal"));
}

void test_redaction_and_password_binding()
{
    meshtastic_LocalConfig cfg{};
    strcpy(cfg.network.wifi_ssid, "campus");
    apply(cfg, example());
    Profile draft = publicProfile(cfg);
    TEST_ASSERT_EQUAL_STRING("student@example.test", draft.username);
    TEST_ASSERT_EQUAL_STRING("", draft.password);
    TEST_ASSERT_TRUE(prepare(cfg, draft));
    TEST_ASSERT_EQUAL_STRING("x", draft.password);
    draft = publicProfile(cfg);
    strcpy(draft.domain, "other.example.test");
    TEST_ASSERT_FALSE(prepare(cfg, draft));
    draft = publicProfile(cfg);
    strcpy(draft.username, "other");
    TEST_ASSERT_FALSE(prepare(cfg, draft));
    draft = publicProfile(cfg);
    draft.use_custom_ca = true;
    TEST_ASSERT_FALSE(prepare(cfg, draft));
}

void test_require_valid_method_server_and_account()
{
    Profile p = example();
    for (unsigned method = 1; method <= 5; ++method) {
        p.method = static_cast<decltype(p.method)>(method);
        TEST_ASSERT_TRUE(valid(p));
    }
    for (const char *name : {"", ".invalid", "bad..name", "bad-.name", "-invalid", "*", "https://radius.example.test"}) {
        strcpy(p.domain, name);
        TEST_ASSERT_FALSE(valid(p));
    }
    p = example();
    p.username[0] = 0;
    TEST_ASSERT_FALSE(valid(p));
    p = example();
    p.method = meshtastic_Config_WifiEnterpriseConfig_Method_DISABLED;
    TEST_ASSERT_FALSE(valid(p));
}

void test_maximum_local_admin_request_round_trips()
{
    meshtastic_AdminMessage request{};
    request.which_payload_variant = meshtastic_AdminMessage_set_config_tag;
    request.set_config.which_payload_variant = meshtastic_Config_wifi_enterprise_tag;
    request.session_passkey.size = sizeof(request.session_passkey.bytes);
    memset(request.session_passkey.bytes, 0x5a, request.session_passkey.size);
    auto &p = request.set_config.payload_variant.wifi_enterprise;
    p.method = meshtastic_Config_WifiEnterpriseConfig_Method_TTLS_PAP;
    p.use_custom_ca = true;
    memset(p.username, 'u', sizeof(p.username) - 1);
    memset(p.identity, 'i', sizeof(p.identity) - 1);
    memset(p.password, 'p', sizeof(p.password) - 1);
    memset(p.domain, 'd', sizeof(p.domain) - 1);
    meshtastic_Data data{};
    auto out = pb_ostream_from_buffer(data.payload.bytes, sizeof(data.payload.bytes));
    TEST_ASSERT_TRUE(pb_encode(&out, &meshtastic_AdminMessage_msg, &request));
    auto in = pb_istream_from_buffer(data.payload.bytes, out.bytes_written);
    meshtastic_AdminMessage reply{};
    TEST_ASSERT_TRUE(pb_decode(&in, &meshtastic_AdminMessage_msg, &reply));
    TEST_ASSERT_EQUAL(meshtastic_Config_wifi_enterprise_tag, reply.set_config.which_payload_variant);
    const auto &decoded = reply.set_config.payload_variant.wifi_enterprise;
    TEST_ASSERT_EQUAL(p.method, decoded.method);
    TEST_ASSERT_EQUAL_STRING(p.password, decoded.password);
    TEST_ASSERT_EQUAL_STRING(p.domain, decoded.domain);
    TEST_ASSERT_TRUE(decoded.use_custom_ca);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_enterprise_is_explicit_and_never_uses_the_personal_password);
    RUN_TEST(test_redaction_and_password_binding);
    RUN_TEST(test_require_valid_method_server_and_account);
    RUN_TEST(test_maximum_local_admin_request_round_trips);
    exit(UNITY_END());
}

void loop() {}
