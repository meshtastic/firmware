#include "Arduino.h"
#include "PowerStatus.h"
#include "TestUtil.h"
#include <cstdlib>
#include <unity.h>

using namespace meshtastic;

class PowerObserver : public Observer<const Status *>
{
  public:
    unsigned count = 0;
    uint8_t percent = 0;
    bool charging = false;

  protected:
    int onNotify(const Status *status) override
    {
        const auto *power = static_cast<const PowerStatus *>(status);
        count++;
        percent = power->getBatteryChargePercent();
        charging = power->getIsCharging();
        return 0;
    }
};

void setUp() {}
void tearDown() {}

static void test_percentage_change_notifies_at_same_voltage()
{
    PowerStatus status;
    PowerObserver observer;
    observer.observe(&status.onNewStatus);
    PowerStatus a(OptTrue, OptTrue, OptTrue, 4200, 99);
    PowerStatus b(OptTrue, OptTrue, OptTrue, 4200, 100);
    status.updateStatus(&a);
    status.updateStatus(&b);
    unsigned count = observer.count;
    uint8_t percent = observer.percent;
    observer.unobserve(&status.onNewStatus);
    TEST_ASSERT_EQUAL_UINT(2, count);
    TEST_ASSERT_EQUAL_UINT8(100, percent);
}

static void test_charging_change_notifies_at_same_voltage()
{
    PowerStatus status;
    PowerObserver observer;
    observer.observe(&status.onNewStatus);
    PowerStatus a(OptTrue, OptTrue, OptTrue, 4200, 100);
    PowerStatus b(OptTrue, OptTrue, OptFalse, 4200, 100);
    status.updateStatus(&a);
    status.updateStatus(&b);
    unsigned count = observer.count;
    bool charging = observer.charging;
    observer.unobserve(&status.onNewStatus);
    TEST_ASSERT_EQUAL_UINT(2, count);
    TEST_ASSERT_FALSE(charging);
}

static void test_unchanged_unknown_state_does_not_repeat_notifications()
{
    PowerStatus status;
    PowerObserver observer;
    observer.observe(&status.onNewStatus);
    PowerStatus a(OptUnknown, OptUnknown, OptUnknown, -1, 0);
    status.updateStatus(&a);
    status.updateStatus(&a);
    unsigned count = observer.count;
    observer.unobserve(&status.onNewStatus);
    TEST_ASSERT_EQUAL_UINT(1, count);
}

static void test_unchanged_known_state_is_silent_after_initial_notification()
{
    PowerStatus status;
    PowerObserver observer;
    observer.observe(&status.onNewStatus);
    PowerStatus a(OptTrue, OptFalse, OptFalse, 3700, 50);
    status.updateStatus(&a);
    status.updateStatus(&a);
    unsigned count = observer.count;
    observer.unobserve(&status.onNewStatus);
    TEST_ASSERT_EQUAL_UINT(1, count);
}

static void test_voltage_and_usb_changes_still_notify()
{
    PowerStatus status;
    PowerObserver observer;
    observer.observe(&status.onNewStatus);
    PowerStatus a(OptTrue, OptFalse, OptFalse, 3700, 50);
    PowerStatus b(OptTrue, OptFalse, OptFalse, 3800, 50);
    PowerStatus c(OptTrue, OptTrue, OptFalse, 3800, 50);
    status.updateStatus(&a);
    status.updateStatus(&b);
    status.updateStatus(&c);
    unsigned count = observer.count;
    observer.unobserve(&status.onNewStatus);
    TEST_ASSERT_EQUAL_UINT(3, count);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_percentage_change_notifies_at_same_voltage);
    RUN_TEST(test_charging_change_notifies_at_same_voltage);
    RUN_TEST(test_unchanged_unknown_state_does_not_repeat_notifications);
    RUN_TEST(test_unchanged_known_state_is_silent_after_initial_notification);
    RUN_TEST(test_voltage_and_usb_changes_still_notify);
    exit(UNITY_END());
}

void loop() {}
