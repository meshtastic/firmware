// IdleScreenSelection in graphics/IdleScreenSelection.h binds a carousel index to a session-local frame.
// A rebuild must not silently retarget that choice when an earlier frame appears or disappears.
// Also guard optional index zero, same-index reselection, disappearance/reappearance, and frames
// sharing a draw callback (modules and favorite nodes). Persistence intentionally remains numeric:
// a fresh session resolves the saved index against its new list.
#include "configuration.h"

#include "TestUtil.h"
#include "graphics/IdleScreenSelection.h"
#include "mesh/generated/meshtastic/config.pb.h"
#include <cstdlib>
#include <pb_decode.h>
#include <pb_encode.h>
#include <unity.h>
#include <vector>

struct Frame {
    int callback;
    int module = 0;
    int node = 0;
    bool operator==(const Frame &) const = default;
};

static void update(graphics::IdleScreenSelection<Frame> &selection, std::optional<uint32_t> index,
                   const std::vector<Frame> &frames)
{
    selection.update(index, frames.size(), [&frames](size_t i) { return frames[i]; });
}

void setUp() {}
void tearDown() {}

void test_unset_turns_off_but_zero_selects_first_frame()
{
    graphics::IdleScreenSelection<Frame> selection;
    update(selection, std::nullopt, {{1}, {2}});
    TEST_ASSERT_EQUAL_INT(-1, selection.getPosition());
    update(selection, 0, {{1}, {2}});
    TEST_ASSERT_EQUAL_INT(0, selection.getPosition());
    update(selection, std::nullopt, {{1}, {2}});
    TEST_ASSERT_EQUAL_INT(-1, selection.getPosition());
}

void test_insert_and_remove_before_target_follow_same_frame()
{
    graphics::IdleScreenSelection<Frame> selection;
    update(selection, 1, {{1}, {2}});
    update(selection, 1, {{3}, {1}, {2}});
    TEST_ASSERT_EQUAL_INT(2, selection.getPosition());
    update(selection, 1, {{2}});
    TEST_ASSERT_EQUAL_INT(0, selection.getPosition());
}

void test_missing_target_does_not_select_replacement_at_same_index()
{
    graphics::IdleScreenSelection<Frame> selection;
    update(selection, 1, {{1}, {2}});
    update(selection, 1, {{1}, {3}});
    TEST_ASSERT_EQUAL_INT(-1, selection.getPosition());
    update(selection, 1, {{2}, {1}, {3}});
    TEST_ASSERT_EQUAL_INT(0, selection.getPosition());
}

void test_module_owner_distinguishes_shared_draw_callback()
{
    graphics::IdleScreenSelection<Frame> selection;
    update(selection, 1, {{1, 10}, {1, 20}});
    update(selection, 1, {{1, 20}, {1, 10}});
    TEST_ASSERT_EQUAL_INT(0, selection.getPosition());
}

void test_favorite_node_distinguishes_shared_draw_callback()
{
    graphics::IdleScreenSelection<Frame> selection;
    update(selection, 0, {{1, 0, 10}, {1, 0, 20}});
    update(selection, 0, {{1, 0, 20}, {1, 0, 10}});
    TEST_ASSERT_EQUAL_INT(1, selection.getPosition());
}

void test_configuration_change_resolves_new_numeric_choice()
{
    graphics::IdleScreenSelection<Frame> selection;
    update(selection, 1, {{1}, {2}});
    update(selection, 0, {{3}, {1}, {2}});
    TEST_ASSERT_EQUAL_INT(0, selection.getPosition());
}

void test_explicit_reselection_can_rebind_same_saved_number()
{
    graphics::IdleScreenSelection<Frame> selection;
    update(selection, 1, {{1}, {2}});
    update(selection, 1, {{3}, {1}, {2}});
    selection.reset();
    update(selection, 1, {{3}, {1}, {2}});
    TEST_ASSERT_EQUAL_INT(1, selection.getPosition());
}

void test_new_session_uses_saved_number_not_previous_identity()
{
    graphics::IdleScreenSelection<Frame> beforeReboot;
    update(beforeReboot, 1, {{1}, {2}});
    update(beforeReboot, 1, {{3}, {1}, {2}});
    graphics::IdleScreenSelection<Frame> afterReboot;
    update(afterReboot, 1, {{3}, {1}, {2}});
    TEST_ASSERT_EQUAL_INT(2, beforeReboot.getPosition());
    TEST_ASSERT_EQUAL_INT(1, afterReboot.getPosition());
}

void test_invalid_large_index_and_empty_frames_are_safe()
{
    graphics::IdleScreenSelection<Frame> selection;
    update(selection, UINT32_MAX, {{1}});
    TEST_ASSERT_EQUAL_INT(-1, selection.getPosition());
    update(selection, 0, {});
    TEST_ASSERT_EQUAL_INT(-1, selection.getPosition());
}

void test_nanopb_distinguishes_unset_from_carousel_zero()
{
    meshtastic_Config_DisplayConfig config = meshtastic_Config_DisplayConfig_init_zero;
    uint8_t bytes[meshtastic_Config_DisplayConfig_size];
    auto output = pb_ostream_from_buffer(bytes, sizeof(bytes));
    TEST_ASSERT_TRUE(pb_encode(&output, meshtastic_Config_DisplayConfig_fields, &config));
    TEST_ASSERT_EQUAL_UINT(0, output.bytes_written);

    config.has_idle_screen = true;
    config.idle_screen = 0;
    output = pb_ostream_from_buffer(bytes, sizeof(bytes));
    TEST_ASSERT_TRUE(pb_encode(&output, meshtastic_Config_DisplayConfig_fields, &config));
    TEST_ASSERT_EQUAL_UINT(3, output.bytes_written);

    meshtastic_Config_DisplayConfig restored = meshtastic_Config_DisplayConfig_init_zero;
    auto input = pb_istream_from_buffer(bytes, output.bytes_written);
    TEST_ASSERT_TRUE(pb_decode(&input, meshtastic_Config_DisplayConfig_fields, &restored));
    TEST_ASSERT_TRUE(restored.has_idle_screen);
    TEST_ASSERT_EQUAL_UINT32(0, restored.idle_screen);

    input = pb_istream_from_buffer(bytes, 0);
    TEST_ASSERT_TRUE(pb_decode(&input, meshtastic_Config_DisplayConfig_fields, &restored));
    TEST_ASSERT_FALSE(restored.has_idle_screen);
}

void test_nanopb_roundtrip_preserves_full_uint32_index()
{
    meshtastic_Config_DisplayConfig config = meshtastic_Config_DisplayConfig_init_zero;
    config.has_idle_screen = true;
    config.idle_screen = UINT32_MAX;
    uint8_t bytes[meshtastic_Config_DisplayConfig_size];
    auto output = pb_ostream_from_buffer(bytes, sizeof(bytes));
    TEST_ASSERT_TRUE(pb_encode(&output, meshtastic_Config_DisplayConfig_fields, &config));
    meshtastic_Config_DisplayConfig restored = meshtastic_Config_DisplayConfig_init_zero;
    auto input = pb_istream_from_buffer(bytes, output.bytes_written);
    TEST_ASSERT_TRUE(pb_decode(&input, meshtastic_Config_DisplayConfig_fields, &restored));
    TEST_ASSERT_TRUE(restored.has_idle_screen);
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, restored.idle_screen);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_unset_turns_off_but_zero_selects_first_frame);
    RUN_TEST(test_insert_and_remove_before_target_follow_same_frame);
    RUN_TEST(test_missing_target_does_not_select_replacement_at_same_index);
    RUN_TEST(test_module_owner_distinguishes_shared_draw_callback);
    RUN_TEST(test_favorite_node_distinguishes_shared_draw_callback);
    RUN_TEST(test_configuration_change_resolves_new_numeric_choice);
    RUN_TEST(test_explicit_reselection_can_rebind_same_saved_number);
    RUN_TEST(test_new_session_uses_saved_number_not_previous_identity);
    RUN_TEST(test_invalid_large_index_and_empty_frames_are_safe);
    RUN_TEST(test_nanopb_distinguishes_unset_from_carousel_zero);
    RUN_TEST(test_nanopb_roundtrip_preserves_full_uint32_index);
    exit(UNITY_END());
}

void loop() {}
