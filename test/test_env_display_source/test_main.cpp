// Pins which readings the BaseUI Environment screen follows: EnvironmentTelemetryModule::resolveDisplaySource()
// and the boot default in src/modules/Telemetry/EnvironmentTelemetry.{h,cpp}.
//
// The source picked in the menu is held in RAM only, so every boot starts from the default. That default was
// Mesh, and in Mesh mode the first reading heard from another node replaces the local one for good: a node with
// its own sensor showed some other node's temperature until the next reboot (#12425). The default is now Auto,
// which follows the local sensor when the node has one and the mesh when it has none.
//
// Deleting these assertions lets the default slide back to Mesh, or lets Auto ignore a local sensor, and the
// screen of every sensor node again drifts to remote readings a while after boot. The explicit choices must stay
// as picked whatever sensors are fitted, or the menu would stop meaning what it says.

#include "TestUtil.h"
#include "modules/Telemetry/EnvironmentTelemetry.h"
#include <unity.h>

using Source = EnvironmentTelemetryModule::DisplaySource;

void setUp() {}
void tearDown() {}

void test_bootDefault_isAuto()
{
    TEST_ASSERT_EQUAL_UINT8((uint8_t)Source::Auto, (uint8_t)EnvironmentTelemetryModule::getDisplaySource());
}

void test_auto_withALocalSensor_followsTheLocalSensor()
{
    TEST_ASSERT_EQUAL_UINT8((uint8_t)Source::LocalSensor,
                            (uint8_t)EnvironmentTelemetryModule::resolveDisplaySource(Source::Auto, true));
}

void test_auto_withoutALocalSensor_followsTheMesh()
{
    TEST_ASSERT_EQUAL_UINT8((uint8_t)Source::Mesh,
                            (uint8_t)EnvironmentTelemetryModule::resolveDisplaySource(Source::Auto, false));
}

void test_explicitChoice_isKept_whateverSensorsAreFitted()
{
    const Source explicitChoices[] = {Source::LocalSensor, Source::Mesh, Source::FavoriteNodesOnly};
    for (const Source chosen : explicitChoices) {
        TEST_ASSERT_EQUAL_UINT8((uint8_t)chosen, (uint8_t)EnvironmentTelemetryModule::resolveDisplaySource(chosen, true));
        TEST_ASSERT_EQUAL_UINT8((uint8_t)chosen, (uint8_t)EnvironmentTelemetryModule::resolveDisplaySource(chosen, false));
    }
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_bootDefault_isAuto); // first: it reads the untouched boot value
    RUN_TEST(test_auto_withALocalSensor_followsTheLocalSensor);
    RUN_TEST(test_auto_withoutALocalSensor_followsTheMesh);
    RUN_TEST(test_explicitChoice_isKept_whateverSensorsAreFitted);
    exit(UNITY_END());
}

void loop() {}
