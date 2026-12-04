// Unit tests for ExternalNotificationModule::setExternalState() and its
// ambientColorChanged Observable in src/modules/ExternalNotificationModule.cpp.
//
// The module no longer calls AmbientLightingThread directly: it publishes the
// colour the ambient LEDs should show, and the thread
// (src/AmbientLightingThread.h) subscribes. That contract is what these tests
// pin - each setExternalState() call publishes exactly one colour, and turning
// an output off publishes all zeroes whatever colour the notification animation
// had reached, so the LEDs go dark when a notification ends.
//
// Regression guarded: dropping the notify (or notifying only when on) leaves
// the LEDs lit after a notification ends, or never lit at all, and nothing else
// in the native build would notice because ambientLightingThread is never
// created there. Turning "off" into "publish the stale animation colour" would
// do the same.
#include "Arduino.h"
#include "TestUtil.h"
#include "modules/ExternalNotificationModule.h"
#include <unity.h>
#include <vector>

// The animation colour globals defined in ExternalNotificationModule.cpp;
// setExternalState() reads them when on and zeroes them when off.
extern uint8_t red;
extern uint8_t green;
extern uint8_t blue;
extern uint8_t white;

class ColorRecorder : public Observer<const AmbientColor *>
{
  public:
    std::vector<AmbientColor> seen;

  protected:
    int onNotify(const AmbientColor *color) override
    {
        seen.push_back(*color);
        return 0;
    }
};

static ExternalNotificationModule *module = nullptr;
static ColorRecorder recorder;

void setUp(void)
{
    red = green = blue = white = 0;
    recorder.seen.clear();
}
void tearDown(void) {}

void test_off_publishes_all_zero_and_clears_animation_colour()
{
    red = 10;
    green = 20;
    blue = 30;
    white = 40;

    module->setExternalState(0, false);

    TEST_ASSERT_EQUAL_UINT32(1, recorder.seen.size());
    TEST_ASSERT_EQUAL_UINT8(0, recorder.seen[0].red);
    TEST_ASSERT_EQUAL_UINT8(0, recorder.seen[0].green);
    TEST_ASSERT_EQUAL_UINT8(0, recorder.seen[0].blue);
    TEST_ASSERT_EQUAL_UINT8(0, red);
    TEST_ASSERT_EQUAL_UINT8(0, white);
}

void test_on_publishes_current_animation_colour()
{
    red = 10;
    green = 20;
    blue = 30;

    module->setExternalState(0, true);

    TEST_ASSERT_EQUAL_UINT32(1, recorder.seen.size());
    TEST_ASSERT_EQUAL_UINT8(10, recorder.seen[0].red);
    TEST_ASSERT_EQUAL_UINT8(20, recorder.seen[0].green);
    TEST_ASSERT_EQUAL_UINT8(30, recorder.seen[0].blue);

    module->setExternalState(0, false);
}

void test_each_call_publishes_exactly_once_on_every_index()
{
    for (uint8_t index = 0; index < 3; index++) {
        recorder.seen.clear();
        module->setExternalState(index, true);
        TEST_ASSERT_EQUAL_UINT32(1, recorder.seen.size());
        module->setExternalState(index, false);
        TEST_ASSERT_EQUAL_UINT32(2, recorder.seen.size());
    }
}

void setup()
{
    initializeTestEnvironment();
    module = new ExternalNotificationModule();
    recorder.observe(&module->ambientColorChanged);

    UNITY_BEGIN();
    RUN_TEST(test_off_publishes_all_zero_and_clears_animation_colour);
    RUN_TEST(test_on_publishes_current_animation_colour);
    RUN_TEST(test_each_call_publishes_exactly_once_on_every_index);
    exit(UNITY_END());
}

void loop() {}
