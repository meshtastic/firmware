// Pins resetAndSearchOneWire() in src/modules/Telemetry/Sensor/DS248XOneWireSearch.h. Adafruit_DS248x keeps one
// search-state triple (ROM_NO, LastDiscrepancy, LastDeviceFlag) for the whole DS2482-800 rather than one per mux channel,
// and version 1.2.0's constructor does not initialise it. A warm software reboot can hand the replacement driver object
// stale memory, and even a normal successful search of a single-probe channel ends with LastDeviceFlag set. If a scan
// does not clear that state before switching channels, the next channel's OneWireSearch() returns false immediately and
// clears the flag instead of searching the bus. With probes on channels 0-4 that makes the scan discover only channels
// 0, 2 and 4, which is the missing-probe pattern reported after a software reboot. The fake below models that library
// contract for one device per channel; deleting the reset call, or resetting only once per retry pass rather than before
// every channel search, brings the alternating-channel loss back.
#include "MeshTypes.h"
#include "TestUtil.h"
#include "modules/Telemetry/Sensor/DS248XOneWireSearch.h"
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

class StatefulOneWireSearch
{
  public:
    bool resetSearch()
    {
        resetCount++;
        lastDeviceFlag = false;
        return true;
    }

    bool search(bool devicePresent)
    {
        searchCount++;
        if (lastDeviceFlag) {
            lastDeviceFlag = false;
            return false;
        }
        if (!devicePresent) {
            return false;
        }
        lastDeviceFlag = true;
        return true;
    }

    void leaveSearchExhausted() { lastDeviceFlag = true; }

    uint8_t resetCount = 0;
    uint8_t searchCount = 0;

  private:
    bool lastDeviceFlag = false;
};

static bool scanChannel(StatefulOneWireSearch &driver, bool devicePresent)
{
    return resetAndSearchOneWire([&driver]() { return driver.resetSearch(); },
                                 [&driver, devicePresent]() { return driver.search(devicePresent); });
}

void test_shared_search_state_does_not_skip_odd_channels()
{
    StatefulOneWireSearch driver;
    const bool devicePresent[8] = {true, true, true, true, true, false, false, false};
    uint8_t foundCount = 0;

    for (uint8_t channel = 0; channel < 8; channel++) {
        if (scanChannel(driver, devicePresent[channel])) {
            foundCount++;
        }
    }

    TEST_ASSERT_EQUAL_UINT8(5, foundCount);
    TEST_ASSERT_EQUAL_UINT8(8, driver.resetCount);
    TEST_ASSERT_EQUAL_UINT8(8, driver.searchCount);
}

void test_reset_clears_warm_boot_search_state_before_searching()
{
    StatefulOneWireSearch driver;
    driver.leaveSearchExhausted();

    TEST_ASSERT_TRUE(scanChannel(driver, true));
    TEST_ASSERT_EQUAL_UINT8(1, driver.resetCount);
    TEST_ASSERT_EQUAL_UINT8(1, driver.searchCount);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_shared_search_state_does_not_skip_odd_channels);
    RUN_TEST(test_reset_clears_warm_boot_search_state_before_searching);
    exit(UNITY_END());
}

void loop() {}
