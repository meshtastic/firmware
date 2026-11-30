#include "SfppClock.h"

#include "RTC.h"
#include "UptimeClock.h"

#include <cstdio>
#include <string>
#include <time.h>

uint32_t SfppClock::monoNowMs() const
{
#ifdef PIO_UNIT_TESTING
    if (Time::useTestClock.load(std::memory_order_relaxed))
        return Time::getMillis();
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

bool SfppClock::elapsed(uint32_t sinceMs, uint32_t intervalMs) const
{
    return (uint32_t)(monoNowMs() - sinceMs) >= intervalMs;
}

// SF++ ages rows by seconds since the operating system booted (suspend included where a boot clock
// exists), so a daemon restart within one OS boot keeps every uptime stamp valid; a test clock wins.
uint32_t SfppClock::uptimeSecs() const
{
#ifdef PIO_UNIT_TESTING
    if (Time::useTestClock.load(std::memory_order_relaxed))
        return Time::getUptimeSecs();
#endif
    struct timespec ts;
#ifdef CLOCK_BOOTTIME
    clock_gettime(CLOCK_BOOTTIME, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts); // no boot clock on this platform; suspend gaps are not counted
#endif
    return (uint32_t)ts.tv_sec;
}

// The kernel's identity for this OS boot, empty when it cannot be read: uptime stamps from another
// boot are never treated as this one's.
std::string SfppClock::osBootId() const
{
    FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");
    if (f == nullptr)
        return "";
    char id[64] = {0};
    const bool read = fgets(id, sizeof(id), f) != nullptr;
    fclose(f);
    if (!read)
        return "";
    std::string out(id);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    return out;
}

uint32_t SfppClock::wallNowS() const
{
    return getValidTime(RTCQualityNTP, false);
}

uint32_t SfppClock::epochNowS() const
{
    return getValidTime(RTCQualityDevice, false);
}
