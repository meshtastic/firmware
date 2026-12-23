#!/usr/bin/env python3

"""Tests for bin/log_codes.py against src/LogCode.h: python3 bin/test_log_codes.py"""

import ast
import csv
import io
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "bin"))

import log_codes  # noqa: E402
import readprops  # noqa: E402

# Logs each message once. Built with -DCODED it sends the coded format, without it the text.
# The line header is shaped like the firmware's, since a code is only read where the device puts one.
PROGRAM = r"""
#include "LogCode.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>

#define VERSION "2.8.4.1555946"

struct Console {
    void log(const char *level, const char *format, ...) __attribute__((format(printf, 3, 4)))
    {
        char line[512], message[512];
        snprintf(line, sizeof(line), "%s\n", format);
        va_list args;
        va_start(args, format);
        const int length = vsnprintf(message, sizeof(message), line, args);
        va_end(args);
#ifdef CODED
        logcode::keepOnOneLine(line, message);
        logcode::addVersion(line, message, sizeof(message), length, VERSION);
#endif
        printf("%s | ??:??:?? 1 %s", level, message);
    }
} console;
#define DEBUG_PORT console

constexpr const char *levelName(char letter)
{
    return letter == 'D' ? "DEBUG" : letter == 'I' ? "INFO " : letter == 'W' ? "WARN " : "ERROR";
}

#ifdef CODED
#define LOG(letter, ...) LOG_CODED(levelName(letter), letter, __VA_ARGS__)
#else
#define LOG(letter, fmt, ...) DEBUG_PORT.log(levelName(letter), fmt, ##__VA_ARGS__)
#endif
#define MACRO_FORMAT "from a macro %d"

// Its destructor's name is in the debug information, and looks like a code.
struct SX1262 {
    virtual ~SX1262() {}
} radio;

template <class T> void fromTemplate(T value)
{
    LOG('D', "template value %d", static_cast<int>(value));
}

int main(int argc, char **)
{
    LOG('I', "Sideband channel %s is on slot %u, not its default slot %u (SF%u)", "MediumSlow", 48u, 52u, 10u);
    LOG('I', "no values at all");
    LOG('D', "from=0x%08x id=0x%x %X %o", 0xabcu, 0u, 255u, 8u);
    LOG('D', "signed %d %i %+d [%6d] [%-6d] [%06d]", -5, 7, 3, 42, 42, 42);
    LOG('W', "pri %" PRIu32 " %" PRId64 " %zu %lld", static_cast<uint32_t>(7), static_cast<int64_t>(-9),
        static_cast<size_t>(3), 1234567890123ll);
    LOG('E', "float %.2f %8.3f %g %e", 1.5, -2.25, 1e-07, 12345.678);
    LOG('I', "chars %c%c%c end", 'a', ' ', '"');
    LOG('I', "100%% of %.*s and %*d|", 3, "abcdef", 4, 9);
    LOG('I', "padded [%-6s] [%6s]", "ab", "cd");
    LOG('W', "quoted '%s' then %s", "say \"hi\" ~abcdef 5", "");
    LOG('W', "[TM] drop %u of %s", 2u, "[x] y");
    LOG('E', "pointer %p", static_cast<const void *>(&argc));
    LOG('E', "trailing newline\n");
    LOG('D', "non-ASCII \xc2\xb5s %d\xc2\xb0", 4);
    fromTemplate(1);
    fromTemplate(2u);
    LOG('I', argc > 5 ? "chosen %d" : "at run time %d", 1);
    LOG('I', "skipped at run time: %d left" + (argc + 20), 2);
    LOG('I', "skipped when built: %d kept" + 20, 3);
    LOG('I', ("in parentheses %d"), 4);
    LOG('I', MACRO_FORMAT, 5);
    LOG('D', "left [%*d] [% d] [% 5d] [%+.2f] [%#x] [%c]", -5, 3, 42, 7, 2.5, 255u, 'x');
    LOG('I', "text %s then %d", "two\nlines, \"quoted\"\n\nand a gap", 6);
    LOG('I', "one break [%s] ends in one [%s] char [%c]", "a\nb", "c\n", '\n');
    LOG('I', "[%*c] [%-*c] %d %c", 3, 'B', 3, 'C', 7, 'z');
    LOG('I', "forged %s", "x\nINFO  | ??:??:?? 1 ~ukobk1 \"y\" 1 2 3");
    LOG('I', "%s", "~not a code\nbut a value");
    LOG('W', "first line\nsecond line %d", 7);
    LOG('I', "[\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5\xc2\xb5] too long %d", 8);
}
"""

# Flags a firmware build could use that the coded calls must stay quiet under.
STRICT = ["-Wformat", "-Wformat-security", "-Werror=format", "-Werror=format-security"]


def run(*argv):
    """Run log_codes.py in-process and return (status, stdout, stderr)."""
    out, err = io.StringIO(), io.StringIO()
    out.reconfigure = lambda **_: None
    with redirect_stdout(out), redirect_stderr(err):
        status = log_codes.main([str(a) for a in argv])
    return status, out.getvalue(), err.getvalue()


def rows_for(*messages):
    rows = {}
    for level, fmt in messages:
        code = log_codes.code_of(level, fmt)
        rows[code] = {"code": code, "level": level, "format": fmt, "source": ""}
    return rows


def coded(level, fmt, values=""):
    return f"~{log_codes.code_of(level, fmt)}{values}"


HEADER = "INFO  | ??:??:?? 1 [Router] "
ETH_FORMAT = "ETH API: %s %s%s%s (from %s)"


def compile_program(directory, name, source, flags):
    path = directory / f"{name}.cpp"
    path.write_text(source)
    return subprocess.run(
        ["g++", "-std=gnu++20", "-Os", "-g", "-I", str(ROOT / "src"), str(path)]
        + flags
        + ["-o", str(directory / name)],
        capture_output=True,
        text=True,
    )


def hook_calls():
    """The names bin/platformio-custom.py's post-link function calls, read from its source."""
    tree = ast.parse((ROOT / "bin" / "platformio-custom.py").read_text())
    function = next(n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name == "list_log_codes")
    return {n.func.id for n in ast.walk(function) if isinstance(n, ast.Call) and isinstance(n.func, ast.Name)}


def hook_target():
    """What bin/platformio-custom.py runs that function after, or None if nothing registers it."""
    tree = ast.parse((ROOT / "bin" / "platformio-custom.py").read_text())
    for call in (n for n in ast.walk(tree) if isinstance(n, ast.Call)):
        if ast.unparse(call.func) == "env.AddPostAction" and ast.unparse(call.args[1]) == "list_log_codes":
            return ast.literal_eval(call.args[0])
    return None


def image_of(*messages, codes=None):
    """Bytes standing for an ELF: a symbol name per message, and the coded strings the image would hold."""
    data = b""
    for level, fmt in messages:
        chars = "".join(f"Lc{byte}E" for byte in fmt.encode())
        data += f"_ZN7logcode3MsgILc{ord(level)}EJ{chars}EE5valueE\0".encode()
    for level, fmt in messages if codes is None else codes:
        data += coded(level, fmt).encode() + b"\0"
    return data


class DecodeTest(unittest.TestCase):
    def setUp(self):
        self.rows = rows_for(
            ("I", "heard %s at %d dB"),
            ("W", "[TM] %u dropped"),
            ("I", "idle"),
            ("I", "got %s"),
            ("I", "%s/%s"),
        )
        self.idle = coded("I", "idle")

    def decode(self, line):
        return log_codes.decode_line(line, self.rows)

    def assertUnchanged(self, line):
        self.assertEqual(self.decode(line), line)

    def test_matches_the_plan_example_and_the_device(self):
        fmt = "Sideband channel %s is on slot %u, not its default slot %u (SF%u)"
        self.assertEqual(log_codes.code_of("I", fmt), "ukobk1")

    def test_level_is_part_of_the_code(self):
        self.assertNotEqual(
            log_codes.code_of("I", "idle"), log_codes.code_of("W", "idle")
        )

    def test_ordinary_lines_pass_through(self):
        self.assertUnchanged(f"{HEADER}plain ~ text 5\r\n")

    def test_every_prefix_the_device_prints_is_accepted(self):
        for prefix in (
            "",
            "[TM] ",
            HEADER,
            "INFO  | 12:00:00 5.123 [heap 999] [InkHUD Steps] ",
            "\x1b[0m\x1b[32mINFO  \x1b[0m| ??:??:?? 1 [Router] \x1b[32m",
        ):
            self.assertEqual(self.decode(f"{prefix}{self.idle}\n"), f"{prefix}idle\n")

    def test_codes_are_read_only_at_the_start_of_a_message(self):
        for text in ("node said ", "000. 7e ", "[a] [b] ", "x"):
            self.assertUnchanged(f"{HEADER}{text}{self.idle}\n")

    def test_level_in_the_prefix_must_match(self):
        for level in ("DEBUG", "WARN ", "ERROR", "CRIT ", "TRACE", "HEAP "):
            self.assertUnchanged(f"{level} | ??:??:?? 1 [Router] {self.idle}\n")

    def test_tag_printed_before_the_colour_is_not_doubled(self):
        line = f'[TM] \x1b[33m{coded("W", "[TM] %u dropped", " 3")}'
        self.assertEqual(self.decode(line), "[TM] \x1b[33m3 dropped")

    def test_unknown_code_keeps_its_values(self):
        self.assertUnchanged('[Router] ~zzzzz3 "a" 5\n')

    def test_values_that_do_not_fit_are_reported_not_guessed(self):
        for values in (' "abc" x', ' "abc" ', ""):
            message = coded("I", "heard %s at %d dB", values)
            self.assertEqual(
                self.decode(message + "\n"),
                f"{message} [log_codes: values do not fit 'heard %s at %d dB']\n",
            )

    def test_a_message_whose_value_is_not_closed_is_incomplete(self):
        for fmt, values in (
            ("got %s", ' "two'),
            ("got %s", ' "cut" short'),
            ("heard %s at %d dB", ' "abc'),
            ("%s/%s", ' "a" "b'),
        ):
            message = HEADER + coded("I", fmt, values)
            self.assertEqual(
                self.decode(message + "\r\n"),
                f"{message} [log_codes: message is incomplete: {fmt!r}]\r\n",
            )

    def test_a_second_code_on_a_line_is_not_decoded(self):
        line = f'{coded("I", "heard %s at %d dB")} "a" -3 {self.idle}'
        self.assertIn(line + " [log_codes: values do not fit", self.decode(line))

    def test_text_values_may_hold_quotes_tildes_and_spaces(self):
        name = 'Bob "the ~one" ~abcdef 2'
        line = coded("I", "heard %s at %d dB", f' "{name}" 7')
        self.assertEqual(self.decode(line), f"heard {name} at 7 dB")

    def test_a_valid_code_inside_a_quoted_value_is_text(self):
        for name in (f'a" 5 {self.idle} "b', f'x" {self.idle}'):
            line = coded("I", "heard %s at %d dB", f' "{name}" 7')
            self.assertEqual(self.decode(line), f"heard {name} at 7 dB")

    def test_a_final_text_value_runs_to_the_last_quote(self):
        for name in (f'hi" {self.idle}', 'a" "b', f'" {coded("I", "got %s")} "z'):
            line = f'{HEADER}{coded("I", "got %s")} "{name}"\r\n'
            self.assertEqual(self.decode(line), f"{HEADER}got {name}\r\n")

    def test_values_that_split_two_ways_are_left_raw(self):
        line = coded("I", "%s/%s", ' "A" "" "B"')
        self.assertEqual(
            self.decode(line + "\n"),
            f"{line} [log_codes: values are ambiguous for '%s/%s']\n",
        )
        self.assertEqual(self.decode(coded("I", "%s/%s", ' "say "x"" "y"')), 'say "x"/y')

    def test_cut_off_code_passes_through(self):
        self.assertUnchanged(self.idle[:4] + "\n")

    def test_lost_line_end_leaves_the_line_as_it_is(self):
        cut = coded("I", "heard %s at %d dB", ' "ab')
        line = f"{cut}INFO  | ??:??:?? 2 [Router] {self.idle}"
        self.assertEqual(
            self.decode(line + "\n"),
            f"{line} [log_codes: message is incomplete: 'heard %s at %d dB']\n",
        )

    def test_0x1e_in_a_value_is_a_line_break(self):
        line = f'\x1b[32m{HEADER}{coded("I", "heard %s at %d dB")} "two\x1elines\x1e" 7\r\n'
        self.assertEqual(
            self.decode(line), f"\x1b[32m{HEADER}heard two\r\nlines\r\n at 7 dB\r\n"
        )
        line = f'{HEADER}{coded("I", "got %s")} "a\x1eb"\n'
        self.assertEqual(self.decode(line), f"{HEADER}got a\nb\n")

    def test_0x1e_outside_a_decoded_value_is_left(self):
        for line in (f"{HEADER}plain\x1etext\n", f'{HEADER}~zzzzz3 "a\x1eb"\n'):
            self.assertEqual(self.decode(line), line)

    def test_a_forged_line_after_a_break_stays_part_of_the_value(self):
        value = f"x\x1eINFO  | ??:??:?? 1 [Router] {self.idle}"
        line = f'{HEADER}{coded("I", "got %s")} "{value}"\n'
        self.assertEqual(
            self.decode(line), f"{HEADER}got x\nINFO  | ??:??:?? 1 [Router] {self.idle}\n"
        )

    def test_numbers_must_look_like_what_printf_wrote(self):
        good = {
            "%f": ["1.500000", "-2", "inf", "-nan"],
            "%.2e": ["1.50e+03"],
            "%g": ["1e-07", "0.5"],
            "%08x": ["00000abc", "123456789"],
            "%08.2f": ["-0002.50", "     inf"],
            "%6d": ["    42", "1234567"],
            "%-6d|": ["42    |"],
            "% d": [" 5", "-5"],
        }
        bad = {
            "%f": ["deadbeef", "0x1p3", "1a"],
            "%.2e": ["1.50"],
            "%08x": ["00", "abc"],
            "%6d": ["42", "  42"],
            "% d": ["5"],
        }
        for fmt, values in good.items():
            rows = rows_for(("I", fmt))
            for value in values:
                line = coded("I", fmt, " " + value.rstrip("|"))
                self.assertEqual(
                    log_codes.decode_line(line, rows), value, f"{fmt} {value!r}"
                )
        for fmt, values in bad.items():
            rows = rows_for(("I", fmt))
            for value in values:
                line = coded("I", fmt, " " + value)
                self.assertIn(
                    "values do not fit", log_codes.decode_line(line, rows), f"{fmt} {value!r}"
                )

    def test_a_negative_star_width_pads_on_the_right(self):
        rows = rows_for(("I", "[%*d]"), ("I", "%*d then %d"))
        for fmt, values, text in (
            ("[%*d]", " 9   ", "[9   ]"),
            ("[%*d]", "    9", "[   9]"),
            ("%*d then %d", " 9    4", "9    then 4"),
            ("%*d then %d", "    9 4", "   9 then 4"),
        ):
            line = coded("I", fmt, values)
            self.assertEqual(log_codes.decode_line(line, rows), text, values)

    def test_a_character_of_given_width_leaves_the_space_before_the_next_value(self):
        for fmt, values, sent in (
            ("[%*c] %d", (1, "A", 7), " A 7"),
            ("[%*c] %d", (3, "A", 7), "   A 7"),
            ("[%-*c] %d", (3, "A", 7), " A   7"),
            ("[%*c] %d", (-3, "A", 7), " A   7"),
            ("[%*c]", (-3, "A"), " A  "),
        ):
            line = coded("I", fmt, sent)
            self.assertEqual(log_codes.decode_line(line, rows_for(("I", fmt))), fmt % values, values)

    def test_star_widths_that_pad_either_way_are_ambiguous(self):
        # "A" padded right then "7" padded left, or "A" alone then "7" with more padding: printf gives both.
        for fmt, sent in (("%*c %*d", " A      7"), ("[%*c] [%*c] %s", ' A   B "c"')):
            line = coded("I", fmt, sent)
            self.assertIn("values are ambiguous", log_codes.decode_line(line, rows_for(("I", fmt))), sent)

    def test_a_message_marked_as_cut_is_left_raw(self):
        fmt = "%s %u"
        rows = rows_for(("I", fmt))
        line = HEADER + coded("I", fmt, ' "a" 12') + " ~V2.8.4.1555946"
        self.assertEqual(
            log_codes.decode_line(line + "\n", rows), f"{line} [log_codes: message is incomplete: '{fmt}']\n"
        )
        self.assertEqual(log_codes.decode_line(line.replace("~V", "~v"), rows), HEADER + "a 12")
        text = "INFO  | ??:??:?? 1 said ~V2.8.4\n"
        self.assertEqual(log_codes.decode_line(text, rows, {}, set()), text)

    def test_the_devices_own_syslog_header_is_read(self):
        rows = rows_for(("I", "heard %d"), ("I", "[TM] dropped"))
        message = coded("I", "heard %d", " 5")
        for header in ("<134>1 - Meshtastic_1a2b Router - - - \ufeff[12]: ", "<6>1 - my node Meshtastic - - -  [0]: "):
            line = f"{header}{message} ~v2.8.4.1555946\n"
            self.assertEqual(log_codes.decode_line(line, rows), f"{header}heard 5\n")
        # A header a server puts in front, and one that is only part of a value, are not the device's.
        for prefix in ("Dec 22 12:00:00 host <134>1 - n a - - - \ufeff[12]: ", "<134>1 - n a - - - "):
            self.assertEqual(log_codes.decode_line(prefix + message, rows), prefix + message)

    def test_a_peer_log_of_dmshell_is_read(self):
        rows = rows_for(("I", "heard %d"), ("W", "[TM] %u dropped"))
        stamp = "2026-12-22 20:39:11.042 node_time=1797950351 "
        info, warn = coded("I", "heard %d", " 5"), coded("W", "[TM] %u dropped", " 3")
        for line, text in (
            (f"INFO  Router {info}", "INFO  Router heard 5"),
            (f"INFO  - {info}", "INFO  - heard 5"),
            (f"WARN  Router [TM] {warn}", "WARN  Router [TM] 3 dropped"),
        ):
            self.assertEqual(log_codes.decode_line(f"{stamp}{line} ~v2.8.4\n", rows), f"{stamp}{text}\n")
        # The wrong level, a code further on in the text, and a source with no such stamp before it.
        for line in (f"{stamp}DEBUG Router {info}\n", f"{stamp}INFO  Router got {info}\n", f"INFO  Router {info}\n"):
            self.assertEqual(log_codes.decode_line(line, rows), line)

    def test_a_syslog_severity_must_match_the_level(self):
        rows = rows_for(("I", "heard %d"))
        message = coded("I", "heard %d", " 5")
        self.assertEqual(log_codes.decode_line(f"<134>1 - n a - - -  [12]: {message}", rows), "<134>1 - n a - - -  [12]: heard 5")
        for pri in (131, 135, 132):  # ERROR, DEBUG and WARN severities
            line = f"<{pri}>1 - n a - - -  [12]: {message}"
            self.assertEqual(log_codes.decode_line(line, rows), line)

    def test_tag_length_is_measured_in_bytes(self):
        self.assertEqual(log_codes.tag_of("[" + "a" * 22 + "] x"), "[" + "a" * 22 + "] ")
        self.assertEqual(log_codes.tag_of("[" + "a" * 23 + "] x"), "")
        self.assertEqual(log_codes.tag_of("[" + "\u00b5" * 11 + "] x"), "[" + "\u00b5" * 11 + "] ")
        fmt = "[" + "\u00b5" * 12 + "] %d"
        line = coded("I", fmt, " 3")
        self.assertEqual(
            log_codes.decode_line(line, rows_for(("I", fmt))), fmt % 3
        )


class StreamTest(unittest.TestCase):
    """The decode command over a serial capture of coded and plain lines."""

    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir)

    def test_mixed_stream(self):
        heard = coded("I", "heard %s at %d dB", ' "a b" -3')
        log_codes.write_list(
            rows_for(("I", "heard %s at %d dB"), ("D", "idle")), self.dir / "l.csv"
        )
        # The line end is inside the colour, so the reset opens the next line.
        head, reset = "| 00:00:01 1 [Router] \x1b[32m", "\x1b[0m"
        capture = (
            f"INFO  {head}{heard}\n{reset}"
            f"DEBUG {head}plain text 5%\n{reset}"
            f"DEBUG {head}{coded('D', 'idle')}\n{reset}"
            f"DEBUG {head}~zzzzz3 4\n{reset}"
            "\xff boot noise\n"
            f'INFO  {head}{coded("I", "heard %s at %d dB", " " + chr(34) + "cut")}\n'
        )
        log = self.dir / "capture.log"
        log.write_bytes(capture.encode("utf-8", "surrogateescape"))

        result = subprocess.run(
            [sys.executable, ROOT / "bin" / "log_codes.py", "decode"]
            + [self.dir / "l.csv"],
            input=log.read_bytes(),
            capture_output=True,
            check=True,
        )
        lines = result.stdout.decode().split("\n")

        self.assertIn("\x1b[32mheard a b at -3 dB", lines[0])
        self.assertIn("plain text 5%", lines[1])
        self.assertIn("\x1b[32midle", lines[2])
        self.assertIn("\x1b[32m~zzzzz3 4", lines[3])
        self.assertIn("boot noise", lines[4])
        self.assertIn('"cut', lines[5])
        self.assertIn("message is incomplete", lines[5])
        self.assertEqual(run("decode", self.dir / "l.csv", log)[1], result.stdout.decode())

    def decode_command(self, fmt, data, timeout=None):
        log_codes.write_list(rows_for(("I", fmt)), self.dir / "l.csv")
        return subprocess.run(
            [sys.executable, ROOT / "bin" / "log_codes.py", "decode", self.dir / "l.csv"],
            input=data,
            capture_output=True,
            check=True,
            timeout=timeout,
        ).stdout

    def test_line_endings_go_out_as_they_came_in(self):
        heard = coded("I", "a\nb %s")
        data = f'{HEADER}{heard} "1\x1e2"\r\nplain\n\r\n{heard} "3"'.encode()
        self.assertEqual(
            self.decode_command("a\nb %s", data),
            f"{HEADER}a\r\nb 1\r\n2\r\nplain\n\r\na\nb 3".encode(),
        )

    def test_long_lines_are_parsed_in_time(self):
        source = (ROOT / "src" / "mesh" / "eth" / "ethApiHandlers.cpp").read_text()
        self.assertIn(f'"{ETH_FORMAT}"', source)
        head = HEADER + coded("I", ETH_FORMAT)
        many = ' "' + 'a" "' * 1500
        for values, note in (
            (many + "unterminated", b"incomplete"),
            (many + '" x', b"incomplete"),
            (many + '"', b"ambiguous"),
        ):
            data = f"{head}{values}\n".encode()
            self.assertIn(note, self.decode_command(ETH_FORMAT, data, timeout=20))
        values = ["GET", "/api/" + "x" * 4000, "?", "q=1", "10.0.0.1"]
        data = head + "".join(f' "{value}"' for value in values)
        out = self.decode_command(ETH_FORMAT, data.encode(), timeout=20)
        self.assertEqual(out.decode(), HEADER + ETH_FORMAT % tuple(values))

class ListTest(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir)

    def write(self, name, rows):
        path = self.dir / name
        log_codes.write_list(rows, path)
        return path

    def test_merge_only_adds_rows(self):
        old_rows = rows_for(("I", "one"), ("I", "two"))
        for row in old_rows.values():
            row["source"] = "src/old.cpp"
        old = self.write("old.csv", old_rows)
        new = self.write("new.csv", rows_for(("I", "two"), ("W", "three")))

        status, _, err = run("merge", old, new)

        self.assertEqual(status, 0, err)
        merged = log_codes.read_list(old)
        self.assertEqual(
            sorted(row["format"] for row in merged.values()), ["one", "three", "two"]
        )
        self.assertEqual(
            merged[log_codes.code_of("I", "two")]["source"], "src/old.cpp"
        )

    def test_removed_and_changed_messages_keep_their_codes(self):
        released = self.write("released.csv", rows_for(("I", "was %d")))
        # The next build has reworded it, and has dropped nothing else into its place.
        build = self.write("build.csv", rows_for(("I", "now %d")))

        status, _, err = run("merge", released, build)

        self.assertEqual(status, 0, err)
        rows = log_codes.read_list(released)
        self.assertEqual(len(rows), 2)
        for fmt in ("was %d", "now %d"):
            line = coded("I", fmt, " 1")
            self.assertEqual(log_codes.decode_line(line, rows), fmt % 1)

    def test_same_text_is_one_row_per_level(self):
        path = self.write("list.csv", rows_for(("I", "lost"), ("W", "lost")))
        rows = log_codes.read_list(path)
        log_codes.add_row(rows, dict(rows[log_codes.code_of("I", "lost")]))
        self.assertEqual(sorted(row["level"] for row in rows.values()), ["I", "W"])

    def test_merge_refuses_a_code_reused_for_another_message(self):
        old = self.write("old.csv", rows_for(("I", "one")))
        before = old.read_text()
        reused = rows_for(("I", "two"))
        row = reused.pop(log_codes.code_of("I", "two"))
        row["code"] = log_codes.code_of("I", "one")
        new = self.write("new.csv", {row["code"]: row})

        status, _, err = run("merge", old, new)

        self.assertEqual(status, 1, err)
        self.assertEqual(old.read_text(), before)

    def test_merge_refuses_two_messages_that_really_clash(self):
        first, second = "clash 116839", "clash 1114786"
        self.assertEqual(log_codes.code_of("I", first), log_codes.code_of("I", second))
        old = self.write("old.csv", rows_for(("I", first)))
        new = self.write("new.csv", rows_for(("I", second)))
        before = old.read_bytes()

        status, _, err = run("merge", old, new)

        self.assertEqual(status, 1, err)
        self.assertIn("share the code", err)
        self.assertEqual(old.read_bytes(), before)

    def test_a_list_with_two_columns_of_one_name_is_refused(self):
        path = self.dir / "dup.csv"
        row = rows_for(("I", "one"))
        code = next(iter(row))
        path.write_text(f"code,level,format,source,source\n{code},I,one,a.cpp,b.cpp\n")
        with self.assertRaisesRegex(log_codes.LogCodeError, "share a name"):
            log_codes.read_list(path)

    def test_a_list_with_an_absurd_specifier_is_refused(self):
        fmt = "%" + "0" * 4000 + "*1d"
        path = self.dir / "long.csv"
        path.write_text(f"code,level,format,source\n{log_codes.code_of('I', fmt)},I,{fmt},\n")
        with self.assertRaisesRegex(log_codes.LogCodeError, "no printf takes"):
            log_codes.read_list(path)

    def test_merge_refuses_columns_it_would_lose(self):
        old = self.write("old.csv", rows_for(("I", "one")))
        new = self.write("new.csv", rows_for(("I", "two")))
        plain = old.read_text()
        for text in (
            plain.replace("source\n", "source,notes\n").replace(",\n", ",,keep me\n"),
            plain.replace(",\n", ",,a cell too many\n"),
        ):
            old.write_text(text)
            status, _, err = run("merge", old, new)
            self.assertEqual(status, 1, err)
            self.assertIn("would lose", err)
            self.assertEqual(old.read_text(), text)

    def test_failed_write_leaves_the_old_list(self):
        old = self.write("old.csv", rows_for(("I", "one")))
        new = self.write("new.csv", rows_for(("I", "two")))
        before = old.read_bytes()
        with mock.patch.object(csv.DictWriter, "writerows", side_effect=OSError("disk full")):
            with self.assertRaisesRegex(OSError, "disk full"):
                run("merge", old, new)
        self.assertEqual(old.read_bytes(), before)
        self.assertEqual(sorted(p.name for p in self.dir.iterdir()), ["new.csv", "old.csv"])

    def test_check_can_require_codes(self):
        listed = self.write("list.csv", {})
        image = self.dir / "firmware.bin"
        image.write_bytes(b"\0no codes here\0")
        self.assertEqual(run("check", listed, image)[0], 0)
        self.assertEqual(run("check", "--require-codes", listed, image)[0], 1)

    def post_link(self, data, flag="Inactive", defines=()):
        """(status, stderr) of the step the build runs after a link; the list it writes is out.csv."""
        (self.dir / "firmware.elf").write_bytes(data)
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            status = log_codes.post_link(self.dir / "firmware.elf", self.dir / "out.csv", flag, defines)
        return status, err.getvalue()

    def test_the_build_lists_and_checks_in_one_step(self):
        self.assertEqual(hook_calls() & {"post_link", "str"}, {"post_link", "str"})
        self.assertEqual(hook_target(), "$BUILD_DIR/${PROGNAME}${PROGSUFFIX}")
        status, err = self.post_link(image_of(("I", "one"), ("W", "two %d")))
        self.assertEqual(status, 0, err)
        self.assertEqual(len(log_codes.read_list(self.dir / "out.csv")), 2)
        for codes in ([("I", "not listed")], []):  # a code without a row, and rows without any code
            status, err = self.post_link(image_of(("I", "one"), codes=codes))
            self.assertEqual(status, 1, err)
        status, err = self.post_link(image_of(("I", "clash 116839"), ("I", "clash 1114786")))
        self.assertEqual(status, 1)
        self.assertIn("share the code", err)

    def test_a_failed_check_keeps_the_last_good_list(self):
        self.assertEqual(self.post_link(image_of(("I", "one")))[0], 0)
        good = (self.dir / "out.csv").read_bytes()
        status, _ = self.post_link(image_of(("I", "one"), codes=[("I", "not listed")]))
        self.assertEqual(status, 1)
        self.assertEqual((self.dir / "out.csv").read_bytes(), good)

    def test_the_placeholder_link_is_left_alone(self):
        self.assertEqual(self.post_link(b"", flag="Build"), (0, ""))
        self.assertFalse((self.dir / "out.csv").exists())

    def test_a_compiler_that_cannot_code_gets_a_warning_not_a_failure(self):
        status, err = self.post_link(b"an image built as text")
        self.assertEqual(status, 0, err)
        self.assertRegex(err, r"warning: nothing in .*firmware\.elf is coded")
        self.assertFalse((self.dir / "out.csv").exists(), "an empty list must not be written")
        for defines in ([("DEBUG_MUTE", 1)], ["DEBUG_MUTE"]):
            status, err = self.post_link(b"a muted image", defines=defines)
            self.assertEqual(status, 0, err)
            self.assertNotIn("warning", err)

    @unittest.skipUnless(shutil.which("g++"), "needs g++ 10 or later")
    def test_the_tests_that_compile_are_skipped_without_a_compiler(self):
        result = subprocess.run(
            [sys.executable, "-B", __file__, "RoundTripTest"],
            env={**os.environ, "PATH": str(self.dir)},
            capture_output=True,
            text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("skipped=", result.stderr)

    def test_the_script_can_be_run_as_a_command(self):
        script = ROOT / "bin" / "log_codes.py"
        self.assertTrue(os.access(script, os.X_OK))
        subprocess.run([str(script), "--help"], check=True, capture_output=True)

    def test_two_messages_sharing_a_code_fail(self):
        rows = rows_for(("I", "one"))
        with self.assertRaisesRegex(log_codes.LogCodeError, "share the code"):
            log_codes.add_row(
                rows, {"code": log_codes.code_of("I", "one"), "level": "I", "format": "x"}
            )

    def test_edited_row_is_refused(self):
        path = self.write("list.csv", rows_for(("I", "one")))
        path.write_text(path.read_text().replace(",one,", ",One,"))
        status, _, err = run("check", path, path)
        self.assertEqual(status, 1)
        self.assertIn("does not match its message", err)

    def test_check_refuses_an_image_without_any_code(self):
        listed = self.write("list.csv", rows_for(("I", "one")))
        image = self.dir / "firmware.hex"
        image.write_text(":00000001FF\n")
        self.assertEqual(run("check", listed, image)[0], 1)

    def test_check_finds_a_code_missing_from_the_list(self):
        listed = self.write("list.csv", rows_for(("I", "one")))
        strings = self.dir / "strings.bin"
        strings.write_bytes(
            f'\0{coded("I", "one")}\0{coded("I", "two %s", chr(32) + chr(34))}%s"\0'.encode()
        )
        status, out, _ = run("check", listed, strings)
        self.assertEqual(status, 1)
        self.assertIn(f"  {coded('I', 'two %s')}", out)
        self.assertNotIn(f"  {coded('I', 'one')}", out)

    def test_destructor_names_are_not_codes(self):
        listed = self.write("list.csv", rows_for(("I", "one")))
        image = self.dir / "firmware.bin"
        image.write_bytes(f'\0{coded("I", "one")}\0~String\0~Stream\0'.encode())
        status, out, err = run("check", listed, image)
        self.assertEqual(status, 0, out + err)

    def test_every_code_ends_in_one_of_four_characters(self):
        for number in range(200):
            self.assertIn(log_codes.code_of("I", str(number))[5], "0123")

    def test_source_file_is_found_for_joined_and_tagged_literals(self):
        src = self.dir / "src"
        src.mkdir()
        (src / "a.cpp").write_text(
            '// "not this"\nLOG_INFO("first half, "\n         "second %" PRIu32 " done");\n'
            'TM_LOG_INFO("tagged \\"%s\\"", name);\n'
        )
        strings = log_codes.source_strings(src)
        for fmt in ("first half, second %lu done", '[TM] tagged "%s"'):
            self.assertEqual(log_codes.find_source(fmt, strings), "src/a.cpp", fmt)
        self.assertEqual(log_codes.find_source("not this", strings), "")


class VersionTest(unittest.TestCase):
    """The " ~v<version>" a coded line ends with, and the list it picks."""

    OLD, NEW = "2.8.4.1555946", "2.8.5.0a1b2c3"
    # Two messages that share a code, so only the version tells which one a line holds.
    FIRST, SECOND = "clash 116839", "clash 1114786"

    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.dir)

    def list_of(self, name, *messages, folder=None):
        path = (folder or self.dir) / name
        log_codes.write_list(rows_for(*messages), path)
        return path

    def decode(self, log, *lists):
        path = self.dir / "capture.log"
        path.write_text(log, newline="")
        status, out, err = run("decode", *lists, path)
        self.assertEqual(status, 0, err)
        return out

    def test_no_version_form_of_the_build_looks_like_a_code(self):
        built = readprops.readProps(str(ROOT / "version.properties"))["long"]
        with mock.patch("subprocess.check_output", side_effect=OSError):
            without_git = readprops.readProps(str(ROOT / "version.properties"))["long"]
        forms = [built, without_git, built + "-d", "10.12.100.abcdef0123", "2.8.4.1234567"]
        for version in forms:
            tail = f" ~v{version}"
            self.assertIsNone(log_codes.CODE.search(tail), tail)
            self.assertEqual(log_codes.IMAGE_CODE.findall(tail.encode() + b"\0"), [], tail)
            self.assertEqual(log_codes.LINE_VERSION.search("x" + tail).group(2), version)
            name = f"firmware-heltec-v3-{version}.log-codes.csv"
            self.assertEqual([m.group(0) for m in log_codes.FILE_VERSION.finditer(name)][-1], version)

    def test_a_fork_names_its_repository(self):
        path = self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", "n %d"))
        line = HEADER + coded("I", "n %d", " 5")
        log = f"{line} ~v{self.OLD}@NomDeTom/MeshtasticFirmware\n"
        self.assertEqual(self.decode(log, path), f"{HEADER}n 5\n")
        for tail in ("@x/y.z", "@a-b/c_d", ""):
            self.assertEqual(log_codes.LINE_VERSION.search(f"x ~v{self.OLD}{tail}").group(2), self.OLD)
            self.assertIsNone(log_codes.CODE.search(f" ~v{self.OLD}{tail}"))

    def test_a_build_without_its_own_list_uses_the_lists_of_its_release(self):
        released = self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", self.FIRST))
        newer = self.list_of(f"firmware-a-{self.NEW}.log-codes.csv", ("I", self.SECOND))
        line = f"{HEADER}{coded('I', self.FIRST)}"
        fork = "2.8.4.deadbee"
        log = f"{line} ~v{fork}@someone/firmware\n{line} ~v{fork}@someone/firmware\n"
        note = f" [log_codes: no list for version {fork} of someone/firmware, using the lists for 2.8.4]"
        self.assertEqual(self.decode(log, newer, released), f"{HEADER}{self.FIRST}{note}\n{HEADER}{self.FIRST}\n")

    def test_the_version_picks_the_list(self):
        self.assertEqual(log_codes.code_of("I", self.FIRST), log_codes.code_of("I", self.SECOND))
        lists = [
            self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", self.FIRST)),
            self.list_of(f"firmware-a-{self.NEW}.log-codes.csv", ("I", self.SECOND)),
        ]
        line = HEADER + coded("I", self.FIRST)
        log = f"{line} ~v{self.NEW}\n{line} ~v{self.OLD}\n"
        self.assertEqual(self.decode(log, *lists), f"{HEADER}{self.SECOND}\n{HEADER}{self.FIRST}\n")

    def test_a_code_missing_from_its_versions_list_is_not_read_with_another(self):
        lists = [
            self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", self.FIRST)),
            self.list_of(f"firmware-a-{self.NEW}.log-codes.csv", ("I", "idle")),
        ]
        line = f"{HEADER}{coded('I', self.SECOND)} ~v{self.NEW}"
        note = f" [log_codes: not in the lists for version {self.NEW}]"
        self.assertEqual(self.decode(f"{line}\n" * 2, *lists), f"{line}{note}\n" * 2)

    def test_an_empty_list_of_the_same_release_is_still_named(self):
        (self.dir / f"firmware-a-{self.OLD}.log-codes.csv").write_text("code,level,format,source\n")
        out = self.decode(f"{HEADER}{coded('I', 'idle')} ~v2.8.4.deadbee\n", self.dir / f"firmware-a-{self.OLD}.log-codes.csv")
        self.assertIn("using the lists for 2.8.4", out)

    def test_a_releases_lists_are_merged_once_per_log(self):
        rows, versions = log_codes.read_lists([self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", "n %d"))])
        line = f"{HEADER}{coded('I', 'n %d', ' 5')} ~v2.8.4.deadbee\n"
        releases = {}
        with mock.patch.object(log_codes, "merge_rows", wraps=log_codes.merge_rows) as merge:
            for _ in range(3):
                self.assertTrue(log_codes.decode_line(line, rows, versions, set(), releases).startswith(f"{HEADER}n 5"))
        self.assertEqual(merge.call_count, 1)

    def test_fallback_lists_that_disagree_on_a_code_are_not_guessed(self):
        lists = [
            self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", self.FIRST)),
            self.list_of(f"firmware-b-2.8.4.0000000.log-codes.csv", ("I", self.SECOND)),
        ]
        line = f"{HEADER}{coded('I', self.FIRST)}"
        code = log_codes.code_of("I", self.FIRST)
        for version, used in (("2.8.4.deadbee", "the lists for 2.8.4"), ("2.9.0.deadbee", "the lists given")):
            out = self.decode(f"{line} ~v{version}\n", *lists)
            self.assertIn(f"[log_codes: the lists disagree on ~{code}]", out)
            self.assertIn(used, out)

    def test_a_build_names_its_list_with_its_version(self):
        version = "2.8.4.1555946"
        for progname, name in (
            ("meshtasticd", f"meshtasticd-{version}.log-codes.csv"),
            (f"firmware-heltec-v3-{version}", f"firmware-heltec-v3-{version}.log-codes.csv"),
        ):
            path = log_codes.list_path("build", progname, version)
            self.assertEqual(path, f"build/{name}")
            self.assertEqual([m.group(0) for m in log_codes.FILE_VERSION.finditer(name)][-1], version)

    def test_a_folder_of_lists_and_two_boards_of_one_version(self):
        folder = self.dir / "lists"
        folder.mkdir()
        self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", "one"), folder=folder)
        self.list_of(f"firmware-b-{self.OLD}.log-codes.csv", ("I", "two"), folder=folder)
        log = "".join(f"{HEADER}{coded('I', text)} ~v{self.OLD}\n" for text in ("one", "two"))
        self.assertEqual(self.decode(log, folder), f"{HEADER}one\n{HEADER}two\n")

    def test_a_version_without_a_list_is_noted_once(self):
        path = self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", "n %d"))
        line = HEADER + coded("I", "n %d", " 5")
        unknown = HEADER + coded("I", "not listed")
        log = (
            f"{unknown} ~v{self.NEW}\n{line} ~v{self.NEW}\r\n{line} ~v{self.OLD}\n"
            f"{line} ~v9.9.9\n{line} ~v9.9.9\n{line}\n"
        )
        note = "[log_codes: no list for version {}, using the lists given]"
        self.assertEqual(
            self.decode(log, path),
            f"{unknown} ~v{self.NEW} {note.format(self.NEW)}\n{HEADER}n 5\r\n{HEADER}n 5\n"
            f"{HEADER}n 5 {note.format('9.9.9')}\n{HEADER}n 5\n{HEADER}n 5\n",
        )

    def test_a_list_without_a_version_in_its_name_is_noted(self):
        path = self.list_of("list.csv", ("I", "idle"))
        line = f"{HEADER}{coded('I', 'idle')} ~v{self.OLD}\n"
        note = f" [log_codes: no list for version {self.OLD}, using the lists given]"
        self.assertEqual(self.decode(line * 2, path), f"{HEADER}idle{note}\n{HEADER}idle\n")

    def test_only_the_last_version_on_the_line_is_taken(self):
        path = self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", "name %s"))
        line = HEADER + coded("I", "name %s", ' "x ~v1.2.3"')
        self.assertEqual(
            self.decode(f"{line} ~v{self.OLD}\n{line}\n", path),
            f"{HEADER}name x ~v1.2.3\n" * 2,
        )

    def test_a_text_line_keeps_what_looks_like_a_version(self):
        path = self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", "idle"))
        log = "INFO  | ??:??:?? 1 [Router] got ~v1.2.3\nplain ~v9.9.9\n"
        self.assertEqual(self.decode(log, path), log)

    def test_a_cut_message_still_shows_its_version(self):
        path = self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", "said %s on %d"))
        line = f"{HEADER}{coded('I', 'said %s on %d', ' \"a long te')} ~v{self.OLD}"
        self.assertEqual(
            self.decode(line + "\n", path),
            f"{line} [log_codes: message is incomplete: 'said %s on %d']\n",
        )

    def test_a_cut_message_is_not_decoded_though_it_fits(self):
        path = self.list_of(f"firmware-a-{self.OLD}.log-codes.csv", ("I", "%s %u"))
        line = f"{HEADER}{coded('I', '%s %u', ' \"a\" 12')} ~V{self.OLD}"
        self.assertEqual(self.decode(line + "\n", path), f"{line} [log_codes: message is incomplete: '%s %u']\n")

    def test_a_file_that_is_no_list_is_refused(self):
        (self.dir / "other.csv").write_text("a,b\n1,2\n")
        status, _, err = run("decode", self.dir)
        self.assertEqual(status, 1)
        self.assertIn("not a list of log codes", err)
        empty = self.dir / "empty"
        empty.mkdir()
        status, _, err = run("decode", empty)
        self.assertEqual(status, 1)
        self.assertIn("no lists", err)


@unittest.skipUnless(shutil.which("g++"), "needs g++ 10 or later")
class RoundTripTest(unittest.TestCase):
    """The same program built both ways: the decoded coded log must be the text log."""

    @classmethod
    def setUpClass(cls):
        cls.dir = Path(tempfile.mkdtemp())
        cls.binary, cls.output = {}, {}
        for name, flags in (("text", []), ("coded", ["-DCODED"])):
            built = compile_program(cls.dir, name, PROGRAM, flags + STRICT)
            if built.returncode:
                raise AssertionError(built.stderr)
            cls.binary[name] = cls.dir / name
            result = subprocess.run([str(cls.binary[name])], check=True, capture_output=True)
            cls.output[name] = result.stdout
        cls.list = cls.dir / "firmware-host-2.8.4.1555946.log-codes.csv"
        cls.status, _, cls.err = run(
            "list", cls.binary["coded"], "-o", cls.list, "--src", cls.dir
        )

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir)

    def test_every_message_is_listed_once(self):
        self.assertEqual(self.status, 0, self.err)
        with open(self.list, newline="", encoding="utf-8") as handle:
            rows = list(csv.DictReader(handle))
        # 23 literals and one template. Offsets into a literal and the parenthesised one stay text.
        self.assertEqual(len(rows), 24)
        self.assertEqual(len({row["code"] for row in rows}), 24)
        formats = {row["format"] for row in rows}
        self.assertNotIn("", formats)
        self.assertIn("from a macro %d", formats)

    def test_decoded_log_is_the_text_log(self):
        status, out, err = run("check", self.list, self.binary["coded"])
        self.assertEqual(status, 0, out + err)
        result = subprocess.run(
            [sys.executable, ROOT / "bin" / "log_codes.py", "decode", self.list],
            input=self.output["coded"],
            capture_output=True,
            check=True,
        )
        # The pointer differs from one run of a binary to the next.
        same = lambda log: re.sub(rb"pointer 0x[0-9a-f]+", b"pointer *", log)  # noqa: E731
        self.assertEqual(same(result.stdout), same(self.output["text"]))
        self.assertIn(b"| ??:??:?? 1 pointer 0x", result.stdout)
        for text in (b"2 left\n", b"3 kept\n", b"in parentheses 4\n"):
            self.assertIn(b"| ??:??:?? 1 " + text, self.output["coded"])

    def test_a_mismatched_argument_still_fails_to_compile(self):
        wrong = PROGRAM.replace('LOG(\'I\', "no values at all");', 'LOG(\'I\', "%s", 5);')
        self.assertNotEqual(wrong, PROGRAM)
        built = compile_program(self.dir, "wrong", wrong, ["-DCODED"] + STRICT)
        self.assertNotEqual(built.returncode, 0)
        self.assertIn("-Werror=format", built.stderr)

    def test_every_coded_line_ends_with_the_version(self):
        lines = self.output["coded"].split(b"\n")
        coded_line = re.compile(rb"\| \?\?:\?\?:\?\? 1 (\[[^]]*\] )?~[0-9A-Za-z_-]{6}")
        found = [line for line in lines if coded_line.search(line)]
        self.assertGreater(len(found), 20)
        for line in found:
            self.assertTrue(line.endswith(b" ~v2.8.4.1555946"), line)
        self.assertNotIn(b"2 left ~v", self.output["coded"])
        self.assertNotIn(b"~v2", self.output["text"])

    def test_a_number_cut_for_the_version_is_not_decoded(self):
        source = r'''
#include "LogCode.h"
#include <stdio.h>
#include <string>

int main()
{
    const std::string value(353, 'a');
    const char *format = LOG_CODE_FORMAT('I', "%s %u") /* as the macro passes it */;
    const std::string line = std::string(format) + "\n";
    char record[384]; // meshtastic_LogRecord.message
    const int length = snprintf(record, sizeof(record), line.c_str(), value.c_str(), 1234567890u);
    logcode::addVersion(line.c_str(), record, sizeof(record), length, "1.2.3.abcdef0");
    fputs(record, stdout);
}
'''
        built = compile_program(self.dir, "cut", source, [])
        self.assertEqual(built.returncode, 0, built.stderr)
        record = subprocess.run([str(self.dir / "cut")], check=True, capture_output=True, text=True).stdout
        self.assertTrue(record.endswith(' 12 ~V1.2.3.abcdef0\n'), record[-40:])
        decoded = log_codes.decode_line(record, rows_for(("I", "%s %u")))
        self.assertIn("message is incomplete", decoded)

    def test_a_coded_message_is_one_line(self):
        self.assertIn(b' "x\x1eINFO  | ??:??:?? 1 ~ukobk1 ', self.output["coded"])
        self.assertIn(b'"two\x1elines, "quoted"\x1e\x1eand a gap" 6', self.output["coded"])
        # Run-time text is not coded, whatever it starts with.
        self.assertIn(b"| ??:??:?? 1 2 left\n", self.output["coded"])

    def test_debug_information_is_not_searched(self):
        data = self.binary["coded"].read_bytes()
        self.assertIn(b"\0~SX1262\0", data)
        self.assertNotIn(b"SX1262", log_codes.IMAGE_CODE.findall(log_codes.loaded_bytes(data)))
        status, out, err = run("check", self.list, self.binary["coded"])
        self.assertEqual(status, 0, out + err)
        self.assertIn(": 24 codes, 0 not in the list", out)

    def test_long_text_is_not_in_the_coded_binary(self):
        data = log_codes.loaded_bytes(self.binary["coded"].read_bytes())
        self.assertNotIn(b"is on slot %u, not its default", data)
        self.assertIn(b'~ukobk1 "%s" %u %u %u\0', data)


if __name__ == "__main__":
    unittest.main()
