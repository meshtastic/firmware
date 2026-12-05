// Tests sanitizeUtf8() and clampLongName() in src/meshUtils.cpp, plus WaypointUtils::utf8FromCodepoint().
// sanitizeUtf8 must preserve valid UTF-8 and replace genuinely invalid input with '?', while clampLongName
// must enforce the 24-byte long-name cap without splitting a multi-byte character at the cap.
// Regression guarded: a clamped emoji or accented character degrading into trailing '?' bytes.
//
// Deliberately does NOT include TestUtil.h. This suite is pure-function - no NodeDB, no router, no
// sockets, no PKC - so the harness-wide guards there (no listening sockets, force_simradio clear)
// would assert conditions it cannot reach, and initializeTestEnvironment()'s RTC and OSThread setup
// would add portduino globals it otherwise never touches. Suite-level state cleanliness is still
// checked from outside by bin/pio-test-isolate.sh, which wraps every suite regardless.
#include "WaypointUtils.h"
#include "meshUtils.h"
#include <cstring>
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

// --- Valid UTF-8 should pass through unchanged ---

void test_ascii_unchanged()
{
    char buf[32] = "Hello World";
    TEST_ASSERT_FALSE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("Hello World", buf);
}

void test_valid_2byte_unchanged()
{
    // "café" - é is C3 A9
    char buf[16] = "caf\xC3\xA9";
    TEST_ASSERT_FALSE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("caf\xC3\xA9", buf);
}

void test_valid_3byte_unchanged()
{
    // "€" is E2 82 AC
    char buf[16] = "\xE2\x82\xAC";
    TEST_ASSERT_FALSE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("\xE2\x82\xAC", buf);
}

void test_valid_4byte_emoji_unchanged()
{
    // 🌙 is F0 9F 8C 99
    char buf[16] = "\xF0\x9F\x8C\x99";
    TEST_ASSERT_FALSE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("\xF0\x9F\x8C\x99", buf);
}

void test_valid_mixed_unchanged()
{
    // "Hi 🌙!" - mix of ASCII and 4-byte
    char buf[16] = "Hi \xF0\x9F\x8C\x99!";
    TEST_ASSERT_FALSE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("Hi \xF0\x9F\x8C\x99!", buf);
}

void test_empty_string()
{
    char buf[8] = "";
    TEST_ASSERT_FALSE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("", buf);
}

// --- Invalid sequences observed in the wild ---

void test_truncated_4byte_at_end()
{
    // Name with valid emoji 🌙 followed by a truncated 4-byte sequence + ASCII
    char buf[32] = "Lunar Tower \xF0\x9F\x8C\x99\xF0\x9F\x97"
                   "4";
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
    // The 🌙 should be preserved; F0 9F 97 is an incomplete 4-byte sequence,
    // '4' (0x34) is not a valid continuation byte
    TEST_ASSERT_EQUAL_STRING("Lunar Tower \xF0\x9F\x8C\x99???4", buf);
}

void test_lone_lead_bytes_without_continuations()
{
    // Mixed ASCII with stray multibyte lead bytes (E1, F3) lacking proper continuations
    char buf[32] = "Mesht\xE1\xF3tic 37e2";
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
    // E1 expects 2 continuation bytes, but F3 is not a continuation → E1 replaced
    // F3 expects 3 continuation bytes, 't','i','c' are not continuations → F3 replaced
    TEST_ASSERT_EQUAL_STRING("Mesht??tic 37e2", buf);
}

// --- Edge cases ---

void test_bare_continuation_byte()
{
    // 0x80 alone is invalid (continuation byte with no lead)
    char buf[8] = "\x80";
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("?", buf);
}

void test_overlong_2byte()
{
    // C0 AF is an overlong encoding of U+002F '/'
    char buf[8] = "\xC0\xAF";
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
    // C0 is a 2-byte lead, AF is valid continuation, but codepoint 0x2F < 0x80 → overlong
    // C0 replaced, AF (now bare continuation) also replaced
    TEST_ASSERT_EQUAL_STRING("??", buf);
}

void test_surrogate_half()
{
    // ED A0 80 encodes U+D800 (surrogate half - invalid in UTF-8)
    char buf[8] = "\xED\xA0\x80";
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("???", buf);
}

void test_5byte_sequence_rejected()
{
    // F8 80 80 80 80 - 5-byte sequence, not valid UTF-8
    char buf[8] = "\xF8\x80\x80\x80\x80";
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
    // F8 is invalid lead (>= 0xF8), each 0x80 is bare continuation
    TEST_ASSERT_EQUAL_STRING("?????", buf);
}

void test_truncated_3byte_at_buffer_end()
{
    // Buffer is exactly 4 bytes: E2 82 then forced null at [3]
    char buf[4];
    buf[0] = '\xE2';
    buf[1] = '\x82';
    buf[2] = '\0'; // String ends before the 3-byte sequence completes
    buf[3] = '\0';
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("??", buf);
}

void test_null_termination_enforced()
{
    // Fill buffer completely with no null terminator
    char buf[5];
    memset(buf, 'A', sizeof(buf));
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
    // Should be null-terminated and content preserved (all ASCII)
    TEST_ASSERT_EQUAL_STRING("AAAA", buf);
}

void test_null_buffer()
{
    TEST_ASSERT_FALSE(sanitizeUtf8(nullptr, 10));
}

void test_zero_size()
{
    char buf[4] = "Hi";
    TEST_ASSERT_FALSE(sanitizeUtf8(buf, 0));
    // Buffer should be untouched
    TEST_ASSERT_EQUAL_STRING("Hi", buf);
}

void test_valid_max_codepoint()
{
    // U+10FFFF = F4 8F BF BF (maximum valid Unicode codepoint)
    char buf[8] = "\xF4\x8F\xBF\xBF";
    TEST_ASSERT_FALSE(sanitizeUtf8(buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("\xF4\x8F\xBF\xBF", buf);
}

void test_above_max_codepoint()
{
    // U+110000 = F4 90 80 80 (just above maximum valid Unicode)
    char buf[8] = "\xF4\x90\x80\x80";
    TEST_ASSERT_TRUE(sanitizeUtf8(buf, sizeof(buf)));
}

void test_waypoint_codepoint_encoding()
{
    TEST_ASSERT_EQUAL_STRING("A", WaypointUtils::utf8FromCodepoint('A').c_str());
    TEST_ASSERT_EQUAL_STRING("\xF0\x9F\x93\x8D", WaypointUtils::utf8FromCodepoint(0x1F4CD).c_str());
}

void test_waypoint_codepoint_rejects_invalid_scalars()
{
    TEST_ASSERT_TRUE(WaypointUtils::utf8FromCodepoint(0).empty());
    TEST_ASSERT_TRUE(WaypointUtils::utf8FromCodepoint(0xD800).empty());
    TEST_ASSERT_TRUE(WaypointUtils::utf8FromCodepoint(0x110000).empty());
}

// --- clampLongName: local 24-byte cap over wider wire buffers ---

void test_clamp_long_name_short_unchanged()
{
    char buf[40] = "Kevin Hester";
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("Kevin Hester", buf);
}

void test_clamp_long_name_exact_cap_unchanged()
{
    char buf[40] = "abcdefghijklmnopqrstuvwx"; // exactly 24 bytes
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("abcdefghijklmnopqrstuvwx", buf);
}

void test_clamp_long_name_truncates_39_bytes()
{
    char buf[40];
    memset(buf, 'a', 39);
    buf[39] = '\0';
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(MAX_LONG_NAME_BYTES, (int)strlen(buf));
    TEST_ASSERT_EQUAL_STRING("aaaaaaaaaaaaaaaaaaaaaaaa", buf);
}

void test_clamp_long_name_drops_partial_4byte_emoji_at_cut()
{
    // 22 ASCII then a 4-byte emoji straddling the 24-byte boundary
    char buf[40];
    memset(buf, 'a', 22);
    buf[22] = '\xF0';
    buf[23] = '\x9F';
    buf[24] = '\x8C';
    buf[25] = '\x99';
    buf[26] = '\0';
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(22, (int)strlen(buf));
    TEST_ASSERT_EQUAL_STRING("aaaaaaaaaaaaaaaaaaaaaa", buf);
}

void test_clamp_long_name_drops_partial_2byte_character_at_cut()
{
    // 23 ASCII then C3 A9 (é) straddling the 24-byte boundary
    char buf[40];
    memset(buf, 'a', 23);
    buf[23] = '\xC3';
    buf[24] = '\xA9';
    buf[25] = '\0';
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(23, (int)strlen(buf));
    TEST_ASSERT_EQUAL_STRING("aaaaaaaaaaaaaaaaaaaaaaa", buf);
}

void test_clamp_long_name_keeps_complete_character_before_stray_continuation()
{
    // 22 ASCII then a complete 2-byte é ending exactly at the cap, followed by a stray continuation byte
    char buf[40];
    memset(buf, 'a', 22);
    buf[22] = '\xC3';
    buf[23] = '\xA9';
    buf[24] = '\x80';
    buf[25] = '\0';
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(24, (int)strlen(buf));
    TEST_ASSERT_EQUAL_STRING("aaaaaaaaaaaaaaaaaaaaaa\xC3\xA9", buf);
}

void test_clamp_long_name_keeps_invalid_3byte_prefix_for_sanitizer()
{
    // 23 ASCII then E2 82 41: 41 is not a continuation byte, so E2 must remain for sanitization
    char buf[40];
    memset(buf, 'a', 23);
    buf[23] = '\xE2';
    buf[24] = '\x82';
    buf[25] = 'A';
    buf[26] = '\0';
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(24, (int)strlen(buf));
    TEST_ASSERT_EQUAL_STRING("aaaaaaaaaaaaaaaaaaaaaaa?", buf);
}

void test_clamp_long_name_keeps_surrogate_prefix_for_sanitizer()
{
    // ED A0 begins a surrogate half, already invalid even though every byte is a UTF-8 continuation shape
    char buf[40];
    memset(buf, 'a', 23);
    buf[23] = '\xED';
    buf[24] = '\xA0';
    buf[25] = '\x80';
    buf[26] = '\0';
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(24, (int)strlen(buf));
    TEST_ASSERT_EQUAL_STRING("aaaaaaaaaaaaaaaaaaaaaaa?", buf);
}

void test_clamp_long_name_drops_valid_ed_prefix_crossing_cap()
{
    // ED 9F BF is valid (U+D7FF) and crosses the cap, so the whole partial character is dropped
    char buf[40];
    memset(buf, 'a', 23);
    buf[23] = '\xED';
    buf[24] = '\x9F';
    buf[25] = '\xBF';
    buf[26] = '\0';
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(23, (int)strlen(buf));
    TEST_ASSERT_EQUAL_STRING("aaaaaaaaaaaaaaaaaaaaaaa", buf);
}

void test_clamp_long_name_marks_incomplete_sequence_at_end()
{
    // ED 9F with no final continuation byte was already invalid before the clamp, so it is sanitized, not dropped
    char buf[40];
    memset(buf, 'a', 23);
    buf[23] = '\xED';
    buf[24] = '\x9F';
    buf[25] = '\0';
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_INT(24, (int)strlen(buf));
    TEST_ASSERT_EQUAL_STRING("aaaaaaaaaaaaaaaaaaaaaaa?", buf);
}

void test_clamp_long_name_still_sanitizes_invalid_input()
{
    char buf[40] = "Radio \x80 Tower";
    clampLongName(buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("Radio ? Tower", buf);
}

// --- Character boundaries for editing (utf8PrevBoundary, utf8NextBoundary) ---

// "a中b😀": a (1 byte), 中 (3), b (1), 😀 (4): boundaries 0 1 4 5 9
static const char kMixed[] = "a\xE4\xB8\xAD"
                             "b\xF0\x9F\x98\x80";
static const size_t kMixedLen = sizeof(kMixed) - 1;

void test_utf8_prev_boundary()
{
    TEST_ASSERT_EQUAL(5, utf8PrevBoundary(kMixed, kMixedLen, 9)); // before the emoji
    TEST_ASSERT_EQUAL(4, utf8PrevBoundary(kMixed, kMixedLen, 5));
    TEST_ASSERT_EQUAL(1, utf8PrevBoundary(kMixed, kMixedLen, 4)); // a whole 中, not one byte of it
    TEST_ASSERT_EQUAL(0, utf8PrevBoundary(kMixed, kMixedLen, 1));
    TEST_ASSERT_EQUAL(0, utf8PrevBoundary(kMixed, kMixedLen, 0));
    TEST_ASSERT_EQUAL(5, utf8PrevBoundary(kMixed, kMixedLen, 100)); // past the end: from the end
}

void test_utf8_next_boundary()
{
    TEST_ASSERT_EQUAL(1, utf8NextBoundary(kMixed, kMixedLen, 0));
    TEST_ASSERT_EQUAL(4, utf8NextBoundary(kMixed, kMixedLen, 1));
    TEST_ASSERT_EQUAL(5, utf8NextBoundary(kMixed, kMixedLen, 4));
    TEST_ASSERT_EQUAL(9, utf8NextBoundary(kMixed, kMixedLen, 5));
    TEST_ASSERT_EQUAL(9, utf8NextBoundary(kMixed, kMixedLen, 9));
}

void test_utf8_boundaries_stay_in_range_on_invalid_text()
{
    // Continuation bytes only: every position stays within [0, len]
    const char junk[] = "\x80\x80\x80";
    TEST_ASSERT_EQUAL(0, utf8PrevBoundary(junk, 3, 3));
    TEST_ASSERT_EQUAL(3, utf8NextBoundary(junk, 3, 0));
}

void setup()
{
    UNITY_BEGIN();

    // Valid UTF-8 passthrough
    RUN_TEST(test_ascii_unchanged);
    RUN_TEST(test_valid_2byte_unchanged);
    RUN_TEST(test_valid_3byte_unchanged);
    RUN_TEST(test_valid_4byte_emoji_unchanged);
    RUN_TEST(test_valid_mixed_unchanged);
    RUN_TEST(test_empty_string);

    // Invalid sequences observed in the wild
    RUN_TEST(test_truncated_4byte_at_end);
    RUN_TEST(test_lone_lead_bytes_without_continuations);

    // Edge cases
    RUN_TEST(test_bare_continuation_byte);
    RUN_TEST(test_overlong_2byte);
    RUN_TEST(test_surrogate_half);
    RUN_TEST(test_5byte_sequence_rejected);
    RUN_TEST(test_truncated_3byte_at_buffer_end);
    RUN_TEST(test_null_termination_enforced);
    RUN_TEST(test_null_buffer);
    RUN_TEST(test_zero_size);
    RUN_TEST(test_valid_max_codepoint);
    RUN_TEST(test_above_max_codepoint);
    RUN_TEST(test_waypoint_codepoint_encoding);
    RUN_TEST(test_waypoint_codepoint_rejects_invalid_scalars);

    // clampLongName
    RUN_TEST(test_clamp_long_name_short_unchanged);
    RUN_TEST(test_clamp_long_name_exact_cap_unchanged);
    RUN_TEST(test_clamp_long_name_truncates_39_bytes);
    RUN_TEST(test_clamp_long_name_drops_partial_4byte_emoji_at_cut);
    RUN_TEST(test_clamp_long_name_drops_partial_2byte_character_at_cut);
    RUN_TEST(test_clamp_long_name_keeps_complete_character_before_stray_continuation);
    RUN_TEST(test_clamp_long_name_keeps_invalid_3byte_prefix_for_sanitizer);
    RUN_TEST(test_clamp_long_name_keeps_surrogate_prefix_for_sanitizer);
    RUN_TEST(test_clamp_long_name_drops_valid_ed_prefix_crossing_cap);
    RUN_TEST(test_clamp_long_name_marks_incomplete_sequence_at_end);
    RUN_TEST(test_clamp_long_name_still_sanitizes_invalid_input);

    // Character boundaries for editing
    RUN_TEST(test_utf8_prev_boundary);
    RUN_TEST(test_utf8_next_boundary);
    RUN_TEST(test_utf8_boundaries_stay_in_range_on_invalid_text);

    exit(UNITY_END());
}

void loop() {}
