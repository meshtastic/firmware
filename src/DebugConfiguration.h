#pragma once

#include "configuration.h"

// Forward declarations
#if defined(DEBUG_HEAP)
class MemGet;
extern MemGet memGet;
#endif

// DEBUG LED
#ifndef LED_STATE_ON
#define LED_STATE_ON 1
#endif

// WIFI LED
#ifndef WIFI_STATE_ON
#define WIFI_STATE_ON 1
#endif

// -----------------------------------------------------------------------------
// DEBUG
// -----------------------------------------------------------------------------

#ifdef CONSOLE_MAX_BAUD
#define SERIAL_BAUD CONSOLE_MAX_BAUD
#else
#define SERIAL_BAUD 115200 // Serial debug baud rate
#endif

#define MESHTASTIC_LOG_LEVEL_DEBUG "DEBUG"
#define MESHTASTIC_LOG_LEVEL_INFO "INFO "
#define MESHTASTIC_LOG_LEVEL_WARN "WARN "
#define MESHTASTIC_LOG_LEVEL_ERROR "ERROR"
#define MESHTASTIC_LOG_LEVEL_CRIT "CRIT "
#define MESHTASTIC_LOG_LEVEL_TRACE "TRACE"
#define MESHTASTIC_LOG_LEVEL_HEAP "HEAP"

#include "SerialConsole.h"

// If defined we will include support for ARM ICE "semihosting" for a virtual
// console over the JTAG port (to replace the normal serial port)
// Note: Normally this flag is passed into the gcc commandline by platformio.ini.
// for an example see env:rak4631_dap.
// #ifndef USE_SEMIHOSTING
// #define USE_SEMIHOSTING
// #endif

#define DEBUG_PORT (*console) // Serial debug port

// LOG_TRACE costs no flash unless enabled: -DMESHTASTIC_TRACE_LOGGING(=1) turns it on, =0 forces it off.
// Default is on only for portduino (traceFilename packet traces, logoutputlevel=trace), off elsewhere.
#ifndef MESHTASTIC_TRACE_LOGGING
#ifdef ARCH_PORTDUINO
#define MESHTASTIC_TRACE_LOGGING 1
#else
#define MESHTASTIC_TRACE_LOGGING 0
#endif
#endif

// Log lines stamp the uptime with milliseconds as well as whole seconds. Portduino has always printed
// them; set this to 1 in a board's build flags to get the same resolution on device, for timing work
// that whole seconds cannot resolve.
#ifndef MESHTASTIC_LOG_MILLIS
#ifdef ARCH_PORTDUINO
#define MESHTASTIC_LOG_MILLIS 1
#else
#define MESHTASTIC_LOG_MILLIS 0
#endif
#endif

// GPS PPS discipline (tens of µs, src/gps/GPS.cpp) is timing work too, so it comes with the millisecond stamps.
// Without it the clock is set from NMEA alone, to a few ms.
#if defined(PIN_GPS_PPS) && MESHTASTIC_LOG_MILLIS
#define GPS_PPS_DISCIPLINE 1
#else
#define GPS_PPS_DISCIPLINE 0
#endif

// Set to 1 to log that level as short codes and save flash; bin/log_codes.py turns them back into text.
// CRIT and TRACE stay text.
#ifndef MESHTASTIC_LOG_CODE_DEBUG
#define MESHTASTIC_LOG_CODE_DEBUG 0
#endif
#ifndef MESHTASTIC_LOG_CODE_INFO
#define MESHTASTIC_LOG_CODE_INFO 0
#endif
#ifndef MESHTASTIC_LOG_CODE_WARN
#define MESHTASTIC_LOG_CODE_WARN 0
#endif
#ifndef MESHTASTIC_LOG_CODE_ERROR
#define MESHTASTIC_LOG_CODE_ERROR 0
#endif
// Keeps one message as text: LOG_WARN(LOG_TEXT("..."), value)
#define LOG_TEXT(format) (format)
#if MESHTASTIC_LOG_CODE_DEBUG || MESHTASTIC_LOG_CODE_INFO || MESHTASTIC_LOG_CODE_WARN || MESHTASTIC_LOG_CODE_ERROR
#include "LogCode.h" // defines LOG_CODED when the compiler has C++20
#endif
// Every route a formatted log message takes uses these, to keep a coded one on one line and end it with the version,
// which names the list that reads it. The version is added here, not stored in each message.
#ifndef LOG_CODE_VERSION
#define LOG_CODE_VERSION optstr(APP_VERSION) // the build adds "@owner/repo" when not meshtastic/firmware
#endif
#ifdef LOG_CODED
#define LOG_ONE_LINE(format, message) logcode::keepOnOneLine(format, message)
#define LOG_ADD_VERSION(format, message, size, length) logcode::addVersion(format, message, size, length, LOG_CODE_VERSION)
#define LOG_VERSION_ROOM (sizeof(" ~v") + strlen(LOG_CODE_VERSION))
#else
#define LOG_ONE_LINE(format, message) ((void)0)
#define LOG_ADD_VERSION(format, message, size, length) ((void)(length))
#define LOG_VERSION_ROOM 0
#endif

// USE_SEGGER no longer maps LOG_* to SEGGER_RTT_printf(): it has no float
// support, and a skipped %f leaves its argument on the va_list, so a later %s
// dereferences garbage and HardFaults (e.g. PacketHistory's
// "Reusing slot aged %.3fs TRACE %s"). RedirectablePrint::write() already
// mirrors every log character to RTT when USE_SEGGER is set.
#if defined(DEBUG_PORT) && !defined(DEBUG_MUTE)
#if MESHTASTIC_LOG_CODE_DEBUG && defined(LOG_CODED)
#define LOG_DEBUG(...) LOG_CODED(MESHTASTIC_LOG_LEVEL_DEBUG, 'D', __VA_ARGS__)
#else
#define LOG_DEBUG(...) DEBUG_PORT.log(MESHTASTIC_LOG_LEVEL_DEBUG, __VA_ARGS__)
#endif
#if MESHTASTIC_LOG_CODE_INFO && defined(LOG_CODED)
#define LOG_INFO(...) LOG_CODED(MESHTASTIC_LOG_LEVEL_INFO, 'I', __VA_ARGS__)
#else
#define LOG_INFO(...) DEBUG_PORT.log(MESHTASTIC_LOG_LEVEL_INFO, __VA_ARGS__)
#endif
#if MESHTASTIC_LOG_CODE_WARN && defined(LOG_CODED)
#define LOG_WARN(...) LOG_CODED(MESHTASTIC_LOG_LEVEL_WARN, 'W', __VA_ARGS__)
#else
#define LOG_WARN(...) DEBUG_PORT.log(MESHTASTIC_LOG_LEVEL_WARN, __VA_ARGS__)
#endif
#if MESHTASTIC_LOG_CODE_ERROR && defined(LOG_CODED)
#define LOG_ERROR(...) LOG_CODED(MESHTASTIC_LOG_LEVEL_ERROR, 'E', __VA_ARGS__)
#else
#define LOG_ERROR(...) DEBUG_PORT.log(MESHTASTIC_LOG_LEVEL_ERROR, __VA_ARGS__)
#endif
#define LOG_CRIT(...) DEBUG_PORT.log(MESHTASTIC_LOG_LEVEL_CRIT, __VA_ARGS__)
#if MESHTASTIC_TRACE_LOGGING
#define LOG_TRACE(...) DEBUG_PORT.log(MESHTASTIC_LOG_LEVEL_TRACE, __VA_ARGS__)
#else
#define LOG_TRACE(...)
#endif
#else
#define LOG_DEBUG(...)
#define LOG_INFO(...)
#define LOG_WARN(...)
#define LOG_ERROR(...)
#define LOG_CRIT(...)
#define LOG_TRACE(...)
#endif

// RADIO_DEBUG=1 enables verbose LoRa radio diagnostics: chip bring-up detail (TCXO/RF-switch probing,
// pin and current-limit lines) and per-event driver chatter (standby, sleep, AGC reset, per-RX
// frequency-offset reads, Tx delay). Costs no flash when off, which keeps console I/O off the radio
// path on platforms where a log line is expensive. Packet lines and LOG_WARN/LOG_ERROR stay on.
#ifndef RADIO_DEBUG
#define RADIO_DEBUG 0
#endif
#if RADIO_DEBUG
#define LOG_DEBUG_RADIO(...) LOG_DEBUG(__VA_ARGS__)
#else
#define LOG_DEBUG_RADIO(...) ((void)0)
#endif

// INPUT_DEBUG=1 logs every input event: button presses and holds, rotary and trackball motion,
// touch taps and swipes, keypad keys, and the events the screen and modules receive. Off by default
// because it floods the console and puts typed keystrokes in the log.
#ifndef INPUT_DEBUG
#define INPUT_DEBUG 0
#endif
#if INPUT_DEBUG
#define LOG_INPUT(...) LOG_DEBUG(__VA_ARGS__)
#else
#define LOG_INPUT(...) ((void)0)
#endif

#if defined(DEBUG_HEAP)
#define LOG_HEAP(...) DEBUG_PORT.log(MESHTASTIC_LOG_LEVEL_HEAP, __VA_ARGS__)

// Macro-based heap debugging
#define DEBUG_HEAP_BEFORE auto heapBefore = memGet.getFreeHeap();
#define DEBUG_HEAP_AFTER(context, ptr)                                                                                           \
    do {                                                                                                                         \
        auto heapAfter = memGet.getFreeHeap();                                                                                   \
        if (heapBefore != heapAfter) {                                                                                           \
            LOG_HEAP("Alloc in %s pointer 0x%x, size: %u, free: %u", context, ptr, heapBefore - heapAfter, heapAfter);           \
        }                                                                                                                        \
    } while (0)

#else
#define LOG_HEAP(...)
#define DEBUG_HEAP_BEFORE
#define DEBUG_HEAP_AFTER(context, ptr)
#endif

/// A C wrapper for LOG_DEBUG that can be used from arduino C libs that don't know about C++ or meshtastic
extern "C" void logLegacy(const char *level, const char *fmt, ...);

#define SYSLOG_NILVALUE "-"

#define SYSLOG_CRIT 2  /* critical conditions */
#define SYSLOG_ERR 3   /* error conditions */
#define SYSLOG_WARN 4  /* warning conditions */
#define SYSLOG_INFO 6  /* informational */
#define SYSLOG_DEBUG 7 /* debug-level messages */
// trace does not go out to syslog (yet?)

#define LOG_PRIMASK 0x07 /* mask to extract priority part (internal) */
                         /* extract priority */
#define LOG_PRI(p) ((p) & LOG_PRIMASK)
#define LOG_MAKEPRI(fac, pri) (((fac) << 3) | (pri))

/* facility codes */
#define LOGLEVEL_KERN (0 << 3)      /* kernel messages */
#define LOGLEVEL_USER (1 << 3)      /* random user-level messages */
#define LOGLEVEL_MAIL (2 << 3)      /* mail system */
#define LOGLEVEL_DAEMON (3 << 3)    /* system daemons */
#define LOGLEVEL_AUTH (4 << 3)      /* security/authorization messages */
#define LOGLEVEL_SYSLOG (5 << 3)    /* messages generated internally by syslogd */
#define LOGLEVEL_LPR (6 << 3)       /* line printer subsystem */
#define LOGLEVEL_NEWS (7 << 3)      /* network news subsystem */
#define LOGLEVEL_UUCP (8 << 3)      /* UUCP subsystem */
#define LOGLEVEL_CRON (9 << 3)      /* clock daemon */
#define LOGLEVEL_AUTHPRIV (10 << 3) /* security/authorization messages (private) */
#define LOGLEVEL_FTP (11 << 3)      /* ftp daemon */

/* other codes through 15 reserved for system use */
#define LOGLEVEL_LOCAL0 (16 << 3) /* reserved for local use */
#define LOGLEVEL_LOCAL1 (17 << 3) /* reserved for local use */
#define LOGLEVEL_LOCAL2 (18 << 3) /* reserved for local use */
#define LOGLEVEL_LOCAL3 (19 << 3) /* reserved for local use */
#define LOGLEVEL_LOCAL4 (20 << 3) /* reserved for local use */
#define LOGLEVEL_LOCAL5 (21 << 3) /* reserved for local use */
#define LOGLEVEL_LOCAL6 (22 << 3) /* reserved for local use */
#define LOGLEVEL_LOCAL7 (23 << 3) /* reserved for local use */

#define LOG_NFACILITIES 24 /* current number of facilities */
#define LOG_FACMASK 0x03f8 /* mask to extract facility part */
                           /* facility of pri */
#define LOG_FAC(p) (((p) & LOG_FACMASK) >> 3)

#define LOG_MASK(pri) (1 << (pri))             /* mask for one priority */
#define LOG_UPTO(pri) ((1 << ((pri) + 1)) - 1) /* all priorities through pri */

// -----------------------------------------------------------------------------
// AXP192 (Rev1-specific options)
// -----------------------------------------------------------------------------

#define GPS_POWER_CTRL_CH 3
#define LORA_POWER_CTRL_CH 2

// Default Bluetooth PIN
#define defaultBLEPin 123456

#if HAS_ETHERNET && defined(USE_ARDUINO_ETHERNET)
#include <Ethernet.h> // arduino-libraries/Ethernet - supports W5500 auto-detect
#elif HAS_ETHERNET && defined(USE_CH390D)
#include <ESP32_CH390.h>
#elif HAS_ETHERNET && !defined(USE_WS5500)
#include <RAK13800_W5100S.h>
#endif // HAS_ETHERNET

#if HAS_ETHERNET && defined(ARCH_ESP32)
#include <ETH.h>
#endif // HAS_ETHERNET

#if HAS_WIFI
#include <WiFi.h>
#endif // HAS_WIFI

#if HAS_NETWORKING

namespace meshtastic
{
class Syslog
{
  private:
    UDP *_client;
    IPAddress _ip;
    const char *_server;
    uint16_t _port;
    const char *_deviceHostname;
    const char *_appName;
    uint16_t _priDefault;
    uint8_t _priMask = 0xff;
    bool _enabled = false;

    bool _sendLog(uint16_t pri, const char *appName, const char *message);

  public:
    explicit Syslog(UDP &client);

    Syslog &server(const char *server, uint16_t port);
    Syslog &server(IPAddress ip, uint16_t port);
    Syslog &deviceHostname(const char *deviceHostname);
    Syslog &appName(const char *appName);
    Syslog &defaultPriority(uint16_t pri = LOGLEVEL_KERN);
    Syslog &logMask(uint8_t priMask);

    void enable();
    void disable();
    bool isEnabled();

    bool vlogf(uint16_t pri, const char *fmt, va_list args) __attribute__((format(printf, 3, 0)));
    bool vlogf(uint16_t pri, const char *appName, const char *fmt, va_list args) __attribute__((format(printf, 3, 0)));
};

}; // namespace meshtastic

#endif // HAS_NETWORKING
