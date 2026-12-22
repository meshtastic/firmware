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
import threading
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "bin"))

import log_codes  # noqa: E402

# Logs each message once. Built with -DCODED it sends the coded format, without it the text.
# The line header is shaped like the firmware's, since a code is only read where the device puts one.
PROGRAM = r"""
#include "LogCode.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>

struct Console {
    void log(const char *level, const char *format, ...) __attribute__((format(printf, 3, 4)))
    {
        va_list args;
        va_start(args, format);
        printf("%s | ??:??:?? 1 ", level);
        vprintf(format, args);
        putchar('\n');
        va_end(args);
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


def build_hook(flag, placeholder=False, muted=False):
    """Run the post-link hook of bin/platformio-custom.py and return the log_codes.py calls it makes."""
    tree = ast.parse((ROOT / "bin" / "platformio-custom.py").read_text())
    function = next(
        node for node in tree.body
        if isinstance(node, ast.FunctionDef) and node.name == "list_log_codes"
    )
    calls = []
    values = {
        "$ARDUINO_LIB_COMPILE_FLAG": "Build" if placeholder else flag,
        "$BUILD_DIR/${PROGNAME}.log-codes.csv": "out.csv",
        "$PYTHONEXE": "python3",
    }
    env = mock.MagicMock()
    env.subst.side_effect = values.__getitem__
    env.__getitem__.side_effect = lambda _: "."
    env.get.side_effect = lambda name, default=None: [("DEBUG_MUTE", 1)] if muted else []
    scope = {
        "join": os.path.join,
        "subprocess": mock.Mock(call=lambda argv: calls.append(argv[2:]) or 0),
        "env": env,
    }
    exec(compile(ast.Module([function], []), "hook", "exec"), scope)
    scope["list_log_codes"](None, ["firmware.elf"], env)
    return calls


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

    def test_value_still_open_at_the_end_is_printed_as_it_came(self):
        for values in (' "abc', ' "abc\n', ' "abc\r\nfoo\r\n'):
            self.assertUnchanged(HEADER + coded("I", "heard %s at %d dB", values))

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
        self.assertUnchanged(f"{cut}INFO  | ??:??:?? 2 [Router] {self.idle}\n")

    def test_text_value_with_line_breaks_is_joined(self):
        name = "two\r\nlines\r\n\r\nand a gap"
        line = f'\x1b[32m{HEADER}{coded("I", "heard %s at %d dB")} "{name}" 7\r\n'
        self.assertEqual(
            self.decode(line), f"\x1b[32m{HEADER}heard {name} at 7 dB\r\n"
        )

    def test_a_code_on_a_later_line_of_a_value_is_part_of_it(self):
        value = f"x\r\n{self.idle}"
        line = f'{HEADER}{coded("I", "got %s")} "{value}"\r\n'
        self.assertEqual(self.decode(line), f"{HEADER}got {value}\r\n")

    def test_a_new_message_releases_a_held_one(self):
        cut = f'{HEADER}{coded("I", "got %s")} "cut\n'
        self.assertEqual(
            self.decode(f"{cut}{HEADER}{self.idle}\n"), f"{cut}{HEADER}idle\n"
        )
        # Without headers, the next known code at the start of a line is the next message.
        cut = f'{coded("I", "got %s")} "cut\n'
        self.assertEqual(self.decode(f"{cut}{self.idle}\n"), f"{cut}idle\n")

    def test_joining_is_limited_to_one_message_of_the_firmware(self):
        def message(value):
            return f'{HEADER}{coded("I", "got %s")} "{value}"\n'

        def decoded(value):
            return f"{HEADER}got {value}\n"

        self.assertEqual(self.decode(message("\n" * 31)), decoded("\n" * 31))
        self.assertUnchanged(message("\n" * 32))
        self.assertEqual(self.decode(message("\n" + "a" * 490)), decoded("\n" + "a" * 490))
        self.assertUnchanged(message("\n" + "a" * 520))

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
        self.assertTrue(lines[5].endswith('"cut'), lines[5])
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
        data = f'{HEADER}{heard} "1\r\n2"\r\nplain\n\r\n{heard} "3"'.encode()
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
            (many + "unterminated", None),
            (many + '" x', None),
            (many + '"', b"ambiguous"),
        ):
            data = f"{head}{values}\n".encode()
            out = self.decode_command(ETH_FORMAT, data, timeout=20)
            if note:
                self.assertIn(note, out)
            else:
                self.assertEqual(out, data)
        values = ["GET", "/api/" + "x" * 4000, "?", "q=1", "10.0.0.1"]
        data = head + "".join(f' "{value}"' for value in values)
        out = self.decode_command(ETH_FORMAT, data.encode(), timeout=20)
        self.assertEqual(out.decode(), HEADER + ETH_FORMAT % tuple(values))

    def test_a_held_message_goes_out_when_the_log_goes_quiet(self):
        log_codes.write_list(rows_for(("I", "got %s")), self.dir / "l.csv")
        line = f'{HEADER}{coded("I", "got %s")} "open\n'.encode()
        process = subprocess.Popen(
            [sys.executable, ROOT / "bin" / "log_codes.py", "decode", self.dir / "l.csv"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
        )
        try:
            process.stdin.write(line)
            process.stdin.flush()
            got = []
            reader = threading.Thread(
                target=lambda: got.append(process.stdout.readline()), daemon=True
            )
            reader.start()
            reader.join(10)
            # The input is still open, so only the quiet spell can have released it.
            self.assertEqual(got, [line])
        finally:
            process.stdin.close()
            process.wait(10)
            process.stdout.close()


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

    def test_a_coded_build_must_have_codes_except_in_the_placeholder_link(self):
        self.assertEqual(build_hook("Inactive")[1], ["check", "--require-codes", "out.csv", "firmware.elf"])
        self.assertEqual(build_hook("Inactive", muted=True)[1], ["check", "out.csv", "firmware.elf"])
        self.assertEqual(build_hook("Inactive", placeholder=True), [])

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
        cls.list = cls.dir / "log-codes.csv"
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
        # 19 literals and one template. Offsets into a literal and the parenthesised one stay text.
        self.assertEqual(len(rows), 20)
        self.assertEqual(len({row["code"] for row in rows}), 20)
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

    def test_debug_information_is_not_searched(self):
        data = self.binary["coded"].read_bytes()
        self.assertIn(b"\0~SX1262\0", data)
        self.assertNotIn(b"SX1262", log_codes.IMAGE_CODE.findall(log_codes.loaded_bytes(data)))
        status, out, err = run("check", self.list, self.binary["coded"])
        self.assertEqual(status, 0, out + err)
        self.assertIn(": 20 codes, 0 not in the list", out)

    def test_long_text_is_not_in_the_coded_binary(self):
        data = log_codes.loaded_bytes(self.binary["coded"].read_bytes())
        self.assertNotIn(b"is on slot %u, not its default", data)
        self.assertIn(b'~ukobk1 "%s" %u %u %u\0', data)


if __name__ == "__main__":
    unittest.main()
