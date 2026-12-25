// Air-quality index band tables.
//
// Why: three different 0-500 indices reach the screen and each has its own "good" point -
// IAQ at 0, Sensirion's VOC Index at 100. A band table copied between them reads plausibly
// and is wrong.
// Regression guarded: a cut moving, and the IAQ wording drifting away from Meshtastic-Apple's
// Iaq enum, which is the parity this suite exists to pin.

#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "modules/Telemetry/AirQualityBands.h"
#include <cmath>
#include <cstring>
#include <initializer_list>

// Pure lookup tables with no platform dependencies, so this suite has no feature guard.

using namespace airquality;

namespace
{

void test_iaq_boundaries()
{
    // Cuts are Meshtastic-Apple's Iaq enum: 50/100/150/200/250/350.
    TEST_ASSERT_TRUE(iaqBand(0) == IaqBand::Excellent);
    TEST_ASSERT_TRUE(iaqBand(50) == IaqBand::Excellent);
    TEST_ASSERT_TRUE(iaqBand(51) == IaqBand::Good);
    TEST_ASSERT_TRUE(iaqBand(100) == IaqBand::Good);
    TEST_ASSERT_TRUE(iaqBand(101) == IaqBand::LightlyPolluted);
    TEST_ASSERT_TRUE(iaqBand(150) == IaqBand::LightlyPolluted);
    TEST_ASSERT_TRUE(iaqBand(151) == IaqBand::ModeratelyPolluted);
    TEST_ASSERT_TRUE(iaqBand(200) == IaqBand::ModeratelyPolluted);
    TEST_ASSERT_TRUE(iaqBand(201) == IaqBand::HeavilyPolluted);
    TEST_ASSERT_TRUE(iaqBand(250) == IaqBand::HeavilyPolluted);
    TEST_ASSERT_TRUE(iaqBand(251) == IaqBand::SeverelyPolluted);
    TEST_ASSERT_TRUE(iaqBand(350) == IaqBand::SeverelyPolluted);
    TEST_ASSERT_TRUE(iaqBand(351) == IaqBand::ExtremelyPolluted);
    TEST_ASSERT_TRUE(iaqBand(500) == IaqBand::ExtremelyPolluted);
}

void test_iaq_out_of_range_clamps()
{
    // iaq is uint32 on the wire and nothing bounds it to 500.
    TEST_ASSERT_TRUE(iaqBand(100000) == IaqBand::ExtremelyPolluted);
    TEST_ASSERT_TRUE(iaqBand(UINT32_MAX) == IaqBand::ExtremelyPolluted);
}

void test_iaq_alert_bands_align_with_existing_thresholds()
{
    // The banner fires above 150 and the buzzer above 200. Relabelling must not move either,
    // so those two points have to land exactly on a band start.
    TEST_ASSERT_TRUE(iaqBand(150) == IaqBand::LightlyPolluted);
    TEST_ASSERT_TRUE(iaqBand(151) == IaqBand::ModeratelyPolluted);
    TEST_ASSERT_TRUE(iaqBand(200) == IaqBand::ModeratelyPolluted);
    TEST_ASSERT_TRUE(iaqBand(201) == IaqBand::HeavilyPolluted);
}

void test_iaq_labels_match_apple_wording()
{
    TEST_ASSERT_EQUAL_STRING("Excellent", iaqBandLabel(IaqBand::Excellent));
    TEST_ASSERT_EQUAL_STRING("Good", iaqBandLabel(IaqBand::Good));
    TEST_ASSERT_EQUAL_STRING("Lightly Polluted", iaqBandLabel(IaqBand::LightlyPolluted));
    TEST_ASSERT_EQUAL_STRING("Moderately Polluted", iaqBandLabel(IaqBand::ModeratelyPolluted));
    TEST_ASSERT_EQUAL_STRING("Heavily Polluted", iaqBandLabel(IaqBand::HeavilyPolluted));
    TEST_ASSERT_EQUAL_STRING("Severely Polluted", iaqBandLabel(IaqBand::SeverelyPolluted));
    TEST_ASSERT_EQUAL_STRING("Extremely Polluted", iaqBandLabel(IaqBand::ExtremelyPolluted));
}

void test_iaq_short_labels_fit_a_narrow_panel()
{
    // The two-column layout gives ~10-11 chars on a 128px panel.
    for (uint32_t iaq : {0u, 75u, 120u, 175u, 225u, 300u, 400u}) {
        const char *s = iaqBandLabelShort(iaqBand(iaq));
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_TRUE(strlen(s) <= 9);
    }
}

void test_voc_boundaries()
{
    // 150 is Sensirion's one published number; 300 is ours.
    TEST_ASSERT_TRUE(vocBand(1) == VocBand::Normal);
    TEST_ASSERT_TRUE(vocBand(100) == VocBand::Normal); // the baseline itself
    TEST_ASSERT_TRUE(vocBand(150) == VocBand::Normal);
    TEST_ASSERT_TRUE(vocBand(151) == VocBand::Elevated);
    TEST_ASSERT_TRUE(vocBand(300) == VocBand::Elevated);
    TEST_ASSERT_TRUE(vocBand(301) == VocBand::High);
    TEST_ASSERT_TRUE(vocBand(500) == VocBand::High);
}

void test_voc_baseline_is_not_annotated()
{
    // 100 means "this room's own 24h average", which is not a quality claim. Labelling it
    // "Good" would assert something the index cannot support.
    TEST_ASSERT_NULL(vocBandLabel(VocBand::Normal));
    TEST_ASSERT_NULL(vocBandLabel(vocBand(100)));
    TEST_ASSERT_NULL(vocBandLabel(vocBand(60)));
    TEST_ASSERT_EQUAL_STRING("Elevated", vocBandLabel(VocBand::Elevated));
    TEST_ASSERT_EQUAL_STRING("High", vocBandLabel(VocBand::High));
}

void test_voc_and_iaq_disagree_at_the_same_number()
{
    // The whole reason for two tables: 100 is unremarkable on the VOC Index and the top of
    // "Good" on IAQ. Sharing a table would mislabel one of them.
    TEST_ASSERT_NULL(vocBandLabel(vocBand(100)));
    TEST_ASSERT_TRUE(iaqBand(100) == IaqBand::Good);
}

void test_pm_bands_follow_who_limits()
{
    // Each WHO limit is the top of its band; IT3 for PM2.5 is 37.5, so 37 is still Moderate and 38 is Poor.
    TEST_ASSERT_TRUE(pm25Band(15) == PmBand::Good);
    TEST_ASSERT_TRUE(pm25Band(16) == PmBand::Fair);
    TEST_ASSERT_TRUE(pm25Band(37) == PmBand::Moderate);
    TEST_ASSERT_TRUE(pm25Band(38) == PmBand::Poor);
    TEST_ASSERT_TRUE(pm25Band(75) == PmBand::VeryPoor);
    TEST_ASSERT_TRUE(pm25Band(76) == PmBand::Extreme);
    TEST_ASSERT_TRUE(pm100Band(45) == PmBand::Good);
    TEST_ASSERT_TRUE(pm100Band(46) == PmBand::Fair);
    TEST_ASSERT_TRUE(pm100Band(150) == PmBand::VeryPoor);
    TEST_ASSERT_TRUE(pm100Band(151) == PmBand::Extreme);
    // A value past uint32_t / 10 must not wrap back into Good.
    TEST_ASSERT_TRUE(pm25Band(UINT32_MAX) == PmBand::Extreme);
    // Without the widening, 429496730 * 10 wraps to 4 and would read Good.
    TEST_ASSERT_TRUE(pm25Band(429496730) == PmBand::Extreme);
}

void test_index_from_float_stays_in_range()
{
    // A packet can carry any float; the conversion must never leave uint16_t's range.
    TEST_ASSERT_EQUAL_UINT16(0, airquality::indexFromFloat(NAN));
    TEST_ASSERT_EQUAL_UINT16(0, airquality::indexFromFloat(-5.0f));
    TEST_ASSERT_EQUAL_UINT16(0, airquality::indexFromFloat(-1e9f));
    TEST_ASSERT_EQUAL_UINT16(150, airquality::indexFromFloat(150.7f));
    TEST_ASSERT_EQUAL_UINT16(65535, airquality::indexFromFloat(70000.0f));
    TEST_ASSERT_EQUAL_UINT16(65535, airquality::indexFromFloat(1e9f));
}

} // namespace

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();

    printf("\n=== Air quality band tables ===\n");
    RUN_TEST(test_iaq_boundaries);
    RUN_TEST(test_iaq_out_of_range_clamps);
    RUN_TEST(test_iaq_alert_bands_align_with_existing_thresholds);
    RUN_TEST(test_iaq_labels_match_apple_wording);
    RUN_TEST(test_iaq_short_labels_fit_a_narrow_panel);
    RUN_TEST(test_voc_boundaries);
    RUN_TEST(test_voc_baseline_is_not_annotated);
    RUN_TEST(test_voc_and_iaq_disagree_at_the_same_number);
    RUN_TEST(test_pm_bands_follow_who_limits);
    RUN_TEST(test_index_from_float_stays_in_range);

    exit(UNITY_END());
}

void loop() {}
