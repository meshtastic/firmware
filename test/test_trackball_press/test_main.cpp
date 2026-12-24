// Unit tests for TrackballInterruptBase::updatePress(): short/long classification, the interrupt
// latch that keeps a tap released between polls, and repeat timing across the millis() rollover.
//
// Also TrackballInterruptBase::updateDirection(), the 5-way stick's direction state machine. A stick
// rolled from one direction to the next rarely reads as centred at a 50 ms poll, so the new direction
// must fire once the old one lets go; otherwise the press is lost (and a game of Snake with it). While
// a direction is held, brushing a neighbour must neither fire nor hijack the repeat.
// noteDirectionRelease() covers polls whose one event went to the press button: a release missed there
// makes the next press of the same direction look like a continued hold, and it is lost.
// The interrupt latch outranks the pin scan: it alone knows which press came last, and it is the only
// sign of a release and re-press that both fell between two polls.
#include "TestUtil.h"
#include "UptimeClock.h"
#include "input/TrackballInterruptBase.h"
#include <unity.h>

namespace
{
// updatePress() is protected: expose it without touching any GPIO.
class PressProbe : public TrackballInterruptBase
{
  public:
    PressProbe() : TrackballInterruptBase("tbpress") {}
    using TrackballInterruptBase::noteDirectionRelease;
    using TrackballInterruptBase::PressResult;
    using TrackballInterruptBase::TB_ACTION_DOWN;
    using TrackballInterruptBase::TB_ACTION_LEFT;
    using TrackballInterruptBase::TB_ACTION_NONE;
    using TrackballInterruptBase::TB_ACTION_RIGHT;
    using TrackballInterruptBase::TB_ACTION_UP;
    using TrackballInterruptBase::updateDirection;
    using TrackballInterruptBase::updatePress;
};

constexpr uint32_t LONG_PRESS_MS = 500;
constexpr uint32_t LONG_REPEAT_MS = 300;
constexpr uint32_t START_MS = 100000;
constexpr uint32_t POLL_MS = 50;

// updateDirection() pin mask bits
constexpr uint8_t UP_LOW = 1u << 0;
constexpr uint8_t DOWN_LOW = 1u << 1;
constexpr uint8_t LEFT_LOW = 1u << 2;
} // namespace

void setUp(void)
{
    Time::setTestMillis(START_MS);
}

void tearDown(void)
{
    Time::useRealClock();
}

void test_tap_released_before_poll_emits_short()
{
    PressProbe tb;
    TEST_ASSERT_TRUE(PressProbe::PressResult::Short == tb.updatePress(true, START_MS, false));
}

void test_held_then_released_under_threshold_emits_short()
{
    PressProbe tb;
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(true, START_MS, true));

    Time::advanceTestMillis(LONG_PRESS_MS - 1);
    TEST_ASSERT_TRUE(PressProbe::PressResult::Short == tb.updatePress(false, 0, false));
}

void test_still_held_under_threshold_emits_nothing()
{
    PressProbe tb;
    tb.updatePress(true, START_MS, true);

    Time::advanceTestMillis(LONG_PRESS_MS / 2);
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(false, 0, true));
}

void test_hold_emits_long_repeats_at_the_repeat_interval()
{
    PressProbe tb;
    tb.updatePress(true, START_MS, true);

    Time::advanceTestMillis(LONG_PRESS_MS);
    TEST_ASSERT_TRUE(PressProbe::PressResult::LongRepeat == tb.updatePress(false, 0, true));

    Time::advanceTestMillis(LONG_REPEAT_MS - 1);
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(false, 0, true));

    Time::advanceTestMillis(1);
    TEST_ASSERT_TRUE(PressProbe::PressResult::LongRepeat == tb.updatePress(false, 0, true));
}

void test_release_after_long_press_emits_nothing()
{
    PressProbe tb;
    tb.updatePress(true, START_MS, true);

    Time::advanceTestMillis(LONG_PRESS_MS);
    TEST_ASSERT_TRUE(PressProbe::PressResult::LongRepeat == tb.updatePress(false, 0, true));

    Time::advanceTestMillis(10);
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(false, 0, false));
}

void test_press_after_release_is_tracked_again()
{
    PressProbe tb;
    tb.updatePress(true, START_MS, true);
    Time::advanceTestMillis(10);
    TEST_ASSERT_TRUE(PressProbe::PressResult::Short == tb.updatePress(false, 0, false));

    Time::advanceTestMillis(10);
    const uint32_t secondIrq = Time::getMillis();
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(true, secondIrq, true));

    Time::advanceTestMillis(LONG_PRESS_MS);
    TEST_ASSERT_TRUE(PressProbe::PressResult::LongRepeat == tb.updatePress(false, 0, true));
}

void test_idle_poll_emits_nothing()
{
    PressProbe tb;
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(false, 0, false));
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(false, 0, true));
}

void test_hold_across_the_millis_wrap()
{
    PressProbe tb;
    const uint32_t nearWrap = 0xFFFFFF00u;
    Time::setTestMillis(nearWrap);
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(true, nearWrap, true));

    // Crosses the 32-bit rollover mid-press; a raw millis() compare would fire or stall here.
    Time::advanceTestMillis(LONG_PRESS_MS);
    TEST_ASSERT_TRUE(PressProbe::PressResult::LongRepeat == tb.updatePress(false, 0, true));
}

// A delayed first poll must not report a long hold as a tap just because the pin is already high.
void test_long_hold_released_before_first_poll_is_not_short()
{
    PressProbe tb;
    const uint32_t irq = Time::getMillis();
    Time::advanceTestMillis(LONG_PRESS_MS);
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(true, irq, false));
}

// A repeat emitted exactly when the clock reads 0 must not be mistaken for "no repeat sent yet".
void test_repeat_emitted_at_clock_zero_still_waits()
{
    PressProbe tb;
    const uint32_t beforeWrap = 0u - LONG_PRESS_MS; // start + LONG_PRESS_MS wraps to exactly 0
    Time::setTestMillis(beforeWrap);
    tb.updatePress(true, beforeWrap, true);

    Time::advanceTestMillis(LONG_PRESS_MS);
    TEST_ASSERT_EQUAL_UINT32(0, Time::getMillis());
    TEST_ASSERT_TRUE(PressProbe::PressResult::LongRepeat == tb.updatePress(false, 0, true));

    Time::advanceTestMillis(LONG_REPEAT_MS - 1);
    TEST_ASSERT_TRUE(PressProbe::PressResult::None == tb.updatePress(false, 0, true));

    Time::advanceTestMillis(1);
    TEST_ASSERT_TRUE(PressProbe::PressResult::LongRepeat == tb.updatePress(false, 0, true));
}

void test_direction_press_emits_once_then_waits()
{
    PressProbe tb;
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_UP, tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW));

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_NONE, tb.updateDirection(PressProbe::TB_ACTION_NONE, UP_LOW));
}

void test_direction_without_interrupt_emits_nothing()
{
    PressProbe tb;
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_NONE, tb.updateDirection(PressProbe::TB_ACTION_NONE, UP_LOW));
}

// The gap between contacts fell between polls: no poll ever saw the stick centred.
void test_direction_roll_without_centring_emits_the_new_direction()
{
    PressProbe tb;
    tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW);

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_LEFT, tb.updateDirection(PressProbe::TB_ACTION_LEFT, LEFT_LOW));
}

// Both contacts closed at one poll, which consumes LEFT's interrupt: the next poll must still see it.
void test_direction_roll_with_overlap_emits_the_new_direction()
{
    PressProbe tb;
    tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW);

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_NONE, tb.updateDirection(PressProbe::TB_ACTION_LEFT, UP_LOW | LEFT_LOW));

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_LEFT, tb.updateDirection(PressProbe::TB_ACTION_NONE, LEFT_LOW));
}

// UP precedes LEFT in the scan order, so an unguarded repeat reports the brushed UP instead.
void test_direction_repeat_ignores_a_brushed_neighbour()
{
    PressProbe tb;
    tb.updateDirection(PressProbe::TB_ACTION_LEFT, LEFT_LOW);

    int repeats = 0;
    for (uint32_t t = POLL_MS; t <= 2 * LONG_PRESS_MS; t += POLL_MS) {
        Time::advanceTestMillis(POLL_MS);
        const auto emitted = tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW | LEFT_LOW);
        if (t < LONG_PRESS_MS)
            TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_NONE, emitted);
        if (emitted != PressProbe::TB_ACTION_NONE) {
            TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_LEFT, emitted);
            repeats++;
        }
    }
    TEST_ASSERT_EQUAL_INT(4, repeats); // at 500, 650, 800 and 950 ms
}

// UP let go on a poll claimed by the press button, then pressed again before the next one.
void test_direction_repress_after_release_on_a_press_poll_emits()
{
    PressProbe tb;
    tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW);

    Time::advanceTestMillis(POLL_MS);
    tb.noteDirectionRelease(0);

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_UP, tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW));

    // The new press is an ordinary hold from here on.
    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_NONE, tb.updateDirection(PressProbe::TB_ACTION_NONE, UP_LOW));
}

// Rolled UP to LEFT during a claimed poll, which also uses up LEFT's interrupt.
void test_direction_roll_during_a_press_poll_emits_the_new_direction()
{
    PressProbe tb;
    tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW);

    Time::advanceTestMillis(POLL_MS);
    tb.noteDirectionRelease(LEFT_LOW);

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_LEFT, tb.updateDirection(PressProbe::TB_ACTION_NONE, LEFT_LOW));
}

// Both down by the next poll, LEFT last: the scan order would pick UP and leave LEFT marked stale.
void test_direction_latch_outranks_scan_order_after_a_release()
{
    PressProbe tb;
    tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW);

    Time::advanceTestMillis(POLL_MS);
    tb.noteDirectionRelease(0);

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_LEFT, tb.updateDirection(PressProbe::TB_ACTION_LEFT, UP_LOW | LEFT_LOW));
}

// No poll saw the pin high, so the new edge is the only evidence of the second tap. It also restarts
// the hold, so the repeat is timed from the second press.
void test_direction_repress_between_polls_emits_and_restarts_the_hold()
{
    PressProbe tb;
    tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW);

    Time::advanceTestMillis(LONG_PRESS_MS - POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_UP, tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW));

    for (uint32_t t = POLL_MS; t < LONG_PRESS_MS; t += POLL_MS) {
        Time::advanceTestMillis(POLL_MS);
        TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_NONE, tb.updateDirection(PressProbe::TB_ACTION_NONE, UP_LOW));
    }
    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_UP, tb.updateDirection(PressProbe::TB_ACTION_NONE, UP_LOW));
}

// Still down through the claimed poll: no release, so no second event.
void test_direction_held_through_a_press_poll_does_not_reemit()
{
    PressProbe tb;
    tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW);

    Time::advanceTestMillis(POLL_MS);
    tb.noteDirectionRelease(UP_LOW);

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_NONE, tb.updateDirection(PressProbe::TB_ACTION_NONE, UP_LOW));
}

// A pin that was already low before the press (a trackball at rest can do this) is not a new press.
void test_direction_pin_low_since_before_the_press_does_not_take_over()
{
    PressProbe tb;
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_UP, tb.updateDirection(PressProbe::TB_ACTION_UP, UP_LOW | DOWN_LOW));

    Time::advanceTestMillis(POLL_MS);
    TEST_ASSERT_EQUAL_INT(PressProbe::TB_ACTION_NONE, tb.updateDirection(PressProbe::TB_ACTION_NONE, DOWN_LOW));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_tap_released_before_poll_emits_short);
    RUN_TEST(test_held_then_released_under_threshold_emits_short);
    RUN_TEST(test_still_held_under_threshold_emits_nothing);
    RUN_TEST(test_hold_emits_long_repeats_at_the_repeat_interval);
    RUN_TEST(test_release_after_long_press_emits_nothing);
    RUN_TEST(test_press_after_release_is_tracked_again);
    RUN_TEST(test_idle_poll_emits_nothing);
    RUN_TEST(test_hold_across_the_millis_wrap);
    RUN_TEST(test_long_hold_released_before_first_poll_is_not_short);
    RUN_TEST(test_repeat_emitted_at_clock_zero_still_waits);
    RUN_TEST(test_direction_press_emits_once_then_waits);
    RUN_TEST(test_direction_without_interrupt_emits_nothing);
    RUN_TEST(test_direction_roll_without_centring_emits_the_new_direction);
    RUN_TEST(test_direction_roll_with_overlap_emits_the_new_direction);
    RUN_TEST(test_direction_repeat_ignores_a_brushed_neighbour);
    RUN_TEST(test_direction_repress_after_release_on_a_press_poll_emits);
    RUN_TEST(test_direction_roll_during_a_press_poll_emits_the_new_direction);
    RUN_TEST(test_direction_latch_outranks_scan_order_after_a_release);
    RUN_TEST(test_direction_repress_between_polls_emits_and_restarts_the_hold);
    RUN_TEST(test_direction_held_through_a_press_poll_does_not_reemit);
    RUN_TEST(test_direction_pin_low_since_before_the_press_does_not_take_over);
    exit(UNITY_END());
}

void loop() {}
