// GPS::createGps() in src/gps/GPS.cpp may skip probing a known fixed position only
// when it can control receiver power without identification. Exercise the real factory,
// GPIO output, scheduler and UART: an overbroad guard strands UART-only receivers
// awake or prevents first-fix acquisition. Explicit enable must still work.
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

    static void setDetectedModel(GPS &instance, GnssModel_t model) { instance.gnssModel = model; }
};

class GpioTestShim
{
  public:
    // Only the factory's direct EN graph; board-specific splitters are not installed here.
    static void destroyFactoryEnablePin(GpioVirtPin *pin)
    {
        if (!pin)
            return;
        auto *transformer = pin->dependentPin;
        pin->dependentPin = nullptr;
        if (transformer) {
            auto *hardwarePin = static_cast<GpioHwPin *>(transformer->outPin);
            if (GPS_EN_ACTIVE)
                delete static_cast<GpioUnaryTransformer *>(transformer);
            else
                delete static_cast<GpioNotTransformer *>(transformer);
            delete hardwarePin;
        }
        delete pin;
    }
};

namespace
{
class RecordingGpsSerial : public FakeGpsSerial
{
  public:
    std::vector<uint8_t> written;

    size_t write(uint8_t byte) override
    {
        written.push_back(byte);
        return 1;
    }
};

RecordingGpsSerial serial;
constexpr uint32_t ENABLE_PIN = 2;
std::unique_ptr<GPS> savedGps;
int savedEnableLevel;
PowerMon testPowerMon;
PowerMon *savedPowerMon;
HardwareSerial *savedSerial;
decltype(config) savedConfig;
meshtastic_Position savedPosition;
bool savedHasGps;
std::string savedGpsdHost;

void createGps()
{
    gps = GPS::createGps();
    TEST_ASSERT_NOT_NULL(gps.get());
}

void assertDormant()
{
    TEST_ASSERT_FALSE(gps->isEnabled());
    TEST_ASSERT_EQUAL(GpioVirtPin::Off, gps->enablePin->get());
    TEST_ASSERT_EQUAL(!GPS_EN_ACTIVE, digitalRead(ENABLE_PIN));
    TEST_ASSERT_FALSE(GpsTestShim::runWhenDue(*gps));
    TEST_ASSERT_EQUAL_UINT32(0, serial.written.size());
}

void assertStartsProbe()
{
    TEST_ASSERT_TRUE(gps->isEnabled());
    TEST_ASSERT_EQUAL(GpioVirtPin::On, gps->enablePin->get());
    TEST_ASSERT_TRUE(GpsTestShim::runWhenDue(*gps));
    TEST_ASSERT_GREATER_THAN_UINT32(0, serial.written.size());
}
} // namespace

void setUp(void)
{
    savedGps = std::move(gps);
    savedEnableLevel = digitalRead(ENABLE_PIN);
    digitalWrite(ENABLE_PIN, GPS_EN_ACTIVE);
    savedConfig = config;
    savedPosition = localPosition;
    savedPowerMon = powerMon;
    savedHasGps = portduino_config.has_gps;
    savedGpsdHost = portduino_config.gpsd_host;
    savedSerial = GpsTestShim::replaceSerial(&serial);

    config.position = meshtastic_Config_PositionConfig_init_default;
    config.position.fixed_position = true;
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_ENABLED;
    config.position.gps_en_gpio = ENABLE_PIN;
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
    serial.written.clear();
}

void tearDown(void)
{
    if (gps) {
        gps->disable();
        GpioTestShim::destroyFactoryEnablePin(gps->enablePin);
        gps->enablePin = nullptr;
        gps.reset();
    }
    gps = std::move(savedGps);
    digitalWrite(ENABLE_PIN, savedEnableLevel);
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

void test_uart_only_fixed_position_keeps_receiver_discovery(void)
{
    config.position.gps_en_gpio = 0;
    createGps();
    assertStartsProbe();
}

void test_uart_only_disabled_mode_keeps_software_sleep_path(void)
{
    config.position.gps_mode = meshtastic_Config_PositionConfig_GpsMode_DISABLED;
    config.position.gps_en_gpio = 0;
    createGps();
    assertStartsProbe();
}

void test_unavailable_enable_pin_keeps_receiver_discovery(void)
{
    // Some variants use -1 as their absent EN pin; the factory resolves pins to int8_t.
    config.position.gps_en_gpio = UINT32_MAX;
    createGps();
    assertStartsProbe();
}

void test_uart_only_identified_ublox_can_receive_backup_command(void)
{
    config.position.gps_en_gpio = 0;
    createGps();
    assertStartsProbe();
    // Identification itself is outside this test; exercise the existing known-model sleep path.
    GpsTestShim::setDetectedModel(*gps, GNSS_MODEL_UBLOX8);
    serial.written.clear();
    gps->disable();
    const uint8_t expected[] = {0xFF, 0xB5, 0x62, 0x02, 0x41, 0x08, 0x00, 0x00, 0x00,
                                0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x4D, 0x3B};
    TEST_ASSERT_EQUAL_UINT32(sizeof(expected), serial.written.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, serial.written.data(), sizeof(expected));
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
    gps->enable();
    assertStartsProbe();
    TEST_ASSERT_EQUAL(GPS_EN_ACTIVE, digitalRead(ENABLE_PIN));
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
    RUN_TEST(test_uart_only_fixed_position_keeps_receiver_discovery);
    RUN_TEST(test_uart_only_disabled_mode_keeps_software_sleep_path);
    RUN_TEST(test_unavailable_enable_pin_keeps_receiver_discovery);
    RUN_TEST(test_uart_only_identified_ublox_can_receive_backup_command);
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
