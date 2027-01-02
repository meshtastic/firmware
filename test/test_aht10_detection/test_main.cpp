// Pins classifyAht10Ncp5623Probe() in src/detect/AHT10Detection.h, which ScanI2CTwoWire uses at 0x38.
// RAK4631 variants compile in NCP5623 support, but an external AHT10/AHT20 can occupy the same address.
// The regression is the compile-time assumption that every 0x38 device on those boards is an NCP5623:
// it makes environmental telemetry unavailable even though the AHT10/AHT20 identifies itself by answering
// a read with a status byte. The unreadable fallback must remain NCP5623 on boards that support that LED
// driver, while boards without NCP5623 support keep their historical AHT10 fallback.
#include "MeshTypes.h"
#include "TestUtil.h"
#include "detect/AHT10Detection.h"
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

void test_readable_device_is_aht10_with_ncp5623_support()
{
    TEST_ASSERT_EQUAL(ScanI2C::AHT10, classifyAht10Ncp5623Probe(true, true));
}

void test_unreadable_device_is_ncp5623_with_ncp5623_support()
{
    TEST_ASSERT_EQUAL(ScanI2C::NCP5623, classifyAht10Ncp5623Probe(true, false));
}

void test_boards_without_ncp5623_keep_aht10_fallback()
{
    TEST_ASSERT_EQUAL(ScanI2C::AHT10, classifyAht10Ncp5623Probe(false, true));
    TEST_ASSERT_EQUAL(ScanI2C::AHT10, classifyAht10Ncp5623Probe(false, false));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_readable_device_is_aht10_with_ncp5623_support);
    RUN_TEST(test_unreadable_device_is_ncp5623_with_ncp5623_support);
    RUN_TEST(test_boards_without_ncp5623_keep_aht10_fallback);
    exit(UNITY_END());
}

void loop() {}
