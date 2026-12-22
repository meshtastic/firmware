#!/usr/bin/env python3

"""Tests for bin/log_codes.py against src/LogCode.h: python3 bin/test_log_codes.py"""

import csv
import io
import shutil
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "bin"))

import log_codes  # noqa: E402

# Logs each message once. Built with -DCODED it sends the coded format, without it the text.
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
        printf("%s | ", level);
        vprintf(format, args);
        putchar('\n');
        va_end(args);
    }
} console;
#define DEBUG_PORT console

#ifdef CODED
#define LOG(letter, ...) LOG_CODED("LOG", letter, __VA_ARGS__)
#else
#define LOG(letter, fmt, ...) DEBUG_PORT.log("LOG", fmt, ##__VA_ARGS__)
#endif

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
}
"""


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


class DecodeTest(unittest.TestCase):
    def setUp(self):
        self.rows = rows_for(
            ("I", "heard %s at %d dB"), ("W", "[TM] %u dropped"), ("I", "idle")
        )

    def decode(self, line):
        return log_codes.decode_line(line, self.rows)

    def test_matches_the_plan_example_and_the_device(self):
        fmt = "Sideband channel %s is on slot %u, not its default slot %u (SF%u)"
        self.assertEqual(log_codes.code_of("I", fmt), "ukobk1")

    def test_level_is_part_of_the_code(self):
        self.assertNotEqual(
            log_codes.code_of("I", "idle"), log_codes.code_of("W", "idle")
        )

    def test_ordinary_lines_pass_through(self):
        line = "INFO  | 12:00:00 5 [Router] plain ~ text 5\r\n"
        self.assertEqual(self.decode(line), line)

    def test_header_colour_and_line_end_are_kept(self):
        line = f'INFO  | 1 [Router] \x1b[32m{coded("I", "idle")}\n'
        self.assertEqual(self.decode(line), "INFO  | 1 [Router] \x1b[32midle\n")

    def test_tag_printed_before_the_colour_is_not_doubled(self):
        line = f'[TM] \x1b[33m{coded("W", "[TM] %u dropped", " 3")}'
        self.assertEqual(self.decode(line), "[TM] \x1b[33m3 dropped")

    def test_unknown_code_keeps_its_values(self):
        line = '[Router] ~zzzzz3 "a" 5\n'
        self.assertEqual(self.decode(line), line)

    def test_values_that_do_not_fit_are_reported_not_guessed(self):
        message = coded("I", "heard %s at %d dB", ' "abc" x')
        decoded = self.decode(message + "\n")
        self.assertEqual(
            decoded,
            f"{message} [log_codes: values do not fit 'heard %s at %d dB']\n",
        )

    def test_truncated_line_is_reported(self):
        decoded = self.decode(coded("I", "heard %s at %d dB", ' "abc'))
        self.assertIn("values do not fit", decoded)

    def test_two_messages_on_one_line(self):
        line = coded("I", "heard %s at %d dB", ' "a" -3') + " " + coded("I", "idle")
        self.assertEqual(self.decode(line), "heard a at -3 dB idle")

    def test_text_values_may_hold_quotes_tildes_and_spaces(self):
        name = 'Bob "the ~one" ~abcdef 2'
        line = coded("I", "heard %s at %d dB", f' "{name}" 7')
        self.assertEqual(self.decode(line), f"heard {name} at 7 dB")

    def test_cut_off_code_passes_through(self):
        line = coded("I", "idle")[:4] + "\n"
        self.assertEqual(self.decode(line), line)

    def test_lost_line_end_costs_one_message_only(self):
        cut = coded("I", "heard %s at %d dB", ' "ab')
        decoded = self.decode(f"{cut}INFO  | 2 [Router] {coded('I', 'idle')}")
        self.assertIn(cut, decoded)
        self.assertIn("[Router] idle", decoded)
        self.assertIn("values do not fit", decoded)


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
            f'INFO  {head}{coded("I", "heard %s at %d dB", " " + chr(34) + "cut")}'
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
        self.assertIn("values do not fit", lines[5])
        self.assertEqual(run("decode", self.dir / "l.csv", log)[1], result.stdout.decode())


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
        source = cls.dir / "program.cpp"
        source.write_text(PROGRAM)
        cls.binary, cls.output = {}, {}
        for name, flags in (("text", []), ("coded", ["-DCODED"])):
            binary = cls.dir / name
            subprocess.run(
                ["g++", "-std=gnu++20", "-Os", "-g", "-I", str(ROOT / "src"), str(source)]
                + flags
                + ["-o", str(binary)],
                check=True,
            )
            cls.binary[name] = binary
            result = subprocess.run([str(binary)], check=True, capture_output=True)
            cls.output[name] = result.stdout.decode()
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
        # 14 literals and one template; the run-time format is not one.
        self.assertEqual(len(rows), 15)
        self.assertEqual(len({row["code"] for row in rows}), 15)

    def test_decoded_log_is_the_text_log(self):
        status, out, err = run("check", self.list, self.binary["coded"])
        self.assertEqual(status, 0, out + err)
        rows = log_codes.read_list(self.list)
        # The pointer differs from one run of a binary to the next.
        strip = lambda lines: [s for s in lines if "pointer" not in s]  # noqa: E731
        text = self.output["text"].splitlines()
        decoded = [
            log_codes.decode_line(line, rows)
            for line in self.output["coded"].splitlines()
        ]
        # The newline written into a format gives the text log an empty line.
        self.assertEqual(strip(decoded), strip([line for line in text if line]))
        self.assertTrue(any(line.startswith("LOG | pointer 0x") for line in decoded))

    def test_debug_information_is_not_searched(self):
        data = self.binary["coded"].read_bytes()
        self.assertIn(b"\0~SX1262\0", data)
        self.assertNotIn(b"SX1262", log_codes.IMAGE_CODE.findall(log_codes.loaded_bytes(data)))
        status, out, err = run("check", self.list, self.binary["coded"])
        self.assertEqual(status, 0, out + err)
        self.assertIn(": 15 codes, 0 not in the list", out)

    def test_long_text_is_not_in_the_coded_binary(self):
        data = log_codes.loaded_bytes(self.binary["coded"].read_bytes())
        self.assertNotIn(b"is on slot %u, not its default", data)
        self.assertIn(b'~ukobk1 "%s" %u %u %u\0', data)


if __name__ == "__main__":
    unittest.main()
