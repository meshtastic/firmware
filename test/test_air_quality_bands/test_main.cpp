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
#include "modules/Telemetry/NowCast.h"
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

void test_aqi_pm25_breakpoints()
{
    // March 2024 revision of the EPA table.
    TEST_ASSERT_EQUAL_INT16(0, aqiFromPm25(0.0f));
    TEST_ASSERT_EQUAL_INT16(50, aqiFromPm25(9.0f));
    TEST_ASSERT_EQUAL_INT16(51, aqiFromPm25(9.1f));
    TEST_ASSERT_EQUAL_INT16(100, aqiFromPm25(35.4f));
    TEST_ASSERT_EQUAL_INT16(101, aqiFromPm25(35.5f));
    TEST_ASSERT_EQUAL_INT16(150, aqiFromPm25(55.4f));
    TEST_ASSERT_EQUAL_INT16(151, aqiFromPm25(55.5f));
    TEST_ASSERT_EQUAL_INT16(200, aqiFromPm25(125.4f));
    TEST_ASSERT_EQUAL_INT16(201, aqiFromPm25(125.5f));
    TEST_ASSERT_EQUAL_INT16(300, aqiFromPm25(225.4f));
    TEST_ASSERT_EQUAL_INT16(301, aqiFromPm25(225.5f));
    TEST_ASSERT_EQUAL_INT16(500, aqiFromPm25(325.4f));
}

void test_aqi_pm25_uses_the_2024_table_not_the_old_one()
{
    // The whole point of carrying our own table: before 2024, 12.0 ug/m3 was exactly the top of
    // Good. It is now well into Moderate, and a stale table would quietly under-report.
    TEST_ASSERT_EQUAL_INT16(56, aqiFromPm25(12.0f));
    TEST_ASSERT_TRUE(aqiBand(aqiFromPm25(12.0f)) == AqiBand::Moderate);
}

void test_aqi_truncates_before_the_lookup()
{
    // EPA truncates PM2.5 to one decimal, which closes the gap between 9.0 and 9.1.
    TEST_ASSERT_EQUAL_INT16(50, aqiFromPm25(9.05f));
    TEST_ASSERT_EQUAL_INT16(50, aqiFromPm25(9.09f));
    TEST_ASSERT_EQUAL_INT16(51, aqiFromPm25(9.1f));
    // PM10 truncates to a whole number.
    TEST_ASSERT_EQUAL_INT16(50, aqiFromPm100(54.9f));
    TEST_ASSERT_EQUAL_INT16(51, aqiFromPm100(55.0f));
}

void test_aqi_pm10_breakpoints()
{
    TEST_ASSERT_EQUAL_INT16(0, aqiFromPm100(0.0f));
    TEST_ASSERT_EQUAL_INT16(50, aqiFromPm100(54.0f));
    TEST_ASSERT_EQUAL_INT16(51, aqiFromPm100(55.0f));
    TEST_ASSERT_EQUAL_INT16(100, aqiFromPm100(154.0f));
    TEST_ASSERT_EQUAL_INT16(150, aqiFromPm100(254.0f));
    TEST_ASSERT_EQUAL_INT16(200, aqiFromPm100(354.0f));
    TEST_ASSERT_EQUAL_INT16(300, aqiFromPm100(424.0f));
    TEST_ASSERT_EQUAL_INT16(301, aqiFromPm100(425.0f));
    // One 301-500 band over 425-604, matching the current AQS table rather than a 400/500 split.
    TEST_ASSERT_EQUAL_INT16(500, aqiFromPm100(604.0f));
}

void test_aqi_off_the_top_and_bad_input()
{
    TEST_ASSERT_EQUAL_INT16(500, aqiFromPm25(1000.0f));
    TEST_ASSERT_EQUAL_INT16(500, aqiFromPm100(9999.0f));
    TEST_ASSERT_EQUAL_INT16(kAqiUnavailable, aqiFromPm25(NAN));
    TEST_ASSERT_EQUAL_INT16(kAqiUnavailable, aqiFromPm25(-1.0f));
    TEST_ASSERT_EQUAL_INT16(kAqiUnavailable, aqiFromPm100(NAN));
}

void test_aqi_is_the_worst_sub_index_not_the_average()
{
    TEST_ASSERT_EQUAL_INT16(101, aqiWorst(42, 101));
    TEST_ASSERT_EQUAL_INT16(101, aqiWorst(101, 42));
    TEST_ASSERT_EQUAL_INT16(42, aqiWorst(kAqiUnavailable, 42));
    TEST_ASSERT_EQUAL_INT16(42, aqiWorst(42, kAqiUnavailable));
    TEST_ASSERT_EQUAL_INT16(kAqiUnavailable, aqiWorst(kAqiUnavailable, kAqiUnavailable));
}

void test_aqi_band_cuts_and_wording()
{
    TEST_ASSERT_TRUE(aqiBand(50) == AqiBand::Good);
    TEST_ASSERT_TRUE(aqiBand(51) == AqiBand::Moderate);
    TEST_ASSERT_TRUE(aqiBand(100) == AqiBand::Moderate);
    TEST_ASSERT_TRUE(aqiBand(101) == AqiBand::UnhealthySensitive);
    TEST_ASSERT_TRUE(aqiBand(150) == AqiBand::UnhealthySensitive);
    TEST_ASSERT_TRUE(aqiBand(151) == AqiBand::Unhealthy);
    TEST_ASSERT_TRUE(aqiBand(200) == AqiBand::Unhealthy);
    TEST_ASSERT_TRUE(aqiBand(201) == AqiBand::VeryUnhealthy);
    TEST_ASSERT_TRUE(aqiBand(300) == AqiBand::VeryUnhealthy);
    TEST_ASSERT_TRUE(aqiBand(301) == AqiBand::Hazardous);
    TEST_ASSERT_EQUAL_STRING("Unhealthy for Sensitive Groups", aqiBandLabel(AqiBand::UnhealthySensitive));
    for (AqiBand b : {AqiBand::Good, AqiBand::Moderate, AqiBand::UnhealthySensitive, AqiBand::Unhealthy, AqiBand::VeryUnhealthy,
                      AqiBand::Hazardous})
        TEST_ASSERT_TRUE(strlen(aqiBandLabelShort(b)) <= 9); // fits beside a number on a 128px panel
}

void test_aqi_and_iaq_disagree_at_the_same_number()
{
    // Both are 0-500 with 0 clean, but they measure different things: 100 is the top of Moderate
    // air by EPA and already Good-to-Lightly-Polluted by IAQ. Never relabel one with the other.
    TEST_ASSERT_TRUE(aqiBand(100) == AqiBand::Moderate);
    TEST_ASSERT_TRUE(iaqBand(100) == IaqBand::Good);
}

constexpr uint32_t kHourAligned = 472222u * 3600u;

void test_nowcast_steady_air_is_the_plain_mean()
{
    NowCast nc;
    for (uint8_t h = 0; h < NowCast::kHours; h++)
        nc.add(kHourAligned + h * 3600u, 10.0f);
    const uint32_t now = kHourAligned + (NowCast::kHours - 1) * 3600u;
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, nc.concentration(now));
}

void test_nowcast_leans_on_the_recent_hours_when_air_is_moving()
{
    // 10, 10, then 20 in the current hour. Weight is 1 - (20-10)/20 = 0.5, so the weights are
    // 1, 0.5, 0.25 and the result is 27.5/1.75, well above the plain mean of 13.3.
    NowCast nc;
    nc.add(kHourAligned, 10.0f);
    nc.add(kHourAligned + 3600u, 10.0f);
    nc.add(kHourAligned + 7200u, 20.0f);
    const float got = nc.concentration(kHourAligned + 7200u);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 27.5f / 1.75f, got);
    TEST_ASSERT_TRUE(got > 13.4f);
}

void test_nowcast_refuses_without_two_of_the_three_recent_hours()
{
    NowCast nc;
    nc.add(kHourAligned, 10.0f);
    TEST_ASSERT_FLOAT_IS_NAN(nc.concentration(kHourAligned)); // one hour is not a trend

    // Plenty of history, but all of it older than the three most recent hours.
    NowCast stale;
    for (uint8_t h = 0; h < 6; h++)
        stale.add(kHourAligned + h * 3600u, 10.0f);
    TEST_ASSERT_FLOAT_IS_NAN(stale.concentration(kHourAligned + 9u * 3600u));
}

void test_nowcast_ages_out_and_ignores_bad_samples()
{
    NowCast nc;
    nc.add(kHourAligned, 10.0f);
    nc.add(kHourAligned + 3600u, 10.0f);
    TEST_ASSERT_FLOAT_IS_NOT_NAN(nc.concentration(kHourAligned + 3600u));
    // Every stored hour has aged past the 12 hour window.
    TEST_ASSERT_FLOAT_IS_NAN(nc.concentration(kHourAligned + 20u * 3600u));

    NowCast junk;
    junk.add(kHourAligned, NAN);
    junk.add(kHourAligned + 3600u, -5.0f);
    TEST_ASSERT_FLOAT_IS_NAN(junk.concentration(kHourAligned + 3600u));
}

void test_nowcast_averages_samples_inside_one_hour()
{
    NowCast nc;
    nc.add(kHourAligned, 10.0f);
    nc.add(kHourAligned + 60u, 30.0f); // same hour, so the hour is 20
    nc.add(kHourAligned + 3600u, 20.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 20.0f, nc.concentration(kHourAligned + 3600u));
}

void feedHours(NowCastSet &set, uint32_t node, uint32_t startEpoch, uint8_t hours, float ugm3)
{
    for (uint8_t h = 0; h < hours; h++)
        set.add(node, startEpoch + h * 3600u, ugm3);
}

void test_nowcast_set_keeps_reporting_nodes_apart()
{
    NowCastSet set;
    feedHours(set, 0xA, kHourAligned, 3, 10.0f);
    feedHours(set, 0xB, kHourAligned, 3, 50.0f);
    const uint32_t now = kHourAligned + 2u * 3600u;
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f, set.concentration(0xA, now));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 50.0f, set.concentration(0xB, now));
    TEST_ASSERT_FLOAT_IS_NAN(set.concentration(0xC, now)); // never heard from
}

void test_nowcast_set_turns_a_two_minute_cadence_into_hourly_means()
{
    // 30 samples an hour is what makes the hourly term a mean rather than one instant, and it is
    // roughly the cadence a node must report at to keep the sufficiency gate satisfied.
    NowCastSet set;
    for (uint32_t i = 0; i < 3u * 30u; i++)
        set.add(7u, kHourAligned + i * 120u, (i % 2) ? 30.0f : 10.0f);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 20.0f, set.concentration(7u, kHourAligned + 2u * 3600u));
}

void test_nowcast_set_evicts_the_node_heard_from_least_recently()
{
    NowCastSet set;
    const uint32_t now = kHourAligned + 2u * 3600u;
    for (uint8_t i = 0; i < NowCastSet::kNodes; i++)
        feedHours(set, 100u + i, kHourAligned + i * 60u, 3, 10.0f);
    TEST_ASSERT_FLOAT_IS_NOT_NAN(set.concentration(100u, now));

    feedHours(set, 999u, kHourAligned + 10u * 60u, 3, 10.0f);
    TEST_ASSERT_FLOAT_IS_NAN(set.concentration(100u, now));
    TEST_ASSERT_FLOAT_IS_NOT_NAN(set.concentration(999u, now));
    TEST_ASSERT_FLOAT_IS_NOT_NAN(set.concentration(100u + NowCastSet::kNodes - 1u, now));
}

void test_nowcast_set_does_not_hand_a_new_node_the_evicted_history()
{
    NowCastSet set;
    for (uint8_t i = 0; i < NowCastSet::kNodes; i++)
        feedHours(set, 200u + i, kHourAligned + i * 60u, 3, 500.0f);
    set.add(777u, kHourAligned + 2u * 3600u, 5.0f); // one sample into a recycled slot
    TEST_ASSERT_FLOAT_IS_NAN(set.concentration(777u, kHourAligned + 2u * 3600u));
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
    RUN_TEST(test_index_from_float_stays_in_range);

    printf("\n=== EPA AQI ===\n");
    RUN_TEST(test_aqi_pm25_breakpoints);
    RUN_TEST(test_aqi_pm25_uses_the_2024_table_not_the_old_one);
    RUN_TEST(test_aqi_truncates_before_the_lookup);
    RUN_TEST(test_aqi_pm10_breakpoints);
    RUN_TEST(test_aqi_off_the_top_and_bad_input);
    RUN_TEST(test_aqi_is_the_worst_sub_index_not_the_average);
    RUN_TEST(test_aqi_band_cuts_and_wording);
    RUN_TEST(test_aqi_and_iaq_disagree_at_the_same_number);

    printf("\n=== NowCast ===\n");
    RUN_TEST(test_nowcast_steady_air_is_the_plain_mean);
    RUN_TEST(test_nowcast_leans_on_the_recent_hours_when_air_is_moving);
    RUN_TEST(test_nowcast_refuses_without_two_of_the_three_recent_hours);
    RUN_TEST(test_nowcast_ages_out_and_ignores_bad_samples);
    RUN_TEST(test_nowcast_averages_samples_inside_one_hour);
    RUN_TEST(test_nowcast_set_keeps_reporting_nodes_apart);
    RUN_TEST(test_nowcast_set_turns_a_two_minute_cadence_into_hourly_means);
    RUN_TEST(test_nowcast_set_evicts_the_node_heard_from_least_recently);
    RUN_TEST(test_nowcast_set_does_not_hand_a_new_node_the_evicted_history);

    exit(UNITY_END());
}

void loop() {}
