// graphics::placeLabel (RadarFullLayout.h): radar-only labels stay on screen and never overlap when nodes cluster.
#include "Arduino.h"
#include "TestUtil.h"
#include "graphics/draw/RadarFullLayout.h"
#include <unity.h>
#include <vector>

using graphics::LabelBox;
using graphics::placeLabel;

static const LabelBox kScreen = {0, 0, 200, 200};
static constexpr int kR = 3;
static constexpr int kW = 30;
static constexpr int kH = 12;

void setUp(void) {}
void tearDown(void) {}

void test_prefers_right_of_marker(void)
{
    LabelBox out;
    TEST_ASSERT_TRUE(placeLabel(100, 100, kR, kW, kH, kScreen, {}, out));
    TEST_ASSERT_EQUAL_INT(100 + kR + 2, out.x0);
    TEST_ASSERT_EQUAL_INT(kW, out.x1 - out.x0);
    TEST_ASSERT_EQUAL_INT(kH, out.y1 - out.y0);
}

void test_flips_left_at_right_edge(void)
{
    LabelBox out;
    TEST_ASSERT_TRUE(placeLabel(190, 100, kR, kW, kH, kScreen, {}, out));
    TEST_ASSERT_TRUE(out.x1 <= 190 - kR);
    TEST_ASSERT_TRUE(out.x0 >= kScreen.x0);
}

void test_goes_above_when_sides_are_taken(void)
{
    const std::vector<LabelBox> taken = {{60, 97, 140, 103}};
    LabelBox out;
    TEST_ASSERT_TRUE(placeLabel(100, 100, kR, kW, kH, kScreen, taken, out));
    TEST_ASSERT_TRUE(out.y1 <= 100 - kR);
}

void test_never_overlaps_a_taken_box(void)
{
    const std::vector<LabelBox> taken = {{120, 95, 160, 105}, {60, 99, 96, 101}};
    LabelBox out;
    TEST_ASSERT_TRUE(placeLabel(100, 100, kR, kW, kH, kScreen, taken, out));
    for (const LabelBox &t : taken)
        TEST_ASSERT_FALSE(graphics::boxesOverlap(out, t));
}

void test_drops_label_when_boxed_in(void)
{
    const std::vector<LabelBox> taken = {{40, 60, 160, 140}};
    LabelBox out;
    TEST_ASSERT_FALSE(placeLabel(100, 100, kR, kW, kH, kScreen, taken, out));
}

void test_stays_inside_bounds_near_an_edge(void)
{
    LabelBox out;
    TEST_ASSERT_TRUE(placeLabel(10, 10, kR, kW, kH, kScreen, {}, out));
    TEST_ASSERT_TRUE(out.x0 >= 0 && out.y0 >= 0 && out.x1 <= 200 && out.y1 <= 200);
}

void test_respects_a_one_pixel_box(void)
{
    const std::vector<LabelBox> taken = {{100, 100, 101, 101}};
    LabelBox out;
    TEST_ASSERT_TRUE(placeLabel(95, 100, kR, kW, kH, kScreen, taken, out));
    TEST_ASSERT_FALSE(graphics::boxesOverlap(out, taken[0]));
    TEST_ASSERT_TRUE(out.x1 <= 100 || out.x0 >= 101 || out.y1 <= 100 || out.y0 >= 101);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_prefers_right_of_marker);
    RUN_TEST(test_flips_left_at_right_edge);
    RUN_TEST(test_goes_above_when_sides_are_taken);
    RUN_TEST(test_never_overlaps_a_taken_box);
    RUN_TEST(test_drops_label_when_boxed_in);
    RUN_TEST(test_stays_inside_bounds_near_an_edge);
    RUN_TEST(test_respects_a_one_pixel_box);
    exit(UNITY_END());
}

void loop() {}
