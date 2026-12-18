// The 나랏글 Korean input (graphics/fontpack/hangul.c): key sequences and the text they give, checked against what a
// Samsung phone types. Keys as on the phone's keypad: 1 ㄱ, 2 ㄴ, 3 ㅏㅓ, 4 ㄹ, 5 ㅁ, 6 ㅗㅜ, 7 ㅅ, 8 ㅇ, 9 ㅣ, * 획추가, 0 ㅡ,
// # 쌍자음; a space finishes the syllable and types a space, < is backspace (inside the syllable being composed, or the
// last character typed). The same cases as MeshtasticFontPacks' tests/test_hangul.c

#include "TestUtil.h"
#include "configuration.h"
#include "graphics/fontpack/hangul.h"
#include <cstring>
#include <string>
#include <unity.h>

static void putUtf8(std::string &s, uint32_t cp)
{
    if (cp < 0x80) {
        s += (char)cp;
    } else if (cp < 0x800) {
        s += (char)(0xC0 | (cp >> 6));
        s += (char)(0x80 | (cp & 0x3F));
    } else {
        s += (char)(0xE0 | (cp >> 12));
        s += (char)(0x80 | ((cp >> 6) & 0x3F));
        s += (char)(0x80 | (cp & 0x3F));
    }
}

static std::string type(const char *keys)
{
    static const char keypad[] = "123456789*0#";
    uint32_t cps[256];
    int n = 0;
    hg_state s;
    hg_init(&s);
    for (const char *k = keys; *k; k++) {
        if (*k == ' ') {
            n += hg_flush(&s, cps + n);
            cps[n++] = ' ';
        } else if (*k == '<') {
            const hg_backspace_result r = hg_backspace(&s);
            if ((r == HG_BACKSPACE_NONE || r == HG_BACKSPACE_REJOINED) && n > 0)
                n--; // the last character typed, or the syllable now composed again
        } else {
            const char *at = strchr(keypad, *k);
            n += hg_press(&s, (hg_key)(at - keypad), cps + n);
        }
    }
    n += hg_flush(&s, cps + n);
    std::string text;
    for (int i = 0; i < n; i++)
        putUtf8(text, cps[i]);
    return text;
}

struct Case {
    const char *keys;
    const char *text;
};

static void check(const Case *cases, size_t count)
{
    for (size_t i = 0; i < count; i++)
        TEST_ASSERT_EQUAL_STRING_MESSAGE(cases[i].text, type(cases[i].keys).c_str(), cases[i].keys);
}

void setUp(void) {}
void tearDown(void) {}

// What the phone does (Samsung 나랏글)
void test_phone(void)
{
    static const Case cases[] = {
        {"2***", "ㄴ"}, {"8**", "ㅇ"}, {"1##", "ㄱ"}, {"863", "와"}, {"8633", "와"}, {"86633", "워"}, {"13 3", "가 ㅏ"},
    };
    check(cases, sizeof(cases) / sizeof(cases[0]));
}

// Letters on their own
void test_letters(void)
{
    static const Case cases[] = {
        {"12", "ㄱㄴ"}, {"31", "ㅏㄱ"}, {"1*", "ㅋ"},  {"2*", "ㄷ"}, {"2**", "ㅌ"}, {"5*", "ㅂ"},  {"5**", "ㅍ"},
        {"5***", "ㅁ"}, {"7*", "ㅈ"},   {"7**", "ㅊ"}, {"7#", "ㅆ"}, {"7*#", "ㅉ"}, {"2*#", "ㄸ"}, {"5*#", "ㅃ"},
    };
    check(cases, sizeof(cases) / sizeof(cases[0]));
}

// Vowels
void test_vowels(void)
{
    static const Case cases[] = {
        {"83", "아"},    {"833", "어"},  {"8333", "아"}, {"83*", "야"}, {"833*", "여"}, {"86", "오"},    {"866", "우"},
        {"86*", "요"},   {"866*", "유"}, {"80", "으"},   {"89", "이"},  {"839", "애"},  {"8339", "에"},  {"83*9", "얘"},
        {"833*9", "예"}, {"869", "외"},  {"8669", "위"}, {"809", "의"}, {"8639", "왜"}, {"86639", "웨"}, {"8663", "워"},
    };
    check(cases, sizeof(cases) / sizeof(cases[0]));
}

// Words
void test_words(void)
{
    static const Case cases[] = {
        {"8*32104", "한글"},
        {"8*32104 1#665", "한글 꿈"},
        {"832 7*83", "안 ㅈ아"},
        {"8327*83", "앉아"},
        {"8335*7833", "없어"},
        {"89412*3", "읽다"},
        {"163927**328*83", "괜찮아"},
        {"2*3 41", "다 ㄹㄱ"},
        {"2*341", "닭"},
        {"5663", "뭐"},
        {"80973", "의사"},
        {"7#38", "쌍"},
        {"837#3", "아싸"},
        {"2***3", "나"},
        {"13202*3", "가느다"},
        {"8*3*1#", "햒"},
        {"8*3*1##", "햑"},
        {"17*9", "ㄱ지"},
    };
    check(cases, sizeof(cases) / sizeof(cases[0]));
}

// A final that isn't one: shown after the syllable, then the next syllable's
void test_finals(void)
{
    static const Case cases[] = {
        {"132*#", "가ㄸ"}, {"132*#3", "가따"}, {"132*##", "갇"},    {"132*#1", "가ㄸㄱ"}, {"1327", "간ㅅ"},
        {"1327*", "갅"},   {"1327**", "간ㅊ"}, {"1327**3", "간차"}, {"13271", "간ㅅㄱ"},
    };
    check(cases, sizeof(cases) / sizeof(cases[0]));
}

// Backspace
void test_backspace(void)
{
    static const Case cases[] = {
        {"163<", "고"}, {"1639<", "과"}, {"131<", "가"},       {"1327*<", "간"},      {"13<", "ㄱ"},        {"13<<", ""},
        {"13 <", "가"}, {"13 <<", ""},   {"8*32104<", "한그"}, {"8*32104<<", "한ㄱ"}, {"8*32104<<<", "한"}, {"8*32104<<<<", ""},
    };
    check(cases, sizeof(cases) / sizeof(cases[0]));
}

// A vowel that took the finals of the syllable before, deleted: that syllable comes back, being composed
void test_backspace_rejoins(void)
{
    static const Case cases[] = {
        {"8*3210466<", "한글"},    // 한그루, back
        {"8*3210466<3", "한그라"}, // 글 is composed again: ㅏ takes its ㄹ
        {"2*3413<", "닭"},         // 달가, back: both finals
        {"2*341663<<", "닭"},      // 달궈: 구, then 닭
        {"1327**3<", "간ㅊ"},      // a final that isn't one comes back as it was
    };
    check(cases, sizeof(cases) / sizeof(cases[0]));
}

// 2벌식: keys as on a keyboard (uppercase: with Shift); a space finishes the syllable and types a space, < is backspace
static std::string type2(const char *keys)
{
    uint32_t cps[256];
    int n = 0;
    hg_state s;
    hg_init(&s);
    for (const char *k = keys; *k; k++) {
        if (*k == '<') {
            const hg_backspace_result r = hg_backspace(&s);
            if ((r == HG_BACKSPACE_NONE || r == HG_BACKSPACE_REJOINED) && n > 0)
                n--;
        } else if (const uint16_t letter = hg_dubeol_letter(*k)) {
            n += hg_type(&s, letter, cps + n);
        } else {
            n += hg_flush(&s, cps + n);
            cps[n++] = (uint8_t)*k;
        }
    }
    n += hg_flush(&s, cps + n);
    std::string text;
    for (int i = 0; i < n; i++)
        putUtf8(text, cps[i]);
    return text;
}

static void check2(const Case *cases, size_t count)
{
    for (size_t i = 0; i < count; i++)
        TEST_ASSERT_EQUAL_STRING_MESSAGE(cases[i].text, type2(cases[i].keys).c_str(), cases[i].keys);
}

// 2벌식: words, as a Korean keyboard types them
void test_dubeol_words(void)
{
    static const Case cases[] = {
        {"gksrmf", "한글"},
        {"dkssudgktpdy", "안녕하세요"},
        {"ehRoqlqnf", "도깨비불"},
        {"rkqt", "값"},
        {"rkqtdl", "값이"},
        {"rkqtl", "갑시"}, // the last final starts the next syllable
        {"ekfr", "닭"},
        {"ekfrdl", "닭이"},
        {"ekfrl", "달기"},
        {"dkswdk", "앉아"},
        {"djqtdj", "없어"},
        {"rhoscksgdk", "괜찮아"},
        {"Tkd", "쌍"},
        {"dkTk", "아싸"},
        {"dPrl", "예기"},
        {"dho", "왜"},
        {"dml", "의"},
        {"qnpfr", "뷁"},
        {"dnl", "위"},
        {"gksrmf, 1!", "한글, 1!"},
    };
    check2(cases, sizeof(cases) / sizeof(cases[0]));
}

// 2벌식: letters on their own, and consonants that can't be finals
void test_dubeol_letters(void)
{
    static const Case cases[] = {
        {"r", "ㄱ"},     {"rs", "ㄱㄴ"},   {"k", "ㅏ"},     {"kk", "ㅏㅏ"},    {"hk", "ㅘ"},   {"rr", "ㄱㄱ"},
        {"dkE", "아ㄸ"}, {"dkEk", "아따"}, {"dkQ", "아ㅃ"}, {"dkW", "아ㅉ"},   {"dkR", "앆"},  {"dkT", "았"},
        {"rkr", "각"},   {"rkrr", "각ㄱ"}, {"rkfa", "갊"},  {"rkfaz", "갊ㅋ"}, {"kr", "ㅏㄱ"},
    };
    check2(cases, sizeof(cases) / sizeof(cases[0]));
}

// 2벌식: backspace
void test_dubeol_backspace(void)
{
    static const Case cases[] = {
        {"dho<", "오"},        {"dhk<", "오"},       {"dhl<", "오"}, {"dnj<", "우"},  {"dnp<", "우"},
        {"dml<", "으"},        {"do<", "ㅇ"},        {"dO<", "ㅇ"},  {"rkqt<", "갑"}, {"rkqt<<", "가"},
        {"gksrmf<", "한그"},   {"gksrmf<<", "한ㄱ"}, {"rk <", "가"}, {"rk <<", ""},   {"ekfrl<", "닭"}, // 달기, back: both finals
        {"gksrmfrn<", "한긁"},                                                                          // 한글구 (긁 + ㅜ), back
    };
    check2(cases, sizeof(cases) / sizeof(cases[0]));
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_phone);
    RUN_TEST(test_letters);
    RUN_TEST(test_vowels);
    RUN_TEST(test_words);
    RUN_TEST(test_finals);
    RUN_TEST(test_backspace);
    RUN_TEST(test_backspace_rejoins);
    RUN_TEST(test_dubeol_words);
    RUN_TEST(test_dubeol_letters);
    RUN_TEST(test_dubeol_backspace);
    exit(UNITY_END());
}

void loop() {}
