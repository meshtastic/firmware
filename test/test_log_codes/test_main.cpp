/**
 * Log codes: src/LogCode.h and the MESHTASTIC_LOG_CODE_* choice in src/DebugConfiguration.h.
 *
 * A coded level passes the logger "~xxxxxx" plus the message's printf specifiers instead of its text, and
 * bin/log_codes.py turns that back into the text from the same hash. So the codes are a format shared with
 * every released list: the hash input, the alphabet and the specifier layout must not drift, and the expected
 * strings below were worked out by bin/log_codes.py, not by the header. Each level has its own flag, a
 * default build must pass the text through untouched, and DEBUG_MUTE must still win.
 *
 * The regressions guarded: a flag coding a level it does not name, or a default turned on; arguments
 * evaluated twice (the macro names them twice, once only to check the format); a call with a run-time format
 * failing to compile or being coded; a literal plus a run-time offset coded as an empty message; a "[Tag] "
 * lost from the front of a line; and one message stored once per call site.
 *
 * The flags are read when a file includes DebugConfiguration.h, so each flag set has its own file, and
 * unflagged.cpp sets none.
 *
 * A coded message is also one line on every route: the handler sends 0x1E for a line break in a value, or a
 * received text could start a line of its own. handler.cpp logs through the firmware's handler as this build
 * compiled it, so those tests expect 0x1E with a log code flag set for the whole build, and no change without.
 *
 * The same routes end each coded message with " ~v<version>", which names the list that reads it. It must not
 * reach a text line, and a message cut to its buffer must still carry it, as " ~V<version>": a number cut short
 * looks whole. A coded message is told by the shape of its code, so text that only starts with "~" is not one.
 */
#undef MESHTASTIC_LOG_CODE_DEBUG
#undef MESHTASTIC_LOG_CODE_INFO
#undef MESHTASTIC_LOG_CODE_WARN
#undef MESHTASTIC_LOG_CODE_ERROR
#define MESHTASTIC_LOG_CODE_DEBUG 1
#define MESHTASTIC_LOG_CODE_INFO 1
#define MESHTASTIC_LOG_CODE_WARN 1
#define MESHTASTIC_LOG_CODE_ERROR 1

#include "TestUtil.h"
#include "capture.h"
#include "configuration.h"
#include <inttypes.h>
#include <string.h>
#include <unity.h>

#undef DEBUG_PORT
#define DEBUG_PORT logCapture

LogCapture logCapture;

namespace
{

// The formats one pass of levels.inc must pass on, in order: DEBUG, radio DEBUG, INFO, WARN, ERROR, CRIT, TRACE.
const char *const TEXT[] = {"debug %d", "radio %d", "info %d", "warn %d", "error %d", "crit %d", "trace %d"};
const char *const CODED[] = {"~XcL2u0 %d", "~bkUKn0 %d", "~jEYls2 %d", "~hcdOO1 %d", "~7jmoJ2 %d"};

void expectLevels(int (*run)(), bool debug, bool info, bool warn, bool error)
{
    const bool coded[] = {debug, debug, info, warn, error, false, false};
    const int lines = MESHTASTIC_TRACE_LOGGING ? 7 : 6;

    logCapture.lines.clear();
    TEST_ASSERT_EQUAL_INT(lines, run());
    TEST_ASSERT_EQUAL_size_t(lines, logCapture.lines.size());
    for (int i = 0; i < lines; i++)
        TEST_ASSERT_EQUAL_STRING(coded[i] ? CODED[i] : TEXT[i], logCapture.lines[i].format);
}

const LogLine &only()
{
    TEST_ASSERT_EQUAL_size_t(1, logCapture.lines.size());
    return logCapture.lines[0];
}

template <class T> void logFromTemplate(T value)
{
    LOG_INFO("shared by two files %d", static_cast<int>(value));
}

} // namespace

void setUp(void)
{
    logCapture.lines.clear();
}
void tearDown(void) {}

void test_no_flags_keeps_every_level_as_text()
{
    expectLevels(logWithNoneCoded, false, false, false, false);
}

void test_debug_flag_codes_debug_and_radio_debug_only()
{
    expectLevels(logWithDebugCoded, true, false, false, false);
}

void test_info_flag_codes_info_only()
{
    expectLevels(logWithInfoCoded, false, true, false, false);
}

void test_warn_flag_codes_warn_only()
{
    expectLevels(logWithWarnCoded, false, false, true, false);
}

void test_error_flag_codes_error_only()
{
    expectLevels(logWithErrorCoded, false, false, false, true);
}

void test_all_flags_leave_crit_and_trace_as_text()
{
    expectLevels(logWithAllCoded, true, true, true, true);
}

void test_a_file_that_sets_no_flags_logs_text()
{
    if (!logWithNoFlagsDefined())
        TEST_IGNORE_MESSAGE("this build sets the log code flags for every file");
    const char *const expected[] = {"debug %d", "info %d", "warn %d", "error %d"};
    TEST_ASSERT_EQUAL_size_t(4, logCapture.lines.size());
    for (int i = 0; i < 4; i++)
        TEST_ASSERT_EQUAL_STRING(expected[i], logCapture.lines[i].format);
}

void test_debug_mute_wins_over_codes()
{
    TEST_ASSERT_EQUAL_INT(0, logWithAllCodedButMuted());
    TEST_ASSERT_EQUAL_size_t(0, logCapture.lines.size());
}

void test_coded_line_keeps_its_level()
{
    LOG_WARN("warn %d", 4);
    TEST_ASSERT_EQUAL_STRING(MESHTASTIC_LOG_LEVEL_WARN, only().level.c_str());
    TEST_ASSERT_EQUAL_STRING("~hcdOO1 4", only().text.c_str());
}

void test_message_without_values_is_the_code_alone()
{
    LOG_WARN("no values");
    TEST_ASSERT_EQUAL_STRING("~DRpNy1", only().format);
}

void test_strings_are_quoted_and_numbers_kept()
{
    LOG_INFO("Sideband channel %s is on slot %u, not its default slot %u (SF%u)", "MediumSlow", 48u, 52u, 10u);
    TEST_ASSERT_EQUAL_STRING("~ukobk1 \"%s\" %u %u %u", only().format);
    TEST_ASSERT_EQUAL_STRING("~ukobk1 \"MediumSlow\" 48 52 10", only().text.c_str());
}

// "%%" takes no value; "%.*s" and "%*d" each take two, so the specifier has to survive whole.
void test_percent_and_starred_specifiers()
{
    LOG_INFO("pri %" PRIu32 " and %.*s %*d 100%%", static_cast<uint32_t>(7), 3, "abcdef", 4, 9);
    TEST_ASSERT_EQUAL_STRING("~O8qWG2 %u \"%.*s\" %*d", only().format);
    TEST_ASSERT_EQUAL_STRING("~O8qWG2 7 \"abc\"    9", only().text.c_str());
}

void test_tag_stays_in_front_of_the_code()
{
    LOG_INFO("[TM] tagged %d", 5);
    TEST_ASSERT_EQUAL_STRING("[TM] ~ukBQ93 %d", only().format);
}

// Both arms of a ternary and a variable are only known at run time, whatever their lengths.
void test_run_time_format_stays_text()
{
    const bool first = logCapture.lines.empty(); // true, but only known when it runs
    const char *variable = "from a variable %d";
    LOG_INFO(first ? "Unmuted %d" : "Muted %d", 1);
    LOG_INFO(first ? "same length A %d" : "same length B %d", 2);
    LOG_INFO(variable, 3);

    TEST_ASSERT_EQUAL_STRING("Unmuted %d", logCapture.lines[0].format);
    TEST_ASSERT_EQUAL_STRING("same length A %d", logCapture.lines[1].format);
    TEST_ASSERT_EQUAL_PTR(variable, logCapture.lines[2].format);
}

// Both start with a quote or a bracket without being a literal the header may code.
void test_literal_with_run_time_offset_stays_text()
{
    const size_t offset = logCapture.lines.size() + 5; // 5, but only known when it runs
    LOG_INFO("skip %d left" + offset, 1);
    LOG_INFO(("in parentheses %d"), 2);

    TEST_ASSERT_EQUAL_STRING("%d left", logCapture.lines[0].format);
    TEST_ASSERT_EQUAL_STRING("1 left", logCapture.lines[0].text.c_str());
    TEST_ASSERT_EQUAL_STRING("in parentheses %d", logCapture.lines[1].format);
}

void test_literal_from_a_macro_is_coded()
{
#define MACRO_FORMAT "from a macro %d"
    LOG_INFO(MACRO_FORMAT, 3);
#undef MACRO_FORMAT
    TEST_ASSERT_EQUAL_STRING("~SoqUJ0 %d", only().format);
}

void test_log_text_keeps_one_message()
{
    LOG_INFO(LOG_TEXT("kept %d"), 1);
    TEST_ASSERT_EQUAL_STRING("kept %d", only().format);
}

void test_one_message_is_stored_once()
{
    LOG_INFO("shared by two files %d", 1);
    logSharedFromAnotherFile();
    logFromTemplate(3);
    logFromTemplate(4u);

    TEST_ASSERT_EQUAL_size_t(4, logCapture.lines.size());
    TEST_ASSERT_EQUAL_STRING("~WX2iR0 %d", logCapture.lines[0].format);
    for (const LogLine &line : logCapture.lines)
        TEST_ASSERT_EQUAL_PTR(logCapture.lines[0].format, line.format);
}

// "\036" is 0x1E. The expected text is the first with the flags set for the build, the second without.
#define ON_DEVICE(coded, plain) (logRoutesAreCoded() ? (coded) : (plain))

// The end of a coded line that lost text: "~V" in place of "~v".
static std::string cutSuffix()
{
    std::string suffix = versionSuffix();
    if (!suffix.empty())
        suffix[2] = 'V';
    return suffix;
}

// A coded format with the made-up code "~abcde0". It is put together here because a whole one in the image would
// fail the build's own check that every code in it is listed.
static std::string withCode(const char *rest, const char *tag = "")
{
    return std::string(tag) + "~abcde" + "0" + rest;
}

// What the console prints for a coded line: the message, the version, then the line end.
static std::string consoleLine(const char *message)
{
    return message + versionSuffix() + "\n";
}

void test_line_breaks_in_a_coded_message_become_0x1e()
{
    TEST_ASSERT_EQUAL_STRING(consoleLine(ON_DEVICE("~abcde0 \"a\036b\"", "~abcde0 \"a\nb\"")).c_str(),
                             printedByConsole(withCode(" \"%s\"\n").c_str(), "a\nb").c_str());
    TEST_ASSERT_EQUAL_STRING(consoleLine(ON_DEVICE("~abcde0 \"a\036b\036\036c\" 1", "~abcde0 \"a\nb\n\nc\" 1")).c_str(),
                             printedByConsole(withCode(" \"%s\" %d\n").c_str(), "a\nb\n\nc", 1).c_str());
    // A value ending in a break, also with nothing but the line's end after it.
    TEST_ASSERT_EQUAL_STRING(consoleLine(ON_DEVICE("~abcde0 \"a\036\"", "~abcde0 \"a\n\"")).c_str(),
                             printedByConsole(withCode(" \"%s\"\n").c_str(), "a\n").c_str());
    TEST_ASSERT_EQUAL_STRING(consoleLine(ON_DEVICE("~abcde0 \036", "~abcde0 \n")).c_str(),
                             printedByConsole(withCode(" %c\n").c_str(), '\n').c_str());
    TEST_ASSERT_EQUAL_STRING(consoleLine(ON_DEVICE("[TM] ~abcde0 \"a\036b\"", "[TM] ~abcde0 \"a\nb\"")).c_str(),
                             printedByConsole(withCode(" \"%s\"\n", "[TM] ").c_str(), "a\nb").c_str());
}

void test_0x1e_in_a_value_is_not_taken_for_a_line_break()
{
    TEST_ASSERT_EQUAL_STRING((ON_DEVICE("~abcde0 \"a#b\036c\"", "~abcde0 \"a\036b\nc\"") + versionSuffix()).c_str(),
                             sentAsRecord(withCode(" \"%s\"\n").c_str(), "a\036b\nc").c_str());
    TEST_ASSERT_EQUAL_STRING("plain a\036b", sentAsRecord("plain %s\n", "a\036b").c_str());
}

void test_a_carriage_return_in_a_value_is_sent_as_a_hash()
{
    TEST_ASSERT_EQUAL_STRING((ON_DEVICE("~abcde0 \"a#b#\036c\"", "~abcde0 \"a\rb\r\nc\"") + versionSuffix()).c_str(),
                             sentAsRecord(withCode(" \"%s\"\n").c_str(), "a\rb\r\nc").c_str());
}

void test_a_forged_log_line_in_a_value_cannot_start_a_line()
{
    const char *forged = "hi\nINFO  | ??:??:?? 1 ~fake";
    TEST_ASSERT_EQUAL_STRING(
        consoleLine(ON_DEVICE("~abcde0 \"hi\036INFO  | ??:??:?? 1 ~fake\"", "~abcde0 \"hi\nINFO  | ??:??:?? 1 ~fake\"")).c_str(),
        printedByConsole(withCode(" \"%s\"\n").c_str(), forged).c_str());
}

void test_a_coded_line_ends_with_the_version()
{
    TEST_ASSERT_EQUAL_STRING(consoleLine("~abcde0 1").c_str(), printedByConsole(withCode(" %d\n").c_str(), 1).c_str());
    TEST_ASSERT_EQUAL_STRING(consoleLine(withCode("", "[TM] ").c_str()).c_str(),
                             printedByConsole(withCode("\n", "[TM] ").c_str()).c_str());
    TEST_ASSERT_EQUAL_STRING(("~abcde0 1" + versionSuffix()).c_str(), sentAsRecord(withCode(" %d\n").c_str(), 1).c_str());
    TEST_ASSERT_EQUAL_STRING("text 1\n", printedByConsole("text %d\n", 1).c_str());
    TEST_ASSERT_EQUAL_STRING("[TM] text\n", printedByConsole("[TM] text\n").c_str());
    TEST_ASSERT_EQUAL_STRING("text 1", sentAsRecord("text %d\n", 1).c_str());
}

void test_a_message_cut_to_the_buffer_keeps_its_line_end_and_version()
{
    std::string value;
    for (int i = 0; i < 100; i++)
        value += "abcdefg\n"; // longer than the 512 bytes of the portduino buffer
    const std::string out = printedByConsole(withCode(" \"%s\"\n").c_str(), value.c_str());
    const std::string tail = cutSuffix() + "\n";

    TEST_ASSERT_EQUAL_size_t(511 + versionSuffix().size(), out.size());
    TEST_ASSERT_EQUAL_STRING(tail.c_str(), out.substr(out.size() - tail.size()).c_str());
    TEST_ASSERT_EQUAL(ON_DEVICE(true, false), out.find('\n') == out.size() - 1);
}

void test_the_serial_api_record_is_cut_to_keep_the_version()
{
    const std::string value(372, 'a'); // fits the record's 384 bytes, but not with the version
    const std::string out = sentAsRecord(withCode(" \"%s\"\n").c_str(), value.c_str());

    TEST_ASSERT_EQUAL_size_t(ON_DEVICE(383, 382), out.size());
    TEST_ASSERT_EQUAL_STRING(cutSuffix().c_str(), out.substr(out.size() - cutSuffix().size()).c_str());
}

void test_adding_the_version_marks_a_message_that_lost_text()
{
    const std::string coded = withCode(" %d\n");
    const char *format = coded.c_str();
    char message[24] = "~abcde0 12\n";
    logcode::addVersion(format, message, sizeof(message), 11, "1.2.3");
    TEST_ASSERT_EQUAL_STRING("~abcde0 12 ~v1.2.3\n", message);

    // Cut to make room: what is left of the number looks whole, so only the mark tells.
    strcpy(message, "~abcde0 1234567890\n");
    logcode::addVersion(format, message, sizeof(message), 19, "1.2.3");
    TEST_ASSERT_EQUAL_STRING("~abcde0 123456 ~V1.2.3\n", message);

    // Cut by vsnprintf() before it got here, with room to spare: no line end, and fewer characters than counted.
    strcpy(message, "~abcde0 1234");
    logcode::addVersion(format, message, sizeof(message), 40, "1.2.3");
    TEST_ASSERT_EQUAL_STRING("~abcde0 1234 ~V1.2.3", message);

    // A version that cannot fit is left off, never written outside the buffer.
    strcpy(message, "~abcde0 12\n");
    logcode::addVersion(format, message, sizeof(message), 11, "1.2.3.abcdef0@an-owner-name/a-long-repository-name");
    TEST_ASSERT_EQUAL_STRING("~abcde0 12\n", message);

    strcpy(message, "text\n");
    logcode::addVersion("text\n", message, sizeof(message), 5, "1.2.3");
    TEST_ASSERT_EQUAL_STRING("text\n", message);
}

void test_an_uncoded_message_keeps_its_line_breaks()
{
    TEST_ASSERT_EQUAL_STRING("plain a\nb\n", printedByConsole("plain %s\n", "a\nb").c_str());
    // Run-time text starting with "~" is a value, not a code.
    TEST_ASSERT_EQUAL_STRING("~a\nb\n", printedByConsole("%s\n", "~a\nb").c_str());
    TEST_ASSERT_EQUAL_STRING("plain a\nb", sentAsRecord("plain %s\n", "a\nb").c_str());
    // Text kept with LOG_TEXT, or chosen at run time, may start with "~" without having the shape of a code.
    for (const char *format : {"~plain %s\n", "~abcde4 %s\n", "~abcde0x %s\n", "~abc.e0 %s\n", "[TM] ~ %s\n"}) {
        char expected[64];
        snprintf(expected, sizeof(expected), format, "a\nb");
        TEST_ASSERT_EQUAL_STRING(expected, printedByConsole(format, "a\nb").c_str());
    }
}

void test_serial_api_record_of_a_coded_message_is_one_line()
{
    TEST_ASSERT_EQUAL_STRING((ON_DEVICE("~abcde0 \"a\036b\036\"", "~abcde0 \"a\nb\n\"") + versionSuffix()).c_str(),
                             sentAsRecord(withCode(" \"%s\"\n").c_str(), "a\nb\n").c_str());
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_no_flags_keeps_every_level_as_text);
    RUN_TEST(test_a_file_that_sets_no_flags_logs_text);
    RUN_TEST(test_debug_flag_codes_debug_and_radio_debug_only);
    RUN_TEST(test_info_flag_codes_info_only);
    RUN_TEST(test_warn_flag_codes_warn_only);
    RUN_TEST(test_error_flag_codes_error_only);
    RUN_TEST(test_all_flags_leave_crit_and_trace_as_text);
    RUN_TEST(test_debug_mute_wins_over_codes);
    RUN_TEST(test_coded_line_keeps_its_level);
    RUN_TEST(test_message_without_values_is_the_code_alone);
    RUN_TEST(test_strings_are_quoted_and_numbers_kept);
    RUN_TEST(test_percent_and_starred_specifiers);
    RUN_TEST(test_tag_stays_in_front_of_the_code);
    RUN_TEST(test_run_time_format_stays_text);
    RUN_TEST(test_literal_with_run_time_offset_stays_text);
    RUN_TEST(test_literal_from_a_macro_is_coded);
    RUN_TEST(test_log_text_keeps_one_message);
    RUN_TEST(test_one_message_is_stored_once);
    RUN_TEST(test_line_breaks_in_a_coded_message_become_0x1e);
    RUN_TEST(test_0x1e_in_a_value_is_not_taken_for_a_line_break);
    RUN_TEST(test_a_carriage_return_in_a_value_is_sent_as_a_hash);
    RUN_TEST(test_a_forged_log_line_in_a_value_cannot_start_a_line);
    RUN_TEST(test_a_coded_line_ends_with_the_version);
    RUN_TEST(test_a_message_cut_to_the_buffer_keeps_its_line_end_and_version);
    RUN_TEST(test_the_serial_api_record_is_cut_to_keep_the_version);
    RUN_TEST(test_adding_the_version_marks_a_message_that_lost_text);
    RUN_TEST(test_an_uncoded_message_keeps_its_line_breaks);
    RUN_TEST(test_serial_api_record_of_a_coded_message_is_one_line);
    exit(UNITY_END());
}

void loop() {}
