// A missing controller can leave Arduino BLEDevice::init waiting indefinitely.
// The main task must be able to give up without racing a second init or freeing
// the stack under the worker. A late success must not start advertising.
#include "Arduino.h"
#include "TestUtil.h"
#include "nimble/NimbleStartup.h"
#include <cstdlib>
#include <unity.h>

void setUp() {}
void tearDown() {}

static void test_sync_allows_setup_once_and_normal_teardown()
{
    NimbleStartup startup;
    TEST_ASSERT_TRUE(startup.canRelease());
    TEST_ASSERT_TRUE(startup.begin());
    TEST_ASSERT_TRUE(startup.waiting());
    TEST_ASSERT_FALSE(startup.begin());
    TEST_ASSERT_FALSE(startup.canRelease());
    startup.complete(true);
    TEST_ASSERT_FALSE(startup.waiting());
    TEST_ASSERT_TRUE(startup.finish());
    TEST_ASSERT_FALSE(startup.finish());
    TEST_ASSERT_TRUE(startup.canRelease());
    TEST_ASSERT_TRUE(startup.begin());
}

static void test_timeout_prevents_retry_and_ignores_late_completion()
{
    NimbleStartup startup;
    TEST_ASSERT_TRUE(startup.begin());
    TEST_ASSERT_FALSE(startup.finish());
    TEST_ASSERT_FALSE(startup.waiting());
    TEST_ASSERT_FALSE(startup.canRelease());
    TEST_ASSERT_FALSE(startup.begin());
    startup.complete(true);
    TEST_ASSERT_FALSE(startup.finish());
    TEST_ASSERT_FALSE(startup.canRelease());
    TEST_ASSERT_FALSE(startup.begin());
}

static void test_failed_init_does_not_create_services_or_retry()
{
    NimbleStartup startup;
    TEST_ASSERT_TRUE(startup.begin());
    startup.complete(false);
    TEST_ASSERT_FALSE(startup.waiting());
    TEST_ASSERT_FALSE(startup.finish());
    TEST_ASSERT_FALSE(startup.begin());
    TEST_ASSERT_TRUE(startup.canRelease());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_sync_allows_setup_once_and_normal_teardown);
    RUN_TEST(test_timeout_prevents_retry_and_ignores_late_completion);
    RUN_TEST(test_failed_init_does_not_create_services_or_retry);
    exit(UNITY_END());
}

void loop() {}
