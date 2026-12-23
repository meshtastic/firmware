// Receiver mode numbers differ between protocols. Pin the commands and their checksums so a new
// mapping cannot silently put a balloon in aviation mode or send a reserved PAIR mode.
// Also check the binary configuration masks so selecting a profile cannot overwrite fix settings.
#include "TestUtil.h"
#include "gps/GpsProfile.h"
#include "gps/cas.h"
#include <cstdlib>
#include <cstring>

static void checkSentence(const char *sentence, const char *prefix, char mode)
{
    TEST_ASSERT_NOT_NULL(sentence);
    TEST_ASSERT_EQUAL_STRING_LEN(prefix, sentence, strlen(prefix));
    const char *digit = sentence + strlen(prefix);
    TEST_ASSERT_EQUAL_CHAR(mode, *digit);
    uint8_t checksum = 0;
    for (const char *p = sentence + 1; p <= digit; ++p)
        checksum ^= *p;
    constexpr char hex[] = "0123456789ABCDEF";
    const char suffix[] = {'*', hex[checksum >> 4], hex[checksum & 15], '\r', '\n', 0};
    TEST_ASSERT_EQUAL_STRING(suffix, digit + 1);
}

static void checkProfile(GpsProfile::Profile profile, uint8_t ubx, uint8_t casic, char pmtk, char pair)
{
    TEST_ASSERT_EQUAL_UINT8(ubx, profile.ubx);
    TEST_ASSERT_EQUAL_UINT8(casic, profile.casic);
    checkSentence(profile.pcas11, "$PCAS11,", '0' + casic);
    checkSentence(profile.pmtk886, "$PMTK886,", pmtk);
    if (pair)
        checkSentence(profile.pair080, "$PAIR080,", pair);
    else
        TEST_ASSERT_NULL(profile.pair080);
}

static void test_receiver_modes_and_checksums()
{
    checkProfile(GpsProfile::receiverDefaults, 0, 3, '1', 0);
    checkProfile(GpsProfile::STATIONARY, 2, 1, '1', '4');
    checkProfile(GpsProfile::PEDESTRIAN, 3, 2, '1', '1');
    checkProfile(GpsProfile::VEHICLE, 4, 3, '0', '0');
    checkProfile(GpsProfile::BALLOON, 6, 5, '3', 0);
    checkProfile(GpsProfile::AIRPLANE, 7, 6, '2', 0);
}

static void test_selected_binary_payloads()
{
#ifndef GPS_PROFILE
    checkProfile(GpsProfile::selected, 0, 3, '1', 0);
#endif
    const uint8_t nav5[36] = {1, 0, GpsProfile::selected.ubx};
    const uint8_t valset[] = {0, 3, 0, 0, 0x21, 0, 0x11, 0x20, GpsProfile::selected.ubx};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(nav5, GpsProfile::nav5, sizeof(nav5));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(valset, GpsProfile::valset, sizeof(valset));
    TEST_ASSERT_EQUAL_UINT8(GpsProfile::selected.casic, _message_CAS_CFG_NAVX_CONF[4]);
    TEST_ASSERT_EQUAL_UINT8(3, _message_CAS_CFG_NAVX_CONF[5]);
}

extern "C" {
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_receiver_modes_and_checksums);
    RUN_TEST(test_selected_binary_payloads);
    exit(UNITY_END());
}

void loop() {}
}
