// Which clock quality GPS::lookForTime() gives the time a receiver reports.
//
// Receivers name a date from their own battery-backed clock before they have a fix, with RMC status V. That date can be
// months old. Taken as RTCQualityGPS it outranks the phone, so nothing can correct it until there is a fix (#12847).
// Under test: whileActive() and lookForTime() in src/gps/GPS.cpp, fed with whole RMC sentences.
#include "MeshTypes.h" // before TestUtil.h
#include "TestUtil.h"
#include <unity.h>

#include "UptimeClock.h"
#include "gps/GPS.h"
#include "gps/RTC.h"
#include "support/FakeGpsSerial.h"

#if defined(ARCH_PORTDUINO)

class GpsTestShim : public GPS
{
  public:
    static void setSerial(HardwareSerial *serial) { _serial_gps = serial; }
    void wake() { powerState = GPS_ACTIVE; }
    bool drain() { return whileActive(); }
    bool look() { return lookForTime(); }
};

namespace
{

// Relative to the build date, as RTC.cpp and GPS.cpp reject anything before it.
#ifdef BUILD_EPOCH
constexpr uint32_t STALE = (uint32_t)BUILD_EPOCH + 10 * SEC_PER_DAY;
#else
constexpr uint32_t STALE = 1800000000;
#endif
constexpr uint32_t NOW = STALE + 79 * SEC_PER_DAY;

FakeGpsSerial serial;
GpsTestShim *gpsShim = nullptr;

// One RMC sentence naming `epoch`, with status A (fix) or V (no fix).
void feedRmc(uint32_t epoch, bool fix)
{
    const time_t secs = epoch;
    struct tm t;
    gmtime_r(&secs, &t);
    char body[96];
    snprintf(body, sizeof(body), "GNRMC,%02d%02d%02d.00,%s,%02d%02d%02d,,,%c", t.tm_hour, t.tm_min, t.tm_sec,
             fix ? "A,4802.7381,N,01136.8100,E,0.24,255.39" : "V,,,,,,", t.tm_mday, t.tm_mon + 1, t.tm_year % 100,
             fix ? 'A' : 'N');
    uint8_t parity = 0;
    for (const char *p = body; *p; p++)
        parity ^= (uint8_t)*p;
    char sentence[112];
    const int len = snprintf(sentence, sizeof(sentence), "$%s*%02X\r\n", body, parity);
    serial.feed(std::vector<uint8_t>(sentence, sentence + len));
}

// What the GPS thread does with one report, a second after the previous one.
bool report(uint32_t epoch, bool fix)
{
    Time::advanceTestMillis(1000);
    feedRmc(epoch, fix);
    TEST_ASSERT_TRUE_MESSAGE(gpsShim->drain(), "the parser did not accept the sentence");
    return gpsShim->look();
}

RTCSetResult setFromPhone(uint32_t epoch)
{
    struct timeval tv = {};
    tv.tv_sec = epoch;
    return perhapsSetRTC(RTCQualityNTP, &tv);
}
} // namespace

void setUp(void)
{
    Time::setTestMillis(60 * 1000);
    Time::resetMonotonicForTests();
    resetRTCStateForTests();
    gpsShim = new GpsTestShim();
    GpsTestShim::setSerial(&serial);
    serial.feed({});
    gpsShim->wake();
}

void tearDown(void)
{
    delete gpsShim;
    gpsShim = nullptr;
    resetRTCStateForTests();
    Time::useRealClock();
}

void test_time_without_a_fix_dates_packets_but_ranks_below_the_phone(void)
{
    TEST_ASSERT_TRUE(report(NOW, false));
    TEST_ASSERT_UINT32_WITHIN_MESSAGE(1, NOW, getValidTime(RTCQualityFromNet), "rx_time needs it without a phone");
    TEST_ASSERT_EQUAL_UINT32(0, getValidTime(RTCQualityNTP));
}

void test_phone_corrects_a_stale_date_reported_without_a_fix(void)
{
    report(STALE, false);
    TEST_ASSERT_EQUAL(RTCSetResultSuccess, setFromPhone(NOW));
    TEST_ASSERT_EQUAL(RTCQualityNTP, getRTCQuality());
    TEST_ASSERT_UINT32_WITHIN(1, NOW, getTime());
}

void test_stale_date_without_a_fix_does_not_replace_phone_time(void)
{
    TEST_ASSERT_EQUAL(RTCSetResultSuccess, setFromPhone(NOW));
    for (uint32_t i = 0; i < 3; i++)
        TEST_ASSERT_TRUE(report(STALE + i, false));
    TEST_ASSERT_EQUAL(RTCQualityNTP, getRTCQuality());
    TEST_ASSERT_UINT32_WITHIN(1, NOW + 3, getTime());
}

// The module can learn the real date from the first satellites, before it has a position.
void test_module_corrects_its_own_date_without_a_fix(void)
{
    report(STALE, false);
    TEST_ASSERT_TRUE(report(NOW, false));
    TEST_ASSERT_UINT32_WITHIN(1, NOW, getTime());
    TEST_ASSERT_EQUAL(RTCSetResultSuccess, setFromPhone(NOW + 5));
    TEST_ASSERT_UINT32_WITHIN(1, NOW + 5, getTime());
}

void test_time_with_a_fix_ranks_as_gps_and_replaces_phone_time(void)
{
    setFromPhone(STALE);
    TEST_ASSERT_TRUE(report(NOW, true));
    TEST_ASSERT_EQUAL(RTCQualityGPS, getRTCQuality());
    TEST_ASSERT_UINT32_WITHIN(1, NOW, getTime());
}

// Both directions: with no line rate the estimator has no lower bound, and would keep the earlier arrival offset.
void test_fix_replaces_a_wrong_date_reported_before_it(void)
{
    report(STALE, false);
    report(STALE + 1, false);
    TEST_ASSERT_TRUE(report(NOW, true));
    TEST_ASSERT_EQUAL(RTCQualityGPS, getRTCQuality());
    TEST_ASSERT_UINT32_WITHIN(1, NOW, getTime());
}

void test_fix_replaces_a_date_ahead_of_it(void)
{
    report(NOW, false);
    TEST_ASSERT_TRUE(report(STALE, true));
    TEST_ASSERT_EQUAL(RTCQualityGPS, getRTCQuality());
    TEST_ASSERT_UINT32_WITHIN(1, STALE, getTime());
}

// A receiver that resets loses its fix and may fall back to its stale date, or to one that is ahead.
void test_losing_the_fix_keeps_the_gps_clock(void)
{
    report(STALE, true);
    TEST_ASSERT_TRUE(report(NOW, false));
    TEST_ASSERT_EQUAL(RTCQualityGPS, getRTCQuality());
    TEST_ASSERT_UINT32_WITHIN(1, STALE + 1, getTime());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_time_without_a_fix_dates_packets_but_ranks_below_the_phone);
    RUN_TEST(test_phone_corrects_a_stale_date_reported_without_a_fix);
    RUN_TEST(test_stale_date_without_a_fix_does_not_replace_phone_time);
    RUN_TEST(test_module_corrects_its_own_date_without_a_fix);
    RUN_TEST(test_time_with_a_fix_ranks_as_gps_and_replaces_phone_time);
    RUN_TEST(test_fix_replaces_a_wrong_date_reported_before_it);
    RUN_TEST(test_fix_replaces_a_date_ahead_of_it);
    RUN_TEST(test_losing_the_fix_keeps_the_gps_clock);
    exit(UNITY_END());
}

void loop() {}

#else

void setUp(void) {}
void tearDown(void) {}
void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}
void loop() {}

#endif
