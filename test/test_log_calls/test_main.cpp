/**
 * The LOG_* macros (src/DebugConfiguration.h), the per-level methods they call (SerialConsole::logDebug() and the rest)
 * and RedirectablePrint::vlog() behind them.
 *
 * A call site passes only the format and the values, so the level is now chosen by which method is called and the values
 * travel on as a va_list. Neither shows up at compile time if it is wrong: a macro can name the wrong method, a method
 * can pass the wrong level, and a va_list read twice prints garbage on only some architectures. Output must be what the
 * macros produced before: the same level string and text, each value evaluated once when the line is compiled in (also
 * when the runtime level then drops it) and not at all under DEBUG_MUTE, and a replaced DEBUG_PORT still receiving it.
 *
 * The console is swapped for a subclass that records what reaches log_to_serial().
 */
#include "SerialConsole.h"
#include "TestUtil.h"
#include "calls.h"
#include "configuration.h"
#include "platform/portduino/PortduinoGlue.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <unistd.h>
#include <unity.h>

namespace
{

struct Line {
    std::string level;
    std::string text;
};
std::vector<Line> lines;

class CaptureConsole : public SerialConsole
{
  protected:
    void log_to_serial(const char *logLevel, const char *format, va_list arg) override
    {
        char text[160];
        vsnprintf(text, sizeof(text), format, arg);
        lines.push_back({logLevel, text});
    }
};

void expectLines(const std::vector<Line> &expected)
{
    TEST_ASSERT_EQUAL_size_t(expected.size(), lines.size());
    for (size_t i = 0; i < expected.size(); i++) {
        TEST_ASSERT_EQUAL_STRING(expected[i].level.c_str(), lines[i].level.c_str());
        TEST_ASSERT_EQUAL_STRING(expected[i].text.c_str(), lines[i].text.c_str());
    }
}

} // namespace

void setUp(void)
{
    lines.clear();
    portduino_config.logoutputlevel = level_trace;
}
void tearDown(void) {}

void test_log_macros_eachLevelReachesConsoleWithItsLevelAndText()
{
    TEST_ASSERT_EQUAL_INT(7, logEveryLevel());
    expectLines({{"DEBUG", "debug 1\n"},
                 {"INFO ", "info 2\n"},
                 {"WARN ", "warn 3\n"},
                 {"ERROR", "error 4\n"},
                 {"CRIT ", "crit 5\n"},
                 {"TRACE", "trace 6\n"},
                 {"HEAP", "heap 7\n"}});
}

// More values than any ABI passes in registers, of mixed sizes, and none at all.
void test_log_macros_valuesArriveThroughTheVaList()
{
    LOG_INFO("%s %llu %.2f %d %d %d %d %d %c", "x", 1234567890123ULL, 2.5, 1, 2, 3, 4, 5, 'z');
    LOG_INFO("no values");
    expectLines({{"INFO ", "x 1234567890123 2.50 1 2 3 4 5 z\n"}, {"INFO ", "no values\n"}});
}

void test_log_macros_droppedAtRuntimeStillEvaluatesValues()
{
    portduino_config.logoutputlevel = level_error;
    TEST_ASSERT_EQUAL_INT(7, logEveryLevel());
    expectLines({{"ERROR", "error 4\n"}, {"CRIT ", "crit 5\n"}, {"HEAP", "heap 7\n"}});
}

void test_log_macros_mutedFileEvaluatesAndPrintsNothing()
{
    TEST_ASSERT_EQUAL_INT(0, logEveryLevelMuted());
    TEST_ASSERT_EQUAL_size_t(0, lines.size());
}

void test_log_macros_replacedPortReceivesEveryLevel()
{
    std::vector<std::string> got;
    TEST_ASSERT_EQUAL_INT(7, logToReplacedPort(got));
    const char *const expected[] = {"debug|v 1", "info|v 2", "warn|v 3", "error|v 4", "crit|v 5", "trace|v 6", "heap|v 7"};
    TEST_ASSERT_EQUAL_size_t(7, got.size());
    for (size_t i = 0; i < got.size(); i++)
        TEST_ASSERT_EQUAL_STRING(expected[i], got[i].c_str());
    TEST_ASSERT_EQUAL_size_t(0, lines.size());
}

// hexDump() and other direct callers still use log().
void test_log_call_directLogKeepsItsLevelAndValues()
{
    DEBUG_PORT.log(MESHTASTIC_LOG_LEVEL_WARN, "direct %d %s", 7, "seven");
    expectLines({{"WARN ", "direct 7 seven\n"}});
}

// The trace file and the console both format the same values, so the first must read a copy.
void test_log_macros_traceFileAndConsoleBothGetTheValues()
{
    char path[] = "/tmp/meshtastic_log_calls_XXXXXX";
    const int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    portduino_config.traceFilename = path;
    traceFile.open(path);

    LOG_TRACE("trace %d %s", 42, "text");

    traceFile.close();
    portduino_config.traceFilename = "";
    std::ifstream in(path);
    std::string written;
    std::getline(in, written);
    unlink(path);
    TEST_ASSERT_EQUAL_STRING("trace 42 text", written.c_str());
    expectLines({{"TRACE", "trace 42 text\n"}});
}

void setup()
{
    initializeTestEnvironment();
    console = nullptr; // the SerialConsole constructor asserts there is none yet
    console = new CaptureConsole();
    console->rpInit();

    UNITY_BEGIN();
    RUN_TEST(test_log_macros_eachLevelReachesConsoleWithItsLevelAndText);
    RUN_TEST(test_log_macros_valuesArriveThroughTheVaList);
    RUN_TEST(test_log_macros_droppedAtRuntimeStillEvaluatesValues);
    RUN_TEST(test_log_macros_mutedFileEvaluatesAndPrintsNothing);
    RUN_TEST(test_log_macros_replacedPortReceivesEveryLevel);
    RUN_TEST(test_log_call_directLogKeepsItsLevelAndValues);
    RUN_TEST(test_log_macros_traceFileAndConsoleBothGetTheValues);
    exit(UNITY_END());
}

void loop() {}
