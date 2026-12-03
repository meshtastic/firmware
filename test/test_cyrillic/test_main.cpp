// Cyrillic input tables in src/graphics/fontpack/cyrillic.c: cy_letter (the on-screen phone layout), cy_upper /
// cy_is_lower, cy_alternates (the long-press popup), cy_from_qwerty (the T-Deck Pro's ЙЦУКЕН keys) and
// cy_from_prefixed (mic + key).
//
// Why: these tables are the whole contract between a key and the letter it types. The on-screen keyboard
// (VirtualKeyboard) and the T-Deck Pro compose screen (CannedMessageModule) only look letters up here, so a slipped
// entry types the wrong letter on every device with no other symptom.
//
// Regressions guarded: a layout that drops or duplicates a letter (all 33 Russian letters plus і ї є ґ must be
// reachable, once each, on both surfaces); capitals of the 0450..045F block (ё є і ї) computed with the а..я offset,
// which lands in the wrong block; ґ (U+0491, outside 0400..045F) left lower case; a long press on the top row losing
// its digit, or the digit coming before the letters.

#include "TestUtil.h"
#include "configuration.h"
#include "graphics/fontpack/cyrillic.h"
#include <set>
#include <unity.h>

void setUp(void) {}
void tearDown(void) {}

static const uint32_t kRussian[] = {0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0451, 0x0436, 0x0437, 0x0438, 0x0439,
                                    0x043A, 0x043B, 0x043C, 0x043D, 0x043E, 0x043F, 0x0440, 0x0441, 0x0442, 0x0443, 0x0444,
                                    0x0445, 0x0446, 0x0447, 0x0448, 0x0449, 0x044A, 0x044B, 0x044C, 0x044D, 0x044E, 0x044F};
static const uint32_t kUkrainian[] = {0x0456, 0x0457, 0x0454, 0x0491}; // і ї є ґ

static void assertCoversAlphabet(const std::set<uint32_t> &typed)
{
    for (uint32_t cp : kRussian)
        TEST_ASSERT_TRUE_MESSAGE(typed.count(cp), "Russian letter missing");
    for (uint32_t cp : kUkrainian)
        TEST_ASSERT_TRUE_MESSAGE(typed.count(cp), "Ukrainian letter missing");
}

void test_layout_rows_match_phone()
{
    // The phone's rows, 11 letters wide; the third starts after ⇧ (column 0) and ends before '.' (column 10)
    TEST_ASSERT_EQUAL_HEX32(0x0439, cy_letter(0, 0));  // й
    TEST_ASSERT_EQUAL_HEX32(0x0445, cy_letter(0, 10)); // х
    TEST_ASSERT_EQUAL_HEX32(0x0444, cy_letter(1, 0));  // ф
    TEST_ASSERT_EQUAL_HEX32(0x044D, cy_letter(1, 10)); // э
    TEST_ASSERT_EQUAL_HEX32(0, cy_letter(2, 0));       // ⇧
    TEST_ASSERT_EQUAL_HEX32(0x044F, cy_letter(2, 1));  // я
    TEST_ASSERT_EQUAL_HEX32(0x044E, cy_letter(2, 9));  // ю
    TEST_ASSERT_EQUAL_HEX32(0, cy_letter(2, 10));      // .
    TEST_ASSERT_EQUAL_HEX32(0, cy_letter(3, 0));
    TEST_ASSERT_EQUAL_HEX32(0, cy_letter(0, 11));
    TEST_ASSERT_EQUAL_HEX32(0, cy_letter(-1, 0));
}

void test_layout_has_each_letter_once()
{
    std::set<uint32_t> seen;
    for (int r = 0; r < CY_ROWS; r++)
        for (int c = 0; c < CY_COLS; c++)
            if (uint32_t cp = cy_letter(r, c))
                TEST_ASSERT_TRUE_MESSAGE(seen.insert(cp).second, "letter twice in the layout");
    TEST_ASSERT_EQUAL(31, seen.size()); // 33 letters less ё and ъ, which are long presses
}

void test_onscreen_reaches_every_letter()
{
    std::set<uint32_t> typed;
    for (int r = 0; r < CY_ROWS; r++)
        for (int c = 0; c < CY_COLS; c++) {
            uint32_t letter = cy_letter(r, c);
            if (!letter)
                continue;
            typed.insert(letter);
            uint32_t alt[CY_MAX_ALTERNATES];
            int n = cy_alternates(letter, r, c, alt);
            for (int i = 0; i < n; i++)
                typed.insert(alt[i]);
        }
    assertCoversAlphabet(typed);
}

void test_alternates_letters_then_digit()
{
    uint32_t alt[CY_MAX_ALTERNATES];
    // е is on the top row (column 4): ё, є, then 5
    TEST_ASSERT_EQUAL(3, cy_alternates(0x0435, 0, 4, alt));
    TEST_ASSERT_EQUAL_HEX32(0x0451, alt[0]);
    TEST_ASSERT_EQUAL_HEX32(0x0454, alt[1]);
    TEST_ASSERT_EQUAL_HEX32('5', alt[2]);
    // и is on row 2: і, ї, no digit
    TEST_ASSERT_EQUAL(2, cy_alternates(0x0438, 2, 5, alt));
    TEST_ASSERT_EQUAL_HEX32(0x0456, alt[0]);
    TEST_ASSERT_EQUAL_HEX32(0x0457, alt[1]);
    // ь: ъ alone (typed directly, no popup)
    TEST_ASSERT_EQUAL(1, cy_alternates(0x044C, 2, 7, alt));
    TEST_ASSERT_EQUAL_HEX32(0x044A, alt[0]);
    // г (top row, column 6): ґ, 7
    TEST_ASSERT_EQUAL(2, cy_alternates(0x0433, 0, 6, alt));
    TEST_ASSERT_EQUAL_HEX32(0x0491, alt[0]);
    TEST_ASSERT_EQUAL_HEX32('7', alt[1]);
    // з, the top row's last key: 0
    TEST_ASSERT_EQUAL(1, cy_alternates(0x0437, 0, 9, alt));
    TEST_ASSERT_EQUAL_HEX32('0', alt[0]);
    // х, the top row's 11th key: no digit there
    TEST_ASSERT_EQUAL(0, cy_alternates(0x0445, 0, 10, alt));
    // ф: nothing (the press types ф)
    TEST_ASSERT_EQUAL(0, cy_alternates(0x0444, 1, 0, alt));
}

void test_upper_case()
{
    TEST_ASSERT_EQUAL_HEX32(0x0410, cy_upper(0x0430)); // а → А
    TEST_ASSERT_EQUAL_HEX32(0x042F, cy_upper(0x044F)); // я → Я
    TEST_ASSERT_EQUAL_HEX32(0x0401, cy_upper(0x0451)); // ё → Ё (the 0450 block)
    TEST_ASSERT_EQUAL_HEX32(0x0404, cy_upper(0x0454)); // є → Є
    TEST_ASSERT_EQUAL_HEX32(0x0406, cy_upper(0x0456)); // і → І
    TEST_ASSERT_EQUAL_HEX32(0x0407, cy_upper(0x0457)); // ї → Ї
    TEST_ASSERT_EQUAL_HEX32(0x0490, cy_upper(0x0491)); // ґ → Ґ
    TEST_ASSERT_EQUAL_HEX32(0x0410, cy_upper(0x0410)); // capitals unchanged
    TEST_ASSERT_EQUAL_HEX32('5', cy_upper('5'));
    TEST_ASSERT_TRUE(cy_is_lower(0x0491));
    TEST_ASSERT_FALSE(cy_is_lower(0x0410));
    TEST_ASSERT_FALSE(cy_is_lower('a'));
}

void test_qwerty_is_jcuken()
{
    TEST_ASSERT_EQUAL_HEX32(0x0439, cy_from_qwerty('q')); // й
    TEST_ASSERT_EQUAL_HEX32(0x0435, cy_from_qwerty('t')); // е
    TEST_ASSERT_EQUAL_HEX32(0x0444, cy_from_qwerty('a')); // ф
    TEST_ASSERT_EQUAL_HEX32(0x0434, cy_from_qwerty('l')); // д
    TEST_ASSERT_EQUAL_HEX32(0x044F, cy_from_qwerty('z')); // я
    TEST_ASSERT_EQUAL_HEX32(0x044C, cy_from_qwerty('m')); // ь
    TEST_ASSERT_EQUAL_HEX32(0x0419, cy_from_qwerty('Q')); // Й
    TEST_ASSERT_EQUAL_HEX32(0, cy_from_qwerty('1'));
    TEST_ASSERT_EQUAL_HEX32(0, cy_from_qwerty(' '));
}

void test_qwerty_rows_match_onscreen()
{
    // The physical keys and the on-screen keys agree where both have a letter: q..p, a..l, z..m (the on-screen
    // third row starts one column in, after ⇧, as the physical one does after Shift)
    const char *rows[] = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
    for (int r = 0; r < 3; r++)
        for (int c = 0; rows[r][c]; c++)
            TEST_ASSERT_EQUAL_HEX32(cy_letter(r, r == 2 ? c + 1 : c), cy_from_qwerty(rows[r][c]));
}

void test_prefixed_letters()
{
    TEST_ASSERT_EQUAL_HEX32(0x0445, cy_from_prefixed('h')); // х
    TEST_ASSERT_EQUAL_HEX32(0x0491, cy_from_prefixed('g')); // ґ
    TEST_ASSERT_EQUAL_HEX32(0x0401, cy_from_prefixed('O')); // Ё
    TEST_ASSERT_EQUAL_HEX32(0, cy_from_prefixed('q'));
    TEST_ASSERT_EQUAL_HEX32(0, cy_from_prefixed('1'));
}

void test_physical_reaches_every_letter()
{
    // Plain keys and mic + key together, each letter once: a prefixed letter that a plain key already types
    // would be a wasted slot (and a sign the table slipped)
    std::set<uint32_t> typed;
    for (char c = 'a'; c <= 'z'; c++)
        TEST_ASSERT_TRUE(typed.insert(cy_from_qwerty(c)).second);
    for (char c = 'a'; c <= 'z'; c++)
        if (uint32_t p = cy_from_prefixed(c))
            TEST_ASSERT_TRUE_MESSAGE(typed.insert(p).second, "prefixed letter duplicates a plain key");
    assertCoversAlphabet(typed);
}

void test_prefix_hint_lists_every_prefixed_key()
{
    // The hint is what the user reads after mic; each entry must be the letter the key really types
    const char *hint = cy_prefix_hint();
    int entries = 0;
    for (const char *p = hint; *p;) {
        char key = *p++;
        uint32_t cp = (uint32_t)(p[0] & 0x1F) << 6 | (uint32_t)(p[1] & 0x3F); // 2-byte UTF-8
        p += 2;
        TEST_ASSERT_EQUAL_HEX32(cy_from_prefixed(key), cp);
        entries++;
        if (*p == ' ')
            p++;
    }
    int prefixed = 0;
    for (char c = 'a'; c <= 'z'; c++)
        prefixed += cy_from_prefixed(c) != 0;
    TEST_ASSERT_EQUAL(prefixed, entries);
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_layout_rows_match_phone);
    RUN_TEST(test_layout_has_each_letter_once);
    RUN_TEST(test_onscreen_reaches_every_letter);
    RUN_TEST(test_alternates_letters_then_digit);
    RUN_TEST(test_upper_case);
    RUN_TEST(test_qwerty_is_jcuken);
    RUN_TEST(test_qwerty_rows_match_onscreen);
    RUN_TEST(test_prefixed_letters);
    RUN_TEST(test_physical_reaches_every_letter);
    RUN_TEST(test_prefix_hint_lists_every_prefixed_key);
    exit(UNITY_END());
}

void loop() {}
