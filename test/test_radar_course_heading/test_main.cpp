// graphics::CourseHeading (src/graphics/draw/CourseHeading.h): radar course-up from GPS course when there is no compass.
// Course is jitter below MIN_SPEED_KMH, so it must be ignored there and held only HOLD_MS after the last moving fix.
// Guards against the radar spinning while stationary, or staying course-up long after the node stopped.
#include "Arduino.h"
#include "TestUtil.h"
#include "graphics/draw/CourseHeading.h"
#include <cstdint>
#include <unity.h>

using graphics::CourseHeading;

static constexpr uint32_t kWalkKmh = 5;
static constexpr uint32_t kEastE5 = 90u * 100000u;
static constexpr uint32_t kSouthE5 = 180u * 100000u;

void setUp(void) {}
void tearDown(void) {}

void test_no_heading_before_any_movement(void)
{
    CourseHeading c;
    float deg = -1.0f;
    TEST_ASSERT_FALSE(c.update(true, 0, 0, kEastE5, 1000, deg));
}

void test_moving_uses_gps_course(void)
{
    CourseHeading c;
    float deg = 0.0f;
    TEST_ASSERT_TRUE(c.update(true, 0, kWalkKmh, kEastE5, 1000, deg));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 90.0f, deg);
}

void test_course_follows_turns(void)
{
    CourseHeading c;
    float deg = 0.0f;
    c.update(true, 0, kWalkKmh, kEastE5, 1000, deg);
    TEST_ASSERT_TRUE(c.update(true, 0, kWalkKmh, kSouthE5, 2000, deg));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 180.0f, deg);
}

void test_below_min_speed_is_ignored(void)
{
    CourseHeading c;
    float deg = 0.0f;
    TEST_ASSERT_FALSE(c.update(true, 0, CourseHeading::MIN_SPEED_KMH - 1, kEastE5, 1000, deg));
}

// Course reported while slow is jitter and must not rotate the radar.
void test_slowing_down_holds_last_course(void)
{
    CourseHeading c;
    float deg = 0.0f;
    c.update(true, 0, kWalkKmh, kEastE5, 1000, deg);
    TEST_ASSERT_TRUE(c.update(true, 0, 0, kSouthE5, 1000 + CourseHeading::HOLD_MS - 1, deg));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 90.0f, deg);
}

void test_hold_expires_back_to_north_up(void)
{
    CourseHeading c;
    float deg = 0.0f;
    c.update(true, 0, kWalkKmh, kEastE5, 1000, deg);
    TEST_ASSERT_FALSE(c.update(true, 0, 0, kEastE5, 1000 + CourseHeading::HOLD_MS, deg));
}

void test_lost_lock_drops_heading(void)
{
    CourseHeading c;
    float deg = 0.0f;
    c.update(true, 0, kWalkKmh, kEastE5, 1000, deg);
    TEST_ASSERT_FALSE(c.update(false, 0, kWalkKmh, kEastE5, 2000, deg));
}

// A sleeping GPS keeps its last speed, so an old fix must not keep course-up.
void test_stale_fix_drops_heading(void)
{
    CourseHeading c;
    float deg = 0.0f;
    c.update(true, 0, kWalkKmh, kEastE5, 1000, deg);
    TEST_ASSERT_FALSE(c.update(true, CourseHeading::HOLD_MS, kWalkKmh, kEastE5, 2000, deg));
}

void test_bogus_course_is_ignored(void)
{
    CourseHeading c;
    float deg = 0.0f;
    TEST_ASSERT_FALSE(c.update(true, 0, kWalkKmh, 360u * 100000u, 1000, deg));
}

void test_hold_survives_uptime_wrap(void)
{
    CourseHeading c;
    float deg = 0.0f;
    const uint32_t start = UINT32_MAX - 1000;
    c.update(true, 0, kWalkKmh, kEastE5, start, deg);
    TEST_ASSERT_TRUE(c.update(true, 0, 0, kEastE5, start + 5000, deg));
}

// Redraws keep re-reading a cached moving fix; the hold must still expire HOLD_MS after that fix.
void test_redraws_of_cached_fix_do_not_extend_hold(void)
{
    CourseHeading c;
    float deg = 0.0f;
    c.update(true, 0, kWalkKmh, kEastE5, 1000, deg);
    c.update(true, 29000, kWalkKmh, kEastE5, 30000, deg);
    TEST_ASSERT_FALSE(c.update(true, 0, 0, kEastE5, 1000 + CourseHeading::HOLD_MS, deg));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_no_heading_before_any_movement);
    RUN_TEST(test_moving_uses_gps_course);
    RUN_TEST(test_course_follows_turns);
    RUN_TEST(test_below_min_speed_is_ignored);
    RUN_TEST(test_slowing_down_holds_last_course);
    RUN_TEST(test_hold_expires_back_to_north_up);
    RUN_TEST(test_lost_lock_drops_heading);
    RUN_TEST(test_stale_fix_drops_heading);
    RUN_TEST(test_bogus_course_is_ignored);
    RUN_TEST(test_hold_survives_uptime_wrap);
    RUN_TEST(test_redraws_of_cached_fix_do_not_extend_hold);
    exit(UNITY_END());
}

void loop() {}
