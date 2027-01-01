#pragma once

// Compile-time log codes: a format string becomes "~xxxxxx" and its specifiers, so the text stays out of the image.
// Needs no firmware headers, so bin/test_log_codes.py can compile it on the host.

#if defined(__cpp_nontype_template_args) && __cpp_nontype_template_args >= 201911L

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <utility>

namespace logcode
{

// FNV-1a of "<level letter>|<format>". bin/log_codes.py must match it; changing it breaks every released list.
constexpr uint32_t hash(char level, const char *s)
{
    uint32_t h = 2166136261u;
    h = (h ^ (uint8_t)level) * 16777619u;
    h = (h ^ (uint8_t)'|') * 16777619u;
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

constexpr bool isSpecifierBody(char c)
{
    for (const char *p = "-+ #0123456789.*'hljztLq"; *p; p++)
        if (c == *p)
            return true;
    return false;
}

/// Length of the printf specifier starting at the '%' in p, "%%" included.
constexpr size_t specifierLength(const char *p)
{
    size_t n = 1;
    while (p[n] && isSpecifierBody(p[n]))
        n++;
    return p[n] ? n + 1 : n;
}

/// Length of a leading "[Tag] " that RedirectablePrint::vprintf() prints in place of the thread name, else 0.
constexpr size_t tagLength(const char *s)
{
    if (s[0] != '[')
        return 0;
    for (size_t i = 1; i < 24 && s[i] && s[i] != '%'; i++)
        if (s[i] == ']')
            return s[i + 1] == ' ' ? i + 2 : 0;
    return 0;
}

/// Whether a format, as the logger gets it, is a coded one: "~", six of the alphabet ending in 0-3, then a space
/// or the end. Text that only starts with "~" is left alone.
__attribute__((noinline)) inline bool isCoded(const char *format)
{
    const char *p = format + tagLength(format);
    if (*p != '~')
        return false;
    int i = 1;
    while (i < 6 && (isalnum(static_cast<unsigned char>(p[i])) || p[i] == '-' || p[i] == '_'))
        i++;
    return i == 6 && p[6] >= '0' && p[6] <= '3' && (p[7] == ' ' || p[7] == '\n' || p[7] == '\0');
}

/// A coded message holds no text of its own, so a line break before its end came from a value: 0x1E stands for it.
/// A 0x1E or a carriage return already in a value becomes "#", as the console prints them.
inline void keepOnOneLine(const char *format, char *message)
{
    if (!isCoded(format))
        return;
    for (; *message; message++)
        if (*message == 0x1E || *message == '\r')
            *message = '#';
        else if (*message == '\n' && message[1])
            *message = 0x1E;
}

/// Ends a coded message with " ~v<version>", ahead of its line end, cutting it if that is what it takes. length is
/// what vsnprintf() returned. "~V" marks a message that lost text: what is left of a number can look whole.
__attribute__((noinline)) inline void addVersion(const char *format, char *message, size_t size, int length, const char *version)
{
    if (!isCoded(format))
        return;
    size_t len = strlen(message);
    const bool newline = len && message[len - 1] == '\n';
    len -= newline;
    bool cut = static_cast<int>(len) + 1 < length;     // the length counts the line end
    const size_t tail = strlen(version) + 3 + newline; // " ~v", the version and the line end
    if (tail >= size)
        return; // a version too long for the buffer is left off rather than written outside it
    if (len + tail >= size) {
        len = size - tail - 1;
        cut = true;
    }
    snprintf(message + len, size - len, " ~%c%s%s", cut ? 'V' : 'v', version, newline ? "\n" : "");
}

/// Writes the coded form of fmt to out (when not null) and returns its size, terminator included.
constexpr size_t encode(char level, const char *fmt, char *out)
{
    size_t n = 0;
    auto put = [&](char c) {
        if (out)
            out[n] = c;
        n++;
    };

    const char *p = fmt;
    for (size_t tag = tagLength(fmt); tag > 0; tag--)
        put(*p++);

    put('~');
    uint32_t h = hash(level, fmt);
    for (int i = 0; i < 6; i++, h >>= 6)
        put("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_"[h & 63]);

    while (*p) {
        if (*p != '%') {
            p++;
            continue;
        }
        const size_t len = specifierLength(p);
        const char conversion = p[len - 1];
        if (len > 1 && conversion != '%') {
            put(' ');
            if (conversion == 's')
                put('"');
            for (size_t i = 0; i < len; i++)
                put(p[i]);
            if (conversion == 's')
                put('"');
        }
        p += len;
    }
    put('\0');
    return n;
}

template <size_t N> struct Chars {
    char c[N];
};

/// A format string as a template argument. N only has to be large enough.
template <size_t N> struct Text {
    char c[N]{};
    constexpr explicit Text(const char *s)
    {
        for (size_t i = 0; i + 1 < N && s[i]; i++)
            c[i] = s[i];
    }
};

constexpr size_t length(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

template <char Level, char... C> constexpr auto build()
{
    constexpr char fmt[] = {C..., '\0'};
    Chars<encode(Level, fmt, nullptr)> out{};
    encode(Level, fmt, out.c);
    return out;
}

// One object for each level and message however many places log it. Its symbol name spells out both,
// which is how bin/log_codes.py lists the messages of an image.
template <char Level, char... C> struct Msg {
    static constexpr auto value = build<Level, C...>();
};

template <char Level, Text F, size_t... I> constexpr const char *lookup(std::index_sequence<I...>)
{
    return Msg<Level, F.c[I]...>::value.c;
}

/// The coded string for a literal; anything else is returned as it came.
template <bool Literal, char Level, Text F> __attribute__((always_inline)) inline const char *pick(const char *fmt)
{
    if constexpr (Literal)
        return lookup<Level, F>(std::make_index_sequence<length(F.c)>{});
    else
        return fmt;
}

/// Calls port.log(). -Wformat-security reports a coded format with no values; the macro's dead branch checks the literal.
template <class Port, class... Args>
__attribute__((always_inline)) inline void forward(Port &port, const char *level, const char *format, Args... args)
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-security"
    port.log(level, format, args...);
#pragma GCC diagnostic pop
}

} // namespace logcode

// Only a literal is coded: spelled with a leading quote and a constant ("..." + n at run time is not).
#define LOG_CODE_FORMAT(letter, fmt)                                                                                             \
    logcode::pick<(#fmt[0] == '"') && __builtin_constant_p(fmt), letter,                                                         \
                  logcode::Text<sizeof(#fmt)>(__builtin_constant_p(fmt) ? (fmt) : "")>(fmt)

// Logs through DEBUG_PORT with a coded format. The "if (false)" call is there for the compiler's format check, which
// GCC skips in the unused arm of "?:".
#define LOG_CODED(...) LOG_CODED_(__VA_ARGS__)
#define LOG_CODED_(level, letter, fmt, ...)                                                                                      \
    __extension__({                                                                                                              \
        if (false)                                                                                                               \
            DEBUG_PORT.log(level, fmt, ##__VA_ARGS__);                                                                           \
        logcode::forward(DEBUG_PORT, level, LOG_CODE_FORMAT(letter, fmt), ##__VA_ARGS__);                                        \
    })

#endif
