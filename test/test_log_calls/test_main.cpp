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
 * The console is swapped for a subclass that records what reaches log_to_serial(). Two tests let the line through to the
 * real output code instead, and record the bytes or the serial API frame it sends.
 */
#include "NodeDB.h"
#include "SerialConsole.h"
#include "TestUtil.h"
#include "calls.h"
#include "concurrency/OSThread.h"
#include "configuration.h"
#include "mesh-pb-constants.h"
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
  public:
    bool realOutput = false;
    std::string sent; // the console text after the header, which goes to stdout
    std::vector<meshtastic_LogRecord> records;

    size_t write(uint8_t c) override
    {
        sent += (char)c;
        return 1;
    }

  protected:
    bool writeFrame(uint8_t *buf, size_t len, bool bestEffort) override
    {
        (void)bestEffort;
        constexpr size_t FRAME_HEADER_LEN = 4;
        meshtastic_FromRadio decoded = meshtastic_FromRadio_init_zero;
        if (pb_decode_from_bytes(buf + FRAME_HEADER_LEN, len, &meshtastic_FromRadio_msg, &decoded) &&
            decoded.which_payload_variant == meshtastic_FromRadio_log_record_tag)
            records.push_back(decoded.log_record);
        return true;
    }

    void log_to_serial(const char *logLevel, const char *format, va_list arg) override
    {
        if (realOutput) {
            SerialConsole::log_to_serial(logLevel, format, arg);
            return;
        }
        char text[160];
        vsnprintf(text, sizeof(text), format, arg);
        lines.push_back({logLevel, text});
    }
};

CaptureConsole *capture;

class NamedThread : public concurrency::OSThread
{
  public:
    NamedThread() : OSThread("Namer") {}

  protected:
    int32_t runOnce() override { return INT32_MAX; }
};

// Log through the real output code from a named thread, and return what it printed to stdout: the line's header.
template <typename F> std::string headerOf(F logLine)
{
    static NamedThread thread;
    char path[] = "/tmp/meshtastic_log_header_XXXXXX";
    const int fd = mkstemp(path);
    fflush(stdout);
    const int savedStdout = dup(STDOUT_FILENO);
    dup2(fd, STDOUT_FILENO);
    const concurrency::OSThread *savedThread = concurrency::OSThread::currentThread;
    concurrency::OSThread::currentThread = &thread;
    capture->sent.clear();
    capture->realOutput = true;

    logLine();

    capture->realOutput = false;
    concurrency::OSThread::currentThread = savedThread;
    fflush(stdout);
    dup2(savedStdout, STDOUT_FILENO);
    close(savedStdout);
    close(fd);
    std::ifstream in(path);
    std::string header((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    unlink(path);
    return header;
}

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

void test_log_macros_traceAndHeapOffEvaluateAndPrintNothing()
{
    TEST_ASSERT_EQUAL_INT(0, logTraceAndHeapOff());
    TEST_ASSERT_EQUAL_size_t(0, lines.size());
}

// Level, thread name, a message's own tag and the values, as the console prints them, with colour and without.
void test_log_macros_realConsoleOutput()
{
    const bool savedAscii = portduino_config.ascii_logs;
    portduino_config.ascii_logs = false;
    const std::string colourHeader = headerOf([] { LOG_WARN("%s is %d of %.1f", "x", 7, 2.5); });
    const std::string colour = capture->sent;
    portduino_config.ascii_logs = true;
    const std::string plainHeader = headerOf([] { LOG_INFO("%s is %d of %.1f", "x", 7, 2.5); });
    const std::string plain = capture->sent;
    headerOf([] { LOG_ERROR("[Tag] own %u", 9u); });
    const std::string tagged = capture->sent;
    portduino_config.ascii_logs = savedAscii;

    TEST_ASSERT_EQUAL_STRING("\x1b[33m[Namer] \x1b[33mx is 7 of 2.5\n\x1b[0m", colour.c_str());
    TEST_ASSERT_EQUAL_STRING_LEN("WARN  \x1b[0m| ", colourHeader.c_str(), 12);
    TEST_ASSERT_EQUAL_STRING("[Namer] x is 7 of 2.5\n", plain.c_str());
    TEST_ASSERT_EQUAL_STRING_LEN("INFO  | ", plainHeader.c_str(), 8);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("[Tag] own 9\n", tagged.c_str(), "a message's own tag replaces the thread name");
}

// Runs last: a client that has spoken the serial API keeps the console in that mode.
void test_log_macros_serialApiRecord()
{
    config.has_lora = true;
    config.security.serial_enabled = true;
    config.security.debug_log_api_enabled = true;
    capture->handleToRadio(nullptr, 0);
    capture->records.clear();
    headerOf([] { LOG_ERROR("%s %llu %d %.2f %c", "x", 1234567890123ULL, -4, 2.5, 'z'); });

    TEST_ASSERT_EQUAL_size_t(1, capture->records.size());
    TEST_ASSERT_EQUAL_INT(meshtastic_LogRecord_Level_ERROR, capture->records[0].level);
    TEST_ASSERT_EQUAL_STRING("Namer", capture->records[0].source);
    TEST_ASSERT_EQUAL_STRING("x 1234567890123 -4 2.50 z", capture->records[0].message);
    TEST_ASSERT_EQUAL_STRING_MESSAGE("", capture->sent.c_str(), "plain text would corrupt the client's stream");
}

void setup()
{
    concurrency::hasBeenSetup = true;
    console = nullptr; // Portduino has made one already, and the constructor asserts there is none
    console = capture = new CaptureConsole();
    console->rpInit();
    initializeTestEnvironment();

    UNITY_BEGIN();
    RUN_TEST(test_log_macros_eachLevelReachesConsoleWithItsLevelAndText);
    RUN_TEST(test_log_macros_valuesArriveThroughTheVaList);
    RUN_TEST(test_log_macros_droppedAtRuntimeStillEvaluatesValues);
    RUN_TEST(test_log_macros_mutedFileEvaluatesAndPrintsNothing);
    RUN_TEST(test_log_macros_replacedPortReceivesEveryLevel);
    RUN_TEST(test_log_call_directLogKeepsItsLevelAndValues);
    RUN_TEST(test_log_macros_traceFileAndConsoleBothGetTheValues);
    RUN_TEST(test_log_macros_traceAndHeapOffEvaluateAndPrintNothing);
    RUN_TEST(test_log_macros_realConsoleOutput);
    RUN_TEST(test_log_macros_serialApiRecord);
    exit(UNITY_END());
}

void loop() {}
