// Unit tests for KeypadInput::runOnce() in src/input/KeypadInput.cpp: one event per tap, and the
// repeat timing of a held direction key.
//
// Events are delivered synchronously, so an observer that blocks (an I2S key tone waits up to 600 ms
// for a cold speaker amp on the Seeed MeshPager X2) stops the poll in the middle of a pass. The repeat
// timer has to start after the event was delivered. Started from the timestamp taken at the top of the
// pass, it is already past the 400 ms repeat delay when the same pass checks it, against a key sample
// that is just as old: one tap moved the cursor twice, although the key had long been released.
//
// The hold cases pin the other side: a fix that merely suppressed repeats would pass the tap case.
#include "TestUtil.h"
#include "UptimeClock.h"
#include "input/InputBroker.h"
#include "input/KeypadInput.h"
#include <unity.h>

namespace
{
constexpr uint32_t START_MS = 100000;
constexpr uint32_t POLL_MS = 10;
constexpr uint32_t REPEAT_DELAY_MS = 400;
constexpr uint32_t REPEAT_INTERVAL_MS = 150;
constexpr uint32_t COLD_AMP_MS = 660; // lead-in plus tone, longer than REPEAT_DELAY_MS

// Key state as the hardware would report it at any moment, including while an observer blocks.
uint8_t heldKeys = 0;
uint32_t releaseAtMs = 0;

bool readKeys(uint8_t &pressedKeys)
{
    pressedKeys = Time::getMillis() < releaseAtMs ? heldKeys : 0;
    return true;
}

class KeypadProbe : public KeypadInput
{
  public:
    KeypadProbe() : KeypadInput(readKeys) {}
    using KeypadInput::runOnce;
};

class EventCounter
{
  public:
    explicit EventCounter(KeypadProbe &keypad) { observer.observe(&keypad); }
    int count = 0;
    uint32_t blockMs = 0; // how long delivering an event takes
    uint32_t lastDeliveredMs = 0;
    input_broker_event lastEvent = INPUT_BROKER_NONE;

  private:
    int onEvent(const InputEvent *event)
    {
        count++;
        lastEvent = event->inputEvent;
        Time::advanceTestMillis(blockMs);
        lastDeliveredMs = Time::getMillis();
        return 0;
    }
    CallbackObserver<EventCounter, const InputEvent *> observer{this, &EventCounter::onEvent};
};

void press(uint8_t key, uint32_t holdMs)
{
    heldKeys = key;
    releaseAtMs = Time::getMillis() + holdMs;
}

void pollUntil(KeypadProbe &keypad, uint32_t untilMs)
{
    while (Time::getMillis() < untilMs) {
        keypad.runOnce();
        Time::advanceTestMillis(POLL_MS);
    }
}

// Poll until the next event arrives and return the time since the previous one was delivered.
uint32_t gapToNextEvent(KeypadProbe &keypad, EventCounter &events)
{
    const int before = events.count;
    const uint32_t previousMs = events.lastDeliveredMs;
    for (int i = 0; i < 1000 && events.count == before; i++) {
        keypad.runOnce();
        if (events.count == before)
            Time::advanceTestMillis(POLL_MS);
    }
    TEST_ASSERT_EQUAL_INT_MESSAGE(before + 1, events.count, "a poll must deliver exactly one event");
    return events.lastDeliveredMs - events.blockMs - previousMs;
}
} // namespace

void setUp(void)
{
    Time::setTestMillis(START_MS);
    heldKeys = 0;
    releaseAtMs = 0;
}

void tearDown(void)
{
    Time::useRealClock();
}

void test_tap_emits_one_event()
{
    KeypadProbe keypad;
    TEST_ASSERT_TRUE(keypad.init());
    EventCounter events(keypad);

    press(KeypadInput::DOWN, 120);
    pollUntil(keypad, START_MS + 3000);

    TEST_ASSERT_EQUAL_INT(1, events.count);
    TEST_ASSERT_EQUAL_INT(INPUT_BROKER_DOWN, events.lastEvent);
}

void test_tap_emits_one_event_when_an_observer_blocks()
{
    KeypadProbe keypad;
    TEST_ASSERT_TRUE(keypad.init());
    EventCounter events(keypad);
    events.blockMs = COLD_AMP_MS;

    press(KeypadInput::DOWN, 120);
    pollUntil(keypad, START_MS + 3000);

    TEST_ASSERT_EQUAL_INT_MESSAGE(1, events.count, "the key was released while the observer blocked");
}

void test_held_key_repeats_after_the_delay_then_at_the_interval()
{
    KeypadProbe keypad;
    TEST_ASSERT_TRUE(keypad.init());
    EventCounter events(keypad);

    press(KeypadInput::UP, 5000);
    gapToNextEvent(keypad, events);
    TEST_ASSERT_EQUAL_UINT32(REPEAT_DELAY_MS, gapToNextEvent(keypad, events));
    TEST_ASSERT_EQUAL_UINT32(REPEAT_INTERVAL_MS, gapToNextEvent(keypad, events));
    TEST_ASSERT_EQUAL_UINT32(REPEAT_INTERVAL_MS, gapToNextEvent(keypad, events));
}

void test_held_key_keeps_its_repeat_timing_when_an_observer_blocks()
{
    KeypadProbe keypad;
    TEST_ASSERT_TRUE(keypad.init());
    EventCounter events(keypad);
    events.blockMs = COLD_AMP_MS;

    press(KeypadInput::UP, 10000);
    gapToNextEvent(keypad, events);
    TEST_ASSERT_EQUAL_UINT32(REPEAT_DELAY_MS, gapToNextEvent(keypad, events));
    TEST_ASSERT_EQUAL_UINT32(REPEAT_INTERVAL_MS, gapToNextEvent(keypad, events));
}

void test_held_confirm_does_not_repeat()
{
    KeypadProbe keypad;
    TEST_ASSERT_TRUE(keypad.init());
    EventCounter events(keypad);

    press(KeypadInput::CONFIRM, 2000);
    pollUntil(keypad, START_MS + 3000);

    TEST_ASSERT_EQUAL_INT(1, events.count);
    TEST_ASSERT_EQUAL_INT(INPUT_BROKER_SELECT, events.lastEvent);
}

void setup()
{
    initializeTestEnvironment();
    inputBroker = new InputBroker();

    UNITY_BEGIN();
    RUN_TEST(test_tap_emits_one_event);
    RUN_TEST(test_tap_emits_one_event_when_an_observer_blocks);
    RUN_TEST(test_held_key_repeats_after_the_delay_then_at_the_interval);
    RUN_TEST(test_held_key_keeps_its_repeat_timing_when_an_observer_blocks);
    RUN_TEST(test_held_confirm_does_not_repeat);
    exit(UNITY_END());
}

void loop() {}
