#include "gps/RTC.h"
#include "UptimeClock.h"
#include "configuration.h"
#include "detect/ScanI2C.h"
#include "detect/ScanI2CTwoWire.h"
#include "gps/GPSLog.h"
#include "main.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "modules/NodeInfoModule.h"
#include "modules/WaypointModule.h"
#include <Throttle.h>
#include <algorithm>
#include <sys/time.h>
#include <time.h>

#if HAS_LSE
#include <STM32RTC.h>
#endif

static RTCQuality currentQuality = RTCQualityNone;
uint32_t lastSetFromPhoneNtpOrGps = 0;

static uint32_t lastTimeValidationWarning = 0;
static const uint32_t TIME_VALIDATION_WARNING_INTERVAL_MS = 15000; // 15 seconds

// Set when the hardware RTC answers but its clock is not counting, so whatever it returns is stale.
static bool rtcStalled = false;
// Set while the last read of the hardware RTC failed; the next successful read clears it.
static bool rtcReadFailed = false;

static void onTimeSourceQualityChanged(RTCQuality oldQuality, RTCQuality newQuality)
{
    if (oldQuality == RTCQualityNone && newQuality > RTCQualityNone && nodeInfoModule) {
        LOG_DEBUG("Time source acquired (%s -> %s), recheck NodeInfo", RtcName(oldQuality), RtcName(newQuality));
        nodeInfoModule->triggerImmediateNodeInfoCheck();
    }
    if (oldQuality < RTCQualityFromNet && newQuality >= RTCQualityFromNet) {
        LOG_DEBUG("RTC net quality reached (%s -> %s), reconciling rx_time", RtcName(oldQuality), RtcName(newQuality));
        if (service)
            service->reconcilePendingRxTimes();
        if (nodeDB)
            nodeDB->backfillHeardAt();
    }
#if !MESHTASTIC_EXCLUDE_WAYPOINT && HAS_SCREEN
    if (waypointModule && oldQuality != newQuality)
        waypointModule->onDeviceTimeChanged();
#endif
}

RTCQuality getRTCQuality()
{
    return currentQuality;
}

bool hasWorkingHardwareRTC()
{
    return rtc_found.address != ScanI2C::ADDRESS_NONE.address && !rtcStalled && !rtcReadFailed;
}

// stuff that really should be in in the instance instead...
// The Time::getMicrosMonotonic() instant corresponding to zeroOffsetUs. 64-bit so getTime()'s
// elapsed term cannot wrap: a 32-bit anchor walks the wall clock back 49.7 days per millis() cycle.
static uint64_t timeStartUs;
static uint64_t zeroOffsetUs; // Wall-clock µs since 1970 at timeStartUs; keeps the sub-second part sources give us
static int32_t rateTrimPpb;   // added to the elapsed term: the monotonic clock's measured error, negated

#ifdef PIO_UNIT_TESTING
// Test seam: unit tests can inject a fake system clock (e.g. the uptime seconds that
// gettimeofday() returns on boards without a real RTC, like RP2040) and force readFromRTC()
// down the no-hardware-RTC fallback even when a hardware-RTC branch is compiled in.
static bool hasMockSystemTime = false;
static bool forceSystemTimeFallback = false;
static struct timeval mockSystemTime = {};
#endif

// Reads the platform system clock (or the injected mock during unit tests). Used only by the
// no-hardware-RTC fallback below, so it may be unused on builds with a hardware RTC.
[[maybe_unused]] static bool readSystemTime(struct timeval *tv)
{
#ifdef PIO_UNIT_TESTING
    if (hasMockSystemTime) {
        *tv = mockSystemTime;
        return true;
    }
#endif
    return gettimeofday(tv, NULL) == 0;
}

// Seeds the clock from the system time on boards without a hardware RTC. gettimeofday() can
// return uptime rather than wall-clock time there (e.g. RP2040), so only adopt it when we have
// nothing better yet -- never clobber a higher-quality GPS/NTP/phone source (issue #9828).
[[maybe_unused]] static RTCSetResult readFromSystemTimeFallback()
{
    struct timeval tv;
    if (readSystemTime(&tv)) {
        const uint64_t now = Time::getMicrosMonotonic();
        uint32_t printableEpoch = tv.tv_sec; // Print lib only supports 32 bit but time_t can be 64 bit on some platforms
        if (currentQuality == RTCQualityNone) {
            LOG_DEBUG("Seed time from system clock: %lu", (unsigned long)printableEpoch);
            timeStartUs = now;
            zeroOffsetUs = (uint64_t)tv.tv_sec * 1000000;
        } else {
            LOG_DEBUG("Ignore system clock fallback (%lu); RTC quality is %s", (unsigned long)printableEpoch,
                      RtcName(currentQuality));
        }
        return RTCSetResultSuccess;
    }
    return RTCSetResultNotSet;
}

/**
 * Reads date/time from the RTC module (or system-time fallback) and seeds internal timekeeping.
 * @return RTCSetResultSuccess if a time source was read successfully (even if an existing higher-quality time is retained).
 */
RTCSetResult readFromRTC()
{
#ifdef PIO_UNIT_TESTING
    if (forceSystemTimeFallback) {
        return readFromSystemTimeFallback();
    }
#endif

    [[maybe_unused]] struct timeval tv; /* btw settimeofday() is helpful here too*/
#ifdef RV3028_RTC
    if (rtc_found.address == RV3028_RTC) {
        const uint64_t now = Time::getMicrosMonotonic();
        Melopero_RV3028 rtc;
#if WIRE_INTERFACES_COUNT == 2
        rtc.initI2C(*ScanI2CTwoWire::fetchI2CBus(rtc_found));
#else
        rtc.initI2C();
#endif
        tm t;
        t.tm_year = rtc.getYear() - 1900;
        t.tm_mon = rtc.getMonth() - 1;
        t.tm_mday = rtc.getDate();
        t.tm_hour = rtc.getHour();
        t.tm_min = rtc.getMinute();
        t.tm_sec = rtc.getSecond();
        tv.tv_sec = gm_mktime(&t);
        tv.tv_usec = 0;
        uint32_t printableEpoch = tv.tv_sec; // Print lib only supports 32 bit but time_t can be 64 bit on some platforms

#ifdef BUILD_EPOCH
        if (tv.tv_sec < BUILD_EPOCH) {
            if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
                LOG_WARN("Ignore time (%ld) before build epoch (%ld)", printableEpoch, BUILD_EPOCH);
            }
            return RTCSetResultInvalidTime;
        }
#endif

        LOG_DEBUG_GPS("RTC time from RV3028 getTime: %02d-%02d-%02d %02d:%02d:%02d (%ld)", t.tm_year + 1900, t.tm_mon + 1,
                      t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, printableEpoch);
        if (currentQuality == RTCQualityNone) {
            RTCQuality oldQuality = currentQuality;
            timeStartUs = now;
            zeroOffsetUs = (uint64_t)tv.tv_sec * 1000000;
#if defined(ARCH_ESP32) || defined(ARCH_RP2040)
            settimeofday(&tv, NULL);
#endif
            currentQuality = RTCQualityDevice;
            onTimeSourceQualityChanged(oldQuality, currentQuality);
        }
        return RTCSetResultSuccess;
    } else {
        LOG_WARN("RTC read: not found (addr 0x%02X)", rtc_found.address);
    }
#elif defined(PCF8563_RTC) || defined(PCF85063_RTC)
    if (rtc_found.address == PCF_RTC_ADDRESS) {
        static bool stallChecked = false;
        if (rtcStalled)
            return RTCSetResultInvalidTime;

        PCF8xRTC rtc;
        uint64_t now = Time::getMicrosMonotonic();

#if WIRE_INTERFACES_COUNT == 2
        TwoWire &rtcBus = *ScanI2CTwoWire::fetchI2CBus(rtc_found);
#else
        TwoWire &rtcBus = Wire;
#endif
        tm t;
        if (!rtc.begin(rtcBus, PCF_RTC_ADDRESS, PCF_RTC_CHIP)) {
            LOG_WARN("%s not responding at 0x%02X", rtc.chipName(), PCF_RTC_ADDRESS);
            rtcReadFailed = true;
            return RTCSetResultInvalidTime;
        }
        if (!rtc.getTime(t)) {
            // Only the chip itself can tell us the oscillator stopped, so ask after begin() worked.
            LOG_WARN("%s read failed%s", rtc.chipName(), rtc.lostPower() ? " (oscillator stopped)" : "");
            rtcReadFailed = true;
            return RTCSetResultInvalidTime;
        }
        tv.tv_sec = gm_mktime(&t);
        tv.tv_usec = 0;

        // A PCF8563 whose clock is not running still reads back cleanly with VL clear, returning the last
        // time written on every boot. Read again across a seconds boundary once per boot to catch that.
        if (!stallChecked && currentQuality == RTCQualityNone) {
            delay(1100);
            tm t2;
            if (!rtc.getTime(t2)) {
                // Unconfirmed: stay untrusted and run the check again on the next read.
                LOG_WARN("%s confirming read failed", rtc.chipName());
                rtcReadFailed = true;
                return RTCSetResultInvalidTime;
            }
            stallChecked = true;
            if (gm_mktime(&t2) <= tv.tv_sec) {
                LOG_WARN("%s clock is not counting (%02d:%02d:%02d on both reads), ignore it as a time source", rtc.chipName(),
                         t.tm_hour, t.tm_min, t.tm_sec);
                rtcStalled = true;
                return RTCSetResultInvalidTime;
            }
            // Seed from the confirmed, newer reading
            now = Time::getMicrosMonotonic();
            t = t2;
            tv.tv_sec = gm_mktime(&t);
        }
        rtcReadFailed = false;
        uint32_t printableEpoch = tv.tv_sec; // Print lib only supports 32 bit but time_t can be 64 bit on some platforms

#ifdef BUILD_EPOCH
        if (tv.tv_sec < BUILD_EPOCH) {
            if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
                LOG_WARN("Ignore time (%ld) before build epoch (%ld)", printableEpoch, BUILD_EPOCH);
                lastTimeValidationWarning = millis();
            }
            return RTCSetResultInvalidTime;
        }
#endif

        LOG_DEBUG_GPS("RTC time from %s getTime: %02d-%02d-%02d %02d:%02d:%02d (%ld)", rtc.chipName(), t.tm_year + 1900,
                      t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, printableEpoch);
        if (currentQuality == RTCQualityNone) {
            RTCQuality oldQuality = currentQuality;
            timeStartUs = now;
            zeroOffsetUs = (uint64_t)tv.tv_sec * 1000000;
#if defined(ARCH_ESP32) || defined(ARCH_RP2040)
            settimeofday(&tv, NULL);
#endif
            currentQuality = RTCQualityDevice;
            onTimeSourceQualityChanged(oldQuality, currentQuality);
        }
        return RTCSetResultSuccess;
    } else {
        LOG_WARN("RTC read: not found (addr 0x%02X)", rtc_found.address);
    }
#elif defined(RX8130CE_RTC)
    if (rtc_found.address == RX8130CE_RTC) {
        const uint64_t now = Time::getMicrosMonotonic();
#ifdef MUZI_BASE
        ArtronShop_RX8130CE rtc(&Wire1);
#else
        ArtronShop_RX8130CE rtc(&Wire);
#endif
        tm t;
        if (rtc.getTime(&t)) {
            tv.tv_sec = gm_mktime(&t);
            tv.tv_usec = 0;

            uint32_t printableEpoch = tv.tv_sec; // Print lib only supports 32 bit but time_t can be 64 bit on some platforms
            LOG_DEBUG_GPS("RTC time from RX8130CE getDateTime: %02d-%02d-%02d %02d:%02d:%02d (%ld)", t.tm_year + 1900,
                          t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, printableEpoch);
#ifdef BUILD_EPOCH
            if (tv.tv_sec < BUILD_EPOCH) {
                if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
                    LOG_WARN("Ignore time (%ld) before build epoch (%ld)", printableEpoch, BUILD_EPOCH);
                    lastTimeValidationWarning = millis();
                }
                return RTCSetResultInvalidTime;
            }
#endif
            if (currentQuality == RTCQualityNone) {
                RTCQuality oldQuality = currentQuality;
                timeStartUs = now;
                zeroOffsetUs = (uint64_t)tv.tv_sec * 1000000;
#if defined(ARCH_ESP32) || defined(ARCH_RP2040)
                settimeofday(&tv, NULL);
#endif
                currentQuality = RTCQualityDevice;
                onTimeSourceQualityChanged(oldQuality, currentQuality);
            }
            return RTCSetResultSuccess;
        }
    }
#elif defined(YSN8900E_RTC)
    if (rtc_found.address == YSN8900E_RTC) {
        YSN8900ERTC rtc;
        const uint64_t now = Time::getMillisMonotonic();

#if WIRE_INTERFACES_COUNT == 2
        TwoWire &rtcBus = *ScanI2CTwoWire::fetchI2CBus(rtc_found);
#else
        TwoWire &rtcBus = Wire;
#endif
        tm t;
        if (!rtc.begin(rtcBus, YSN8900E_RTC)) {
            LOG_WARN("%s not responding at 0x%02X", rtc.chipName(), YSN8900E_RTC);
            return RTCSetResultInvalidTime;
        }
        if (rtc.lostPower()) {
            if (!Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS)) {
                LOG_WARN("%s VLF set or status read failed, ignoring calendar", rtc.chipName());
                lastTimeValidationWarning = millis();
            }
            return RTCSetResultInvalidTime;
        }
        if (!rtc.getTime(t)) {
            LOG_WARN("%s read failed", rtc.chipName());
            return RTCSetResultInvalidTime;
        }
        tv.tv_sec = gm_mktime(&t);
        tv.tv_usec = 0;
        uint32_t printableEpoch = tv.tv_sec; // Print lib only supports 32 bit but time_t can be 64 bit on some platforms

#ifdef BUILD_EPOCH
        if (tv.tv_sec < BUILD_EPOCH) {
            if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
                LOG_WARN("Ignore time (%lu) before build epoch (%lu)", printableEpoch, BUILD_EPOCH);
                lastTimeValidationWarning = millis();
            }
            return RTCSetResultInvalidTime;
        } else if ((uint64_t)tv.tv_sec > ((uint64_t)BUILD_EPOCH + FORTY_YEARS)) {
            if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
                uint64_t maxAllowedTime = (uint64_t)BUILD_EPOCH + FORTY_YEARS;
                uint32_t maxAllowedPrintable = (maxAllowedTime > UINT32_MAX) ? UINT32_MAX : (uint32_t)maxAllowedTime;
                LOG_WARN("Ignore time (%ld) too far in future (build epoch: %ld, max: %ld)", printableEpoch,
                         (uint32_t)BUILD_EPOCH, maxAllowedPrintable);
                lastTimeValidationWarning = millis();
            }
            return RTCSetResultInvalidTime;
        }
#endif

        LOG_DEBUG_GPS("RTC time from %s getTime: %02d-%02d-%02d %02d:%02d:%02d (%ld)", rtc.chipName(), t.tm_year + 1900,
                      t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, printableEpoch);
        if (currentQuality == RTCQualityNone) {
            RTCQuality oldQuality = currentQuality;
            timeStartUs = now;
            zeroOffsetUs = (uint64_t)tv.tv_sec * 1000000;
#if defined(ARCH_ESP32) || defined(ARCH_RP2040)
            settimeofday(&tv, NULL);
#endif
            currentQuality = RTCQualityDevice;
            onTimeSourceQualityChanged(oldQuality, currentQuality);
        }
        return RTCSetResultSuccess;
    } else {
        LOG_WARN("RTC read: not found (addr 0x%02X)", rtc_found.address);
    }
#elif HAS_LSE
    if (stm32wlRtcAvailable()) {
        const uint64_t now = Time::getMicrosMonotonic();
        tv.tv_sec = STM32RTC::getInstance().getEpoch();
        tv.tv_usec = 0;
        uint32_t printableEpoch = tv.tv_sec; // Print lib only supports 32 bit but time_t can be 64 bit on some platforms
#ifdef BUILD_EPOCH
        if (tv.tv_sec < BUILD_EPOCH) {
            if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
                LOG_WARN("Ignore time (%ld) before build epoch (%ld)", printableEpoch, BUILD_EPOCH);
                lastTimeValidationWarning = millis();
            }
            return RTCSetResultInvalidTime;
        }
#endif
        if (currentQuality == RTCQualityNone) {
            RTCQuality oldQuality = currentQuality;
            timeStartUs = now;
            zeroOffsetUs = (uint64_t)tv.tv_sec * 1000000;
            currentQuality = RTCQualityDevice;
            onTimeSourceQualityChanged(oldQuality, currentQuality);
        }
        return RTCSetResultSuccess;
    }
#else
    return readFromSystemTimeFallback();
#endif
    return RTCSetResultNotSet;
}

static uint64_t timevalToUs(const struct timeval *tv)
{
    // An out-of-range fraction is a caller bug; keep the whole seconds rather than trusting it.
    const uint64_t fracUs = (tv->tv_usec >= 0 && tv->tv_usec < 1000000) ? (uint64_t)tv->tv_usec : 0;
    return (uint64_t)tv->tv_sec * 1000000 + fracUs;
}

/**
 * Sets the RTC (Real-Time Clock) if the provided time is of higher quality than the current RTC time.
 *
 * @param q The quality of the provided time.
 * @param tv A pointer to a timeval struct containing the time to potentially set the RTC to.
 * @return RTCSetResult
 *
 * If we haven't yet set our RTC this boot, set it from a GPS derived time
 */
RTCSetResult perhapsSetRTC(RTCQuality q, const struct timeval *tv, bool forceUpdate)
{
    static uint32_t lastSetMsec = 0;
    // tv is the time now, so anchor it to now: read before the logging below, which takes milliseconds on some ports
    const uint64_t nowUs = Time::getMicrosMonotonic();
    const uint32_t now = (uint32_t)Time::getMillisMonotonic(); // low word == getMillis(), for the Throttle stamps below
    uint32_t printableEpoch = tv->tv_sec; // Print lib only supports 32 bit but time_t can be 64 bit on some platforms
#ifdef BUILD_EPOCH
    if (tv->tv_sec < BUILD_EPOCH) {
        if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
            LOG_WARN("Ignore time (%ld) before build epoch (%ld)", printableEpoch, BUILD_EPOCH);
            lastTimeValidationWarning = millis();
        }
        return RTCSetResultInvalidTime;
    } else if ((uint64_t)tv->tv_sec > ((uint64_t)BUILD_EPOCH + FORTY_YEARS)) {
        if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
            // Calculate max allowed time safely to avoid overflow in logging
            uint64_t maxAllowedTime = (uint64_t)BUILD_EPOCH + FORTY_YEARS;
            uint32_t maxAllowedPrintable = (maxAllowedTime > UINT32_MAX) ? UINT32_MAX : (uint32_t)maxAllowedTime;
            LOG_WARN("Ignore time (%ld) too far in future (build epoch: %ld, max: %ld)", printableEpoch, (uint32_t)BUILD_EPOCH,
                     maxAllowedPrintable);
            lastTimeValidationWarning = millis();
        }
        return RTCSetResultInvalidTime;
    }
#endif

    bool shouldSet;
    if (forceUpdate) {
        shouldSet = true;
        LOG_DEBUG("Override RTC quality (%s) with incoming quality %s", RtcName(currentQuality), RtcName(q));
    } else if (q > currentQuality) {
        shouldSet = true;
        LOG_DEBUG("Upgrade time to quality %s", RtcName(q));
    } else if (q == RTCQualityGPS) {
        shouldSet = true;
        LOG_DEBUG_GPS("Reapply GPS time: %ld secs", printableEpoch);
    } else if (q == RTCQualityNTP && !Throttle::isWithinTimespanMs(lastSetMsec, (30 * 60 * 1000UL))) {
        // Every 30 minutes we will slam in a new NTP or Phone GPS / NTP time, to correct for local RTC clock drift
        shouldSet = true;
        LOG_DEBUG_GPS("Reapply external time to fix clock drift %ld secs", printableEpoch);
    } else {
        shouldSet = false;
        LOG_DEBUG_GPS("RTC quality: %s. Ignore time of quality %s", RtcName(currentQuality), RtcName(q));
    }

    if (shouldSet) {
        RTCQuality oldQuality = currentQuality;
        currentQuality = q;
        lastSetMsec = now;
        if (currentQuality >= RTCQualityNTP) {
            lastSetFromPhoneNtpOrGps = Time::skipZero(now);
        }

        // This delta value works on all platforms
        timeStartUs = nowUs;
        zeroOffsetUs = timevalToUs(tv);
        // If this platform has a settable RTC, set it
#ifdef RV3028_RTC
        if (rtc_found.address == RV3028_RTC) {
            Melopero_RV3028 rtc;
#if WIRE_INTERFACES_COUNT == 2
            rtc.initI2C(*ScanI2CTwoWire::fetchI2CBus(rtc_found));
#else
            rtc.initI2C();
#endif
            // tv_sec is a long, which is not time_t everywhere: on Windows
            // time_t is 64-bit while long is 32-bit. Copy before taking &.
            time_t setSecs = tv->tv_sec;
            const tm *t = gmtime(&setSecs);
            rtc.setTime(t->tm_year + 1900, t->tm_mon + 1, t->tm_wday, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec);
            LOG_DEBUG_GPS("RV3028_RTC setTime %02d-%02d-%02d %02d:%02d:%02d (%ld)", t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
                          t->tm_hour, t->tm_min, t->tm_sec, printableEpoch);
        } else {
            LOG_WARN("RTC set: not found (addr 0x%02X)", rtc_found.address);
        }
#elif defined(PCF8563_RTC) || defined(PCF85063_RTC)
        if (rtc_found.address == PCF_RTC_ADDRESS) {
            PCF8xRTC rtc;
#if WIRE_INTERFACES_COUNT == 2
            TwoWire &rtcBus = *ScanI2CTwoWire::fetchI2CBus(rtc_found);
#else
            TwoWire &rtcBus = Wire;
#endif
            // tv_sec is a long, which is not time_t everywhere: on Windows
            // time_t is 64-bit while long is 32-bit. Copy before taking &.
            time_t setSecs = tv->tv_sec;
            const tm *t = gmtime(&setSecs);
            if (rtc.begin(rtcBus, PCF_RTC_ADDRESS, PCF_RTC_CHIP) && rtc.setTime(*t)) {
                LOG_DEBUG_GPS("%s setTime %02d-%02d-%02d %02d:%02d:%02d (%ld)", rtc.chipName(), t->tm_year + 1900, t->tm_mon + 1,
                              t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, printableEpoch);
            } else {
                LOG_WARN("%s set time failed", rtc.chipName());
            }
        } else {
            LOG_WARN("RTC set: not found (addr 0x%02X)", rtc_found.address);
        }
#elif defined(RX8130CE_RTC)
        if (rtc_found.address == RX8130CE_RTC) {
#ifdef MUZI_BASE
            ArtronShop_RX8130CE rtc(&Wire1);
#else
            ArtronShop_RX8130CE rtc(&Wire);
#endif
            // tv_sec is a long, which is not time_t everywhere: on Windows
            // time_t is 64-bit while long is 32-bit. Copy before taking &.
            time_t setSecs = tv->tv_sec;
            const tm *t = gmtime(&setSecs);
            if (rtc.setTime(*t)) {
                LOG_DEBUG_GPS("RX8130CE setDateTime %02d-%02d-%02d %02d:%02d:%02d (%ld)", t->tm_year + 1900, t->tm_mon + 1,
                              t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, printableEpoch);
            } else {
                LOG_WARN("RX8130CE set time failed");
            }
        }
#elif defined(YSN8900E_RTC)
        if (rtc_found.address == YSN8900E_RTC) {
            YSN8900ERTC rtc;
#if WIRE_INTERFACES_COUNT == 2
            TwoWire &rtcBus = *ScanI2CTwoWire::fetchI2CBus(rtc_found);
#else
            TwoWire &rtcBus = Wire;
#endif
            // tv_sec is a long, which is not time_t everywhere: on Windows
            // time_t is 64-bit while long is 32-bit. Copy before taking &.
            time_t setSecs = tv->tv_sec;
            const tm *t = gmtime(&setSecs);
            if (rtc.begin(rtcBus, YSN8900E_RTC) && rtc.setTime(*t)) {
                LOG_DEBUG_GPS("%s setTime %02d-%02d-%02d %02d:%02d:%02d (%ld)", rtc.chipName(), t->tm_year + 1900, t->tm_mon + 1,
                              t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, printableEpoch);
            } else {
                LOG_WARN("%s set time failed", rtc.chipName());
            }
        } else {
            LOG_WARN("RTC set: not found (addr 0x%02X)", rtc_found.address);
        }
#elif HAS_LSE
        if (stm32wlRtcAvailable()) {
            STM32RTC::getInstance().setEpoch(tv->tv_sec);
        }
#endif
        // Keep the POSIX system clock in sync on platforms that support it so that
        // any code using time() (e.g. the device-ui thread) sees the correct wall time
        // even when a hardware RTC chip is also present and handled above.
#if defined(ARCH_ESP32) || defined(ARCH_RP2040)
        settimeofday(tv, NULL);
#endif

        readFromRTC();
        onTimeSourceQualityChanged(oldQuality, currentQuality);
        return RTCSetResultSuccess;
    } else {
        return RTCSetResultNotSet; // RTC was already set with a higher quality time
    }
}

const char *RtcName(RTCQuality quality)
{
    switch (quality) {
    case RTCQualityNone:
        return "None";
    case RTCQualityDevice:
        return "Device";
    case RTCQualityFromNet:
        return "Net";
    case RTCQualityNTP:
        return "NTP";
    case RTCQualityGPS:
        return "GPS";
    default:
        return "Unknown";
    }
}

/**
 * Sets the RTC time if the provided time is of higher quality than the current RTC time.
 *
 * @param q The quality of the provided time.
 * @param t The time to potentially set the RTC to.
 * @return True if the RTC was set to the provided time, false otherwise.
 */
RTCSetResult perhapsSetRTC(RTCQuality q, const struct tm &t)
{
    /* Convert to unix time
    The Unix epoch (or Unix time or POSIX time or Unix timestamp) is the number of seconds that have elapsed since January 1, 1970
    (midnight UTC/GMT), not counting leap seconds (in ISO 8601: 1970-01-01T00:00:00Z).
    */
    // horrible hack to make mktime TZ agnostic - best practise according to
    // https://www.gnu.org/software/libc/manual/html_node/Broken_002ddown-Time.html
    time_t res = gm_mktime(&t);
    struct timeval tv;
    tv.tv_sec = res;
    tv.tv_usec = 0;
    uint32_t printableEpoch = tv.tv_sec; // Print lib only supports 32 bit but time_t can be 64 bit on some platforms
#ifdef BUILD_EPOCH
    if (tv.tv_sec < BUILD_EPOCH) {
        if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
            LOG_WARN("Ignore time (%lu) before build epoch (%lu)", printableEpoch, BUILD_EPOCH);
            lastTimeValidationWarning = millis();
        }
        return RTCSetResultInvalidTime;
    } else if ((uint64_t)tv.tv_sec > ((uint64_t)BUILD_EPOCH + FORTY_YEARS)) {
        if (Throttle::isWithinTimespanMs(lastTimeValidationWarning, TIME_VALIDATION_WARNING_INTERVAL_MS) == false) {
            // Calculate max allowed time safely to avoid overflow in logging
            uint64_t maxAllowedTime = (uint64_t)BUILD_EPOCH + FORTY_YEARS;
            uint32_t maxAllowedPrintable = (maxAllowedTime > UINT32_MAX) ? UINT32_MAX : (uint32_t)maxAllowedTime;
            LOG_WARN("Ignore time (%lu) too far in future (build epoch: %lu, max: %lu)", printableEpoch, (uint32_t)BUILD_EPOCH,
                     maxAllowedPrintable);
            lastTimeValidationWarning = millis();
        }
        return RTCSetResultInvalidTime;
    }
#endif

    // LOG_DEBUG("Got time from GPS month=%d, year=%d, unixtime=%ld", t.tm_mon, t.tm_year, tv.tv_sec);
    if (t.tm_year < 0 || t.tm_year >= 300) {
        // LOG_DEBUG("Ignore invalid GPS month=%d, year=%d, unixtime=%ld", t.tm_mon, t.tm_year, tv.tv_sec);
        return RTCSetResultInvalidTime;
    } else {
        return perhapsSetRTC(q, &tv);
    }
}

/**
 * Returns the timezone offset in seconds.
 *
 * @return The timezone offset in seconds.
 */
int32_t getTZOffset()
{
#if MESHTASTIC_EXCLUDE_TZ
    return 0;
#else
    return getTZOffsetAt(getTime(false));
#endif
}

int32_t getTZOffsetAt(time_t utc)
{
    struct tm local;
#ifdef _WIN32
    if (localtime_s(&local, &utc) != 0)
        return 0;
#else
    if (!localtime_r(&utc, &local))
        return 0;
#endif
    // Treat the local wall-clock fields as UTC; the difference to the real epoch is the TZ offset incl. DST.
    return (int32_t)difftime(gm_mktime(&local), utc);
}

/**
 * Returns the current time in seconds since the Unix epoch (January 1, 1970).
 *
 * @return The current time in seconds since the Unix epoch.
 */
uint32_t getTime(bool local)
{
    const uint32_t secs = getUtcMillis() / 1000;
    return local ? secs + getTZOffset() : secs;
}

// Split into whole billions of microseconds and the remainder: elapsedUs * rateTrimPpb in one step
// passes INT64_MAX after 214 days at the +-500000 ppb clamp, which a clock never re-anchored reaches.
static int64_t rateTrimUs(uint64_t elapsedUs)
{
    const int64_t kiloSeconds = (int64_t)(elapsedUs / 1000000000ULL);
    const int64_t remainderUs = (int64_t)(elapsedUs % 1000000000ULL);
    return kiloSeconds * rateTrimPpb + remainderUs * rateTrimPpb / 1000000000;
}

// The UTC this clock names at a monotonic instant already read, so a caller re-anchoring the clock
// at that instant cannot shift it by whatever ran between two reads of the monotonic clock.
static uint64_t utcMicrosAt(uint64_t monoUs)
{
    // Both terms are 64-bit monotonic, so the elapsed time cannot wrap - see timeStartUs.
    const uint64_t elapsedUs = monoUs - timeStartUs;
    return zeroOffsetUs + elapsedUs + rateTrimUs(elapsedUs);
}

uint64_t getUtcMicros()
{
    return utcMicrosAt(Time::getMicrosMonotonic());
}

uint64_t getUtcMillis()
{
    return getUtcMicros() / 1000;
}

void disciplineRTC(uint64_t monoUs, uint64_t utcUs)
{
    timeStartUs = monoUs;
    zeroOffsetUs = utcUs;
    lastSetFromPhoneNtpOrGps = Time::skipZero(Time::getMillis());
}

void setRTCRateTrimPpb(int32_t ppb)
{
    // Re-anchor at the current reading first, so a new trim bends the clock from now instead of jumping it
    const uint64_t nowUs = Time::getMicrosMonotonic();
    zeroOffsetUs = utcMicrosAt(nowUs); // the instant we anchor to, so preemption between the two cannot move the clock
    timeStartUs = nowUs;
    rateTrimPpb = std::max<int32_t>(-MAX_RATE_TRIM_PPB, std::min<int32_t>(MAX_RATE_TRIM_PPB, ppb));
}

int32_t getRTCRateTrimPpb()
{
    return rateTrimPpb;
}

/**
 * Returns the current time from the RTC if the quality of the time is at least minQuality.
 *
 * @param minQuality The minimum quality of the RTC time required for it to be considered valid.
 * @return The current time from the RTC if it meets the minimum quality requirement, or 0 if the time is not valid.
 */
uint32_t getValidTime(RTCQuality minQuality, bool local)
{
    return (currentQuality >= minQuality) ? getTime(local) : 0;
}

#ifdef PIO_UNIT_TESTING
void setBootRelativeTimeForUnitTest(uint32_t secondsSinceBoot)
{
    currentQuality = RTCQualityNone;
    zeroOffsetUs = 0;
    rateTrimPpb = 0;
    timeStartUs = Time::getMicrosMonotonic() - ((uint64_t)secondsSinceBoot * 1000000);
    lastSetFromPhoneNtpOrGps = 0;
    lastTimeValidationWarning = 0;
}

void clearRTCSystemTimeForTests()
{
    hasMockSystemTime = false;
    mockSystemTime = {};
}

void setRTCSystemTimeForTests(const struct timeval *tv)
{
    if (tv == NULL) {
        clearRTCSystemTimeForTests();
        return;
    }
    mockSystemTime = *tv;
    hasMockSystemTime = true;
}

void setReadFromRTCUseSystemTimeForTests(bool enabled)
{
    forceSystemTimeFallback = enabled;
}

void setRTCStalledForTests(bool stalled)
{
    rtcStalled = stalled;
}

void resetRTCStateForTests()
{
    currentQuality = RTCQualityNone;
    rtcStalled = false;
    rtcReadFailed = false;
    timeStartUs = 0;
    zeroOffsetUs = 0;
    rateTrimPpb = 0;
    lastSetFromPhoneNtpOrGps = 0;
    lastTimeValidationWarning = 0;
    setReadFromRTCUseSystemTimeForTests(false);
    clearRTCSystemTimeForTests();
}
#endif

time_t gm_mktime(const struct tm *tm)
{
#if !MESHTASTIC_EXCLUDE_TZ
    time_t result = 0;

    // First, get us to the start of tm->year, by calculating the number of days since the Unix epoch.
    int year = 1900 + tm->tm_year; // tm_year is years since 1900
    int year_minus_one = year - 1;
    int days_before_this_year = 0;
    days_before_this_year += year_minus_one * 365;
    // leap days: every 4 years, except 100s, but including 400s.
    days_before_this_year += year_minus_one / 4 - year_minus_one / 100 + year_minus_one / 400;
    // subtract from 1970-01-01 to get days since epoch
    days_before_this_year -= 719162; // (1969 * 365 + 1969 / 4 - 1969 / 100 + 1969 / 400);

    // Now, within this tm->year, compute the days *before* this tm->month starts.
    static const int days_before_month[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334}; // non-leap year
    int days_this_year_before_this_month = days_before_month[tm->tm_mon];                             // tm->tm_mon is 0..11

    // If this is a leap year, and we're past February, add a day:
    if (tm->tm_mon >= 2 && (year % 4) == 0 && ((year % 100) != 0 || (year % 400) == 0)) {
        days_this_year_before_this_month += 1;
    }

    // And within this month:
    int days_this_month_before_today = tm->tm_mday - 1; // tm->tm_mday is 1..31

    // Now combine them all together, and convert days to seconds:
    result += (days_before_this_year + days_this_year_before_this_month + days_this_month_before_today);
    result *= 86400L;

    // Finally, add in the hours, minutes, and seconds of today:
    result += tm->tm_hour * 3600;
    result += tm->tm_min * 60;
    result += tm->tm_sec;

    return result;
#else
    struct tm tmCopy = *tm;
    return mktime(&tmCopy);
#endif
}
