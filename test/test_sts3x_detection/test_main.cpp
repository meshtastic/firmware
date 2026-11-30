// Pins src/detect/STS3XDetection.h: sensirionCrc8(), matchesSts3xStatusReply() and sts3xTemperatureC(). ScanI2CTwoWire
// calls matchesSts3xStatusReply() at 0x4A/0x4B, addresses an STS3x shares with the ADS1X15, so a part that is neither
// is only taken for an STS3x when its reply to the status command carries a valid Sensirion CRC; SHTXXSensor then
// reads the STS3x temperature through sts3xTemperatureC(). The replies below were captured from the STS3x on a
// Meshnology W16. A wrong CRC polynomial or init value drops that sensor at boot again (Meshtastic used to ignore
// it); dropping the CRC comparison turns a floating bus or a silent part at 0x4A/0x4B into a phantom SHTXX; a wrong
// conversion offset or span reports a wrong temperature.
#include "MeshTypes.h"
#include "TestUtil.h"
#include "detect/STS3XDetection.h"
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

void test_crc_matches_datasheet_example()
{
    // STS3x-DIS datasheet 4.12: CRC(0xBEEF) = 0x92
    TEST_ASSERT_EQUAL_HEX8(0x92, sensirionCrc8(0xBE, 0xEF));
}

void test_accepts_w16_status_reply()
{
    TEST_ASSERT_TRUE(matchesSts3xStatusReply(0x80, 0x10, 0xE1));
}

void test_rejects_status_reply_with_wrong_crc()
{
    TEST_ASSERT_FALSE(matchesSts3xStatusReply(0x80, 0x10, 0xE0));
}

void test_rejects_floating_bus_and_zero_reply()
{
    TEST_ASSERT_FALSE(matchesSts3xStatusReply(0xFF, 0xFF, 0xFF));
    TEST_ASSERT_FALSE(matchesSts3xStatusReply(0x00, 0x00, 0x00));
}

void test_converts_temperature_endpoints_and_w16_reading()
{
    TEST_ASSERT_FLOAT_WITHIN(0.001f, -45.0f, sts3xTemperatureC(0x0000));
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 130.0f, sts3xTemperatureC(0xFFFF));
    // Single-shot reply 78 97 (CRC 23) on the W16 bench
    TEST_ASSERT_EQUAL_HEX8(0x23, sensirionCrc8(0x78, 0x97));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 37.44f, sts3xTemperatureC(0x7897));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_crc_matches_datasheet_example);
    RUN_TEST(test_accepts_w16_status_reply);
    RUN_TEST(test_rejects_status_reply_with_wrong_crc);
    RUN_TEST(test_rejects_floating_bus_and_zero_reply);
    RUN_TEST(test_converts_temperature_endpoints_and_w16_reading);
    exit(UNITY_END());
}

void loop() {}
