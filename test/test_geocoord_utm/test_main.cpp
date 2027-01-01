// Pure-function suite, like test_geocoord_distance: no TestUtil.h harness
// needed.
#include "configuration.h"
#include "gps/GeoCoord.h"
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

// Expected values are from GeographicLib 2.5 (GeoConvert).

static void test_utm_longitude_180_matches_minus_180(void)
{
    UTM east = {}, west = {};
    GeoCoord::latLongToUTM(10.0, 180.0, east);
    GeoCoord::latLongToUTM(10.0, -180.0, west);
    TEST_ASSERT_EQUAL_UINT8(1, east.zone);
    TEST_ASSERT_EQUAL_CHAR('P', east.band);
    TEST_ASSERT_UINT32_WITHIN(1, 171071, east.easting);
    TEST_ASSERT_UINT32_WITHIN(1, 1106908, east.northing);
    TEST_ASSERT_EQUAL_UINT8(west.zone, east.zone);
    TEST_ASSERT_EQUAL_UINT32(west.easting, east.easting);
    TEST_ASSERT_EQUAL_UINT32(west.northing, east.northing);
}

static void test_mgrs_latitude_84_uses_svalbard_zone(void)
{
    MGRS mgrs = {};
    GeoCoord::latLongToMGRS(84.0, 10.0, mgrs);
    TEST_ASSERT_EQUAL_UINT8(33, mgrs.zone);
    TEST_ASSERT_EQUAL_CHAR('X', mgrs.band);
    TEST_ASSERT_EQUAL_CHAR('V', mgrs.east100k);
    TEST_ASSERT_EQUAL_CHAR('P', mgrs.north100k);
    TEST_ASSERT_UINT32_WITHIN(1, 41721, mgrs.easting);
    TEST_ASSERT_UINT32_WITHIN(1, 30624, mgrs.northing);
}

void setup()
{
    UNITY_BEGIN();
    RUN_TEST(test_utm_longitude_180_matches_minus_180);
    RUN_TEST(test_mgrs_latitude_84_uses_svalbard_zone);
    exit(UNITY_END());
}

void loop() {}
