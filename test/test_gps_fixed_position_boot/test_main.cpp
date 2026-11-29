// GPS::createGps() in src/gps/GPS.cpp must not start probing a receiver when a
// usable fixed position already exists. Exercise the real factory, power control
// and scheduler with a silent UART: a missing boot guard would enable the thread
// and emit probe commands, while an overbroad guard would prevent first-fix
// acquisition or an explicit later enable. Zero on one coordinate axis is valid.
#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "NodeDB.h"
#include "PowerMon.h"
#include "gps/GPS.h"
#include "support/FakeGpsSerial.h"

#if defined(ARCH_PORTDUINO)
#include "platform/portduino/PortduinoGlue.h"

class GpsTestShim
{
  public:
    static HardwareSerial *replaceSerial(HardwareSerial *serial)
    {
        auto previous = GPS::_serial_gps;
        GPS::_serial_gps = serial;
        return previous;
    }

    static bool runWhenDue(GPS &instance)
    {
        if (!instance.shouldRun(millis() + 1000))
            return false;
        instance.run();
        return true;
    }
};

namespace
{
class RecordingGpsSerial : public FakeGpsSerial
{
  public:
    size_t bytesWritten = 0;

    size_t write(uint8_t) override
    {
        ++bytesWritten;
        return 1;
    }
};

RecordingGpsSerial serial;
std::unique_ptr<GPS> testGps;
PowerMon testPowerMon;
PowerMon *savedPowerMon;
HardwareSerial *savedSerial;
decltype(config) savedConfig;
meshtastic_Position savedPosition;
bool savedHasGps;
std::string savedGpsdHost;

void createGps()
{
    testGps = GPS::createGps();
    TEST_ASSERT_NOT_NULL(testGps.get());
}

void assertDormant()
{
    TEST_ASSERT_FALSE(testGps->isEnabled());
    TEST_ASSERT_EQUAL(GpioVirtPin::Off, testGps->enablePin->get());
    TEST_ASSERT_FALSE(GpsTestShim::runWhenDue(*testGps));
    TEST_ASSERT_EQUAL_UINT32(0, serial.bytesWritten);
}

void assertStartsProbe()
{
    TEST_ASSERT_TRUE(testGps->isEnabled());
    TEST_ASSERT_EQUAL(GpioVirtPin::On, testGps->enablePin->get());
    TEST_ASSERT_TRUE(GpsTestShim::runWhenDue(*testGps));
    TEST_ASSERT_GREATER_THAN_UINT32(0, serial.bytesWritten);
}
} // namespace

void setUp(void)
{
    savedConfig = config;
    savedPosition = localPosition;
    savedPowerMon = powerMon;
    savedHasGps = portduino_config.has_gps;
    savedGpsdHost = portduino_config.gpsd_host;
    savedSerial = GpsTestShim::replaceSerial(&serial);

    config.position = meshtastic_Config_PositionConfig_init_default;
    config.position.fixed_position = true;
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
    config.device.role = meshtastic_Config_DeviceConfig_Role_CLIENT;
    config.power.is_power_saving = false;
    localPosition = meshtastic_Position_init_default;
    localPosition.latitude_i = 420000000;
    localPosition.longitude_i = 190000000;
    portduino_config.has_gps = true;
    portduino_config.gpsd_host.clear();
    testPowerMon = PowerMon();
    powerMon = &testPowerMon;
    serial.feed({});
    serial.bytesWritten = 0;
}

void tearDown(void)
{
    if (testGps) {
        testGps->disable();
        // Factory pins have firmware lifetime; the test owns its unconnected virtual pin.
        delete testGps->enablePin;
        testGps->enablePin = nullptr;
        testGps.reset();
    }
    GpsTestShim::replaceSerial(savedSerial);
    powerMon = savedPowerMon;
    portduino_config.has_gps = savedHasGps;
    portduino_config.gpsd_host = savedGpsdHost;
    config = savedConfig;
    localPosition = savedPosition;
}

void test_known_fixed_position_starts_dormant_without_probe(void)
{
    createGps();
    assertDormant();
    TEST_ASSERT_EQUAL(meshtastic_Config_PositionConfig_GpsMode_ENABLED, config.position.gps_mode);
    TEST_ASSERT_EQUAL_INT32(420000000, localPosition.latitude_i);
    TEST_ASSERT_EQUAL_INT32(190000000, localPosition.longitude_i);
}

void test_equator_fixed_position_starts_dormant(void)
{
    localPosition.latitude_i = 0;
    createGps();
    assertDormant();
}

void test_prime_meridian_fixed_position_starts_dormant(void)
{
    localPosition.longitude_i = 0;
    createGps();
    assertDormant();
}

void test_fixed_position_without_coordinates_still_probes(void)
{
    localPosition = meshtastic_Position_init_default;
    createGps();
    assertStartsProbe();
}

void test_time_only_position_does_not_suppress_acquisition(void)
{
    localPosition = meshtastic_Position_init_default;
    localPosition.time = 1800000000;
    createGps();
    assertStartsProbe();
}

void test_mobile_mode_still_probes_with_cached_coordinates(void)
{
    config.position.fixed_position = false;
    createGps();
    assertStartsProbe();
}

void test_explicit_enable_resumes_probe_from_fixed_position_boot(void)
{
    createGps();
    assertDormant();
    testGps->enable();
    assertStartsProbe();
}

void test_disabled_mode_with_fixed_position_does_not_probe(void)
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_DISABLED;
    createGps();
    assertDormant();
    TEST_ASSERT_EQUAL(meshtastic_Config_PositionConfig_GpsMode_DISABLED, config.position.gps_mode);
}

void test_sleepy_tracker_keeps_its_fresh_position_acquisition(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_TRACKER;
    config.power.is_power_saving = true;
    createGps();
    assertStartsProbe();
}

void test_sleepy_tak_tracker_keeps_its_fresh_position_acquisition(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_TAK_TRACKER;
    config.power.is_power_saving = true;
    createGps();
    assertStartsProbe();
}

void test_tracker_without_power_saving_uses_fixed_position(void)
{
    config.device.role = meshtastic_Config_DeviceConfig_Role_TRACKER;
    createGps();
    assertDormant();
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_known_fixed_position_starts_dormant_without_probe);
    RUN_TEST(test_equator_fixed_position_starts_dormant);
    RUN_TEST(test_prime_meridian_fixed_position_starts_dormant);
    RUN_TEST(test_fixed_position_without_coordinates_still_probes);
    RUN_TEST(test_time_only_position_does_not_suppress_acquisition);
    RUN_TEST(test_mobile_mode_still_probes_with_cached_coordinates);
    RUN_TEST(test_explicit_enable_resumes_probe_from_fixed_position_boot);
    RUN_TEST(test_disabled_mode_with_fixed_position_does_not_probe);
    RUN_TEST(test_sleepy_tracker_keeps_its_fresh_position_acquisition);
    RUN_TEST(test_sleepy_tak_tracker_keeps_its_fresh_position_acquisition);
    RUN_TEST(test_tracker_without_power_saving_uses_fixed_position);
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
    TEST_IGNORE_MESSAGE("GPS startup factory tests require the native UART fixture");
    exit(UNITY_END());
}
void loop() {}
#endif
