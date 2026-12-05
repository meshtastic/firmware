#pragma once

#include "configuration.h"
#include "sys/time.h"
#include <Arduino.h>

#ifdef RX8130CE_RTC
#include <ArtronShop_RX8130CE.h>
#endif
#ifdef YSN8900E_RTC
#include <YSN8900ERTC.h>
#endif

#if HAS_LSE
// True once the STM32WL LSE crystal has locked and the hardware RTC is running (see stm32wlSetup()).
bool stm32wlRtcAvailable();
#endif

enum RTCQuality {

    /// We haven't had our RTC set yet
    RTCQualityNone = 0,

    /// We got time from an onboard peripheral after boot.
    RTCQualityDevice = 1,

    /// Some other node gave us a time we can use
    RTCQualityFromNet = 2,

    /// Our time is based on NTP
    RTCQualityNTP = 3,

    /// Our time is based on our own GPS
    RTCQualityGPS = 4
};

/// The RTC set result codes
/// Used to indicate the result of an attempt to set the RTC.
enum RTCSetResult {
    RTCSetResultNotSet = 0,      ///< RTC was set successfully
    RTCSetResultSuccess = 1,     ///< RTC was set successfully
    RTCSetResultInvalidTime = 3, ///< The provided time was invalid (e.g., before the build epoch)
    RTCSetResultError = 4        ///< An error occurred while setting the RTC
};

RTCQuality getRTCQuality();

/// True if a hardware RTC was found, its last read succeeded and its clock is counting, so it can be trusted as a time source
bool hasWorkingHardwareRTC();

extern uint32_t lastSetFromPhoneNtpOrGps;

/// If we haven't yet set our RTC this boot, set it from a GPS derived time
RTCSetResult perhapsSetRTC(RTCQuality q, const struct timeval *tv, bool forceUpdate = false);
RTCSetResult perhapsSetRTC(RTCQuality q, const struct tm &t);

/// Return a string name for the quality
const char *RtcName(RTCQuality quality);

/// Return time since 1970 in secs.  While quality is RTCQualityNone we will be returning time based at zero
uint32_t getTime(bool local = false);

/// UTC milliseconds since 1970, with the sub-second part of the last time source kept. Same caveats as getTime().
uint64_t getUtcMillis();

/// UTC microseconds since 1970. Resolution is the platform's: µs on ESP32/RP2040, ms elsewhere (Time::getMicrosMonotonic()).
uint64_t getUtcMicros();

/// Pin the clock to read utcUs at monotonic instant monoUs (Time::getMicrosMonotonic() timebase). For a source that
/// already holds GPS quality and corrects often, such as PPS: no quality change, no hardware RTC write.
void disciplineRTC(uint64_t monoUs, uint64_t utcUs);

/// Largest rate trim setRTCRateTrimPpb() accepts. Crystals are good to ~±50 ppm; anything past this is a measuring error.
constexpr int32_t MAX_RATE_TRIM_PPB = 500000;

/// Correct for the monotonic clock's frequency error: the clock gains ppb ns per second elapsed. Clamped to
/// ±MAX_RATE_TRIM_PPB. Keeps the time close between corrections, e.g. while the GPS sleeps.
void setRTCRateTrimPpb(int32_t ppb);
int32_t getRTCRateTrimPpb();

/// Return time since 1970 in secs.  If quality is RTCQualityNone return zero
uint32_t getValidTime(RTCQuality minQuality, bool local = false);

RTCSetResult readFromRTC();

#ifdef PIO_UNIT_TESTING
void setBootRelativeTimeForUnitTest(uint32_t secondsSinceBoot);
void resetRTCStateForTests();
void setRTCSystemTimeForTests(const struct timeval *tv);
void clearRTCSystemTimeForTests();
void setReadFromRTCUseSystemTimeForTests(bool enabled);
void setRTCStalledForTests(bool stalled);
#endif

time_t gm_mktime(const struct tm *tm);

/// Offset of the configured TZ (incl. DST) from UTC in seconds, evaluated at the given UTC instant.
int32_t getTZOffsetAt(time_t utc);

#define SEC_PER_DAY 86400
#define SEC_PER_HOUR 3600
#define SEC_PER_MIN 60
#ifdef BUILD_EPOCH
static constexpr uint64_t FORTY_YEARS = (40ULL * 365 * SEC_PER_DAY); // Use 64-bit arithmetic to prevent overflow
#endif
