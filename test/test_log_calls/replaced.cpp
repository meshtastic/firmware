// A file that swaps in its own DEBUG_PORT, to check the LOG_* macros follow it.
#define DEBUG_HEAP
#include "calls.h"
#include "configuration.h"
#include <cstdarg>
#include <cstdio>

namespace
{
struct FakePort {
    std::vector<std::string> *lines;

    void add(const char *level, const char *format, va_list arg)
    {
        char text[64];
        vsnprintf(text, sizeof(text), format, arg);
        lines->push_back(std::string(level) + "|" + text);
    }
#define FAKE_LEVEL(name, level)                                                                                                  \
    void name(const char *format, ...) __attribute__((format(printf, 2, 3)))                                                     \
    {                                                                                                                            \
        va_list arg;                                                                                                             \
        va_start(arg, format);                                                                                                   \
        add(level, format, arg);                                                                                                 \
        va_end(arg);                                                                                                             \
    }
    FAKE_LEVEL(logDebug, "debug")
    FAKE_LEVEL(logInfo, "info")
    FAKE_LEVEL(logWarn, "warn")
    FAKE_LEVEL(logError, "error")
    FAKE_LEVEL(logCrit, "crit")
    FAKE_LEVEL(logTrace, "trace")
    FAKE_LEVEL(logHeap, "heap")
#undef FAKE_LEVEL
};
FakePort fakePort;
} // namespace

#undef DEBUG_PORT
#define DEBUG_PORT fakePort

int logToReplacedPort(std::vector<std::string> &lines)
{
    fakePort.lines = &lines;
    int evaluations = 0;
    LOG_DEBUG("v %d", ++evaluations);
    LOG_INFO("v %d", ++evaluations);
    LOG_WARN("v %d", ++evaluations);
    LOG_ERROR("v %d", ++evaluations);
    LOG_CRIT("v %d", ++evaluations);
    LOG_TRACE("v %d", ++evaluations);
    LOG_HEAP("v %d", ++evaluations);
    return evaluations;
}
