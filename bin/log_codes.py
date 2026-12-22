#!/usr/bin/env python3
"""List, check, merge and decode the log codes of builds made with MESHTASTIC_LOG_CODE_* (src/LogCode.h).

  log_codes.py list firmware.elf -o log-codes.csv       messages coded in an image
  log_codes.py check log-codes.csv firmware.elf         fail on a clash or a code missing from the list
  log_codes.py merge released.csv log-codes.csv         add new rows to the first list; none are ever removed
  log_codes.py decode log-codes.csv [capture.log]       print a log (or stdin) with the messages in full

A code is decoded only where the device puts one, at the start of a message: after the log line's
prefix and tag, if it has them. Values are not escaped on the device, so a line that can be split into
values in more than one way is left as it is, with a note. A text value holding line breaks is joined
up again; while one is open the lines are held until it closes, another message starts, the longest
message the firmware can log is passed, or nothing arrives for a second.
"""

import argparse
import csv
import os
import queue
import re
import shutil
import struct
import sys
import threading
from pathlib import Path

ALPHABET = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_"
FIELDS = ("code", "level", "format", "source")
LEVELS = "DIWE"

# The sixth character holds the last two bits of the hash, so it is 0-3. That also keeps a
# destructor name in an image or a log, such as "~String", from being taken for a code.
PATTERN = r"~([0-9A-Za-z_-]{5}[0-3])"
CODE = re.compile(PATTERN + r"(?![0-9A-Za-z_-])")
# In an image a coded string ends there, or goes on with its first specifier. Finding codes this way is a
# heuristic: it matches bytes that look like one, so "check" guards a build but does not prove it.
IMAGE_CODE = re.compile(PATTERN.encode() + rb'(?=\x00| "?%)')
# logcode::Msg<level, format...>::value, as mangled by GCC and Clang.
SYMBOL = re.compile(rb"_ZN7logcode3MsgILc(n?\d+)EJ((?:Lcn?\d+E)*)EE5valueE")
SPECIFIER = re.compile(r"%[-+ #0-9.*'hljztLq]*[A-Za-z%]")
SPEC_PARTS = re.compile(
    r"%(?P<flags>[-+ #0']*)(?P<width>\*|\d*)(?P<precision>\.(?:\*|\d*))?[hljztLq]*(?P<conversion>[A-Za-z])"
)
# The colour codes, and what RedirectablePrint::log_to_serial() and vprintf() print before a message.
ANSI = re.compile("\x1b\\[[0-9;]*m")
PREFIX = re.compile(
    rf"(?:{ANSI.pattern})*"
    rf"(?:(?P<level>DEBUG|INFO |WARN |ERROR|CRIT |TRACE|HEAP ) (?:{ANSI.pattern})*"
    r"\| (?:\?\?:\?\?:\?\?|\d\d:\d\d:\d\d) \d+(?:\.\d+)? )?"
    r"(?:\[heap \d+\] )?(?:\[[^\]\x1b]*\] )?"
    rf"(?:{ANSI.pattern})*"
)
LEVEL_LETTERS = {"DEBUG": "D", "INFO ": "I", "WARN ": "W", "ERROR": "E"}
SPECIAL = r"[-+]?(?:inf|INF|nan|NAN)"
DECIMAL = r"\d+(?:\.\d*)?"
NUMBERS = {
    "d": r"[-+]?\d+",
    "i": r"[-+]?\d+",
    "u": r"\d+",
    "o": r"[0-7]+",
    "x": r"(?:0x)?[0-9a-f]+",
    "X": r"(?:0X)?[0-9A-F]+",
    "p": r"(?:0x)?[0-9a-fA-F]+|\(nil\)",
    "f": rf"[-+]?{DECIMAL}|{SPECIAL}",
    "F": rf"[-+]?{DECIMAL}|{SPECIAL}",
    "e": rf"[-+]?{DECIMAL}[eE][-+]?\d+|{SPECIAL}",
    "E": rf"[-+]?{DECIMAL}[eE][-+]?\d+|{SPECIAL}",
    "g": rf"[-+]?{DECIMAL}(?:[eE][-+]?\d+)?|{SPECIAL}",
    "G": rf"[-+]?{DECIMAL}(?:[eE][-+]?\d+)?|{SPECIAL}",
    "a": rf"[-+]?0[xX][0-9a-fA-F]+(?:\.[0-9a-fA-F]*)?[pP][-+]?\d+|{SPECIAL}",
    "A": rf"[-+]?0[xX][0-9a-fA-F]+(?:\.[0-9a-fA-F]*)?[pP][-+]?\d+|{SPECIAL}",
}
# The longest message the firmware can log is one printBuf of 512 bytes (portduino); the line limit keeps
# the wait for a value that never closes short. HOLD_SECONDS is how long "decode" waits for more of one.
MAX_MESSAGE = 512
MAX_LINES = 32
HOLD_SECONDS = 1.0


class LogCodeError(Exception):
    pass


def code_of(level, fmt):
    """The six characters src/LogCode.h derives from a level letter and format string."""
    value = 2166136261
    for byte in f"{level}|{fmt}".encode("utf-8", "surrogateescape"):
        value = ((value ^ byte) * 16777619) & 0xFFFFFFFF
    return "".join(ALPHABET[(value >> shift) & 63] for shift in range(0, 36, 6))


def tag_of(fmt):
    """A leading "[Tag] ", which stays in front of the code on the device. It measures bytes there."""
    match = re.match(rb"\[[^\]%]{0,22}\] ", fmt.encode("utf-8", "surrogateescape"))
    return match.group(0).decode("utf-8", "surrogateescape") if match else ""


def add_row(rows, row):
    """Add a row keyed by code, keeping the one already there."""
    old = rows.setdefault(row["code"], row)
    if (old["level"], old["format"]) != (row["level"], row["format"]):
        raise LogCodeError(
            f"two messages share the code ~{row['code']}, change the wording of one:\n"
            f"  {old['level']} {old['format']!r}\n  {row['level']} {row['format']!r}"
        )


def read_list(path):
    rows = {}
    with open(path, newline="", encoding="utf-8", errors="surrogateescape") as handle:
        for row in csv.DictReader(handle):
            if row["code"] != code_of(row["level"], row["format"]):
                raise LogCodeError(
                    f"{path}: ~{row['code']} does not match its message {row['format']!r}"
                )
            add_row(rows, row)
    return rows


def write_rows(rows, handle):
    writer = csv.DictWriter(handle, FIELDS, lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows[code] for code in sorted(rows))


def write_list(rows, path):
    """Write the list. A file is replaced only once the whole new one is on disk beside it."""
    unknown = {name for row in rows.values() for name in row if name not in FIELDS}
    if unknown:
        names = ", ".join(sorted(str(name or "(cells without a heading)") for name in unknown))
        raise LogCodeError(f"columns this script would lose: {names}; nothing was written")
    if not path:
        write_rows(rows, sys.stdout)
        return
    target = Path(os.path.realpath(path))
    temp = target.with_name(f".{target.name}.{os.getpid()}.tmp")
    handle = open(temp, "x", newline="", encoding="utf-8", errors="surrogateescape")
    try:
        with handle:
            write_rows(rows, handle)
        if target.exists():
            shutil.copymode(target, temp)
        os.replace(temp, target)
    finally:
        temp.unlink(missing_ok=True)


def symbol_messages(data):
    """The (level, format) pairs spelled out by the symbol names in an ELF file."""

    def byte(number):
        return int(number.replace(b"n", b"-")) & 0xFF

    for level, chars in SYMBOL.findall(data):
        fmt = bytes(byte(n) for n in re.findall(rb"Lc(n?\d+)E", chars))
        yield chr(byte(level)), fmt.decode("utf-8", "surrogateescape")


def loaded_bytes(data):
    """What an ELF file puts on the device, without debug information; any other file as it is."""
    if data[:4] != b"\x7fELF":
        return data
    order = "<" if data[5] == 1 else ">"
    if data[4] == 2:  # 64-bit
        header, at, sizes = order + "IIQQQQ", 0x28, 0x3A
    else:
        header, at, sizes = order + "IIIIII", 0x20, 0x2E
    table = struct.unpack_from(header[0] + header[4], data, at)[0]
    entry, count = struct.unpack_from(order + "HH", data, sizes)
    parts = []
    for index in range(count):
        fields = struct.unpack_from(header, data, table + index * entry)
        _, kind, flags, _, offset, size = fields
        if flags & 2 and kind != 8:  # SHF_ALLOC, and not SHT_NOBITS
            parts.append(data[offset : offset + size])
    return b"\0".join(parts)


def unescape(literal):
    """The bytes of a C string literal, without its quotes."""
    simple = {b"n": b"\n", b"t": b"\t", b"r": b"\r"}

    def replace(match):
        escape = match.group(1)
        if escape[:1] == b"x":
            return bytes([int(escape[1:], 16)])
        if escape[:1].isdigit():
            return bytes([int(escape, 8) & 0xFF])
        return simple.get(escape, escape)

    return re.sub(rb"\\(x[0-9a-fA-F]{1,2}|[0-7]{1,3}|.)", replace, literal[1:-1])


def source_strings(*roots):
    """Map the string literals under roots to their files, adjacent ones joined and PRIxx left open."""
    token = re.compile(
        rb"""//[^\n]*|/\*.*?\*/|("(?:\\.|[^"\\\n])*")|'(?:\\.|[^'\\\n])*'|\b(PRI[diouxX]\w+)|[^\s"'/P]+|\S""",
        re.S,
    )
    exact, patterns = {}, {}
    paths = [(Path(root), path) for root in roots for path in Path(root).rglob("*")]
    for root, path in sorted(paths):
        if path.suffix not in (".c", ".cpp", ".h", ".hpp"):
            continue
        name = path.relative_to(root.parent).as_posix()
        run = []  # literal text, or None where a PRI macro stands
        for match in [*token.finditer(path.read_bytes()), None]:
            if match and match.group(1):
                run.append(unescape(match.group(1)).decode("utf-8", "surrogateescape"))
            elif match and match.group(2):
                run.append(None)
            elif match and match.group(0).startswith((b"//", b"/*")):
                continue
            elif run:
                if None in run:
                    wild = r"(?:hh|h|ll|l)?[diouxX]"
                    key = "".join(
                        wild if part is None else re.escape(part) for part in run
                    )
                    patterns.setdefault(key, set()).add(name)
                else:
                    exact.setdefault("".join(run), set()).add(name)
                run = []
    return exact, [(re.compile(key), files) for key, files in patterns.items()]


def find_source(fmt, strings):
    exact, patterns = strings
    # A "[Tag] " is often glued on by a wrapper macro, so try without it too.
    for text in (fmt, fmt[len(tag_of(fmt)) :]):
        files = set(exact.get(text, ()))
        for pattern, names in patterns:
            if pattern.fullmatch(text):
                files |= names
        if files:
            return ";".join(sorted(files))
    return ""


def specifiers(fmt):
    return [s for s in SPECIFIER.findall(fmt) if s != "%%"]


def spec_parts(spec):
    """(flags, width, precision given, conversion); the width is None, "*" or a number."""
    match = SPEC_PARTS.fullmatch(spec)
    if not match:
        return "", None, False, spec[-1]
    width = match.group("width")
    width = None if not width else width if width == "*" else int(width)
    return match.group("flags"), width, match.group("precision") is not None, match.group("conversion")


class Values:
    """The ways the text after a code splits into its values. Time grows with the line, not with the ways."""

    def __init__(self, fmt, body, start):
        self.specs = [spec_parts(spec) for spec in specifiers(fmt)]
        self.body, self.start = body, start
        size = len(body)
        self.word = [size] * (size + 1)  # the first character at or after i that is not a space
        self.space = [size] * (size + 1)  # the first space at or after i
        for i in range(size - 1, -1, -1):
            blank = body[i] == " "
            self.word[i] = self.word[i + 1] if blank else i
            self.space[i] = i if blank else self.space[i + 1]
        self.matched = {}

    def ends(self, index, at, pad_right):
        """Where the number or character starting at "at" may end, as an inclusive range, or None."""
        flags, width, precise, conversion = self.specs[index]
        body, size, left = self.body, len(self.body), "-" in flags
        first = self.word[at]
        last = index == len(self.specs) - 1
        if conversion == "c":
            if width is None:
                return (at + 1, at + 1) if at < size else None
            if width == "*":
                if first == size:
                    return None
                end = first + 1 if first > at else self.word[at + 1]
                return end, end
            end = at + max(width, 1)
            if end > size:
                return None
            padded = self.word[at + 1] >= end if left else first >= end - 1
            return (end, end) if padded else None

        if first == size:
            return None
        stop, lead = self.space[first], first - at
        length = stop - first
        # With the " " flag a number that has no sign starts with a space in its place.
        if " " in flags and conversion in "difFeEgGaA" and body[first] not in "+-":
            if not lead:
                return None
            lead, length = lead - 1, length + 1
        key = conversion, first
        if key not in self.matched:
            pattern = NUMBERS.get(conversion, NUMBERS["f"])
            self.matched[key] = re.compile(pattern).fullmatch(body, first, stop) is not None
        if not self.matched[key]:
            return None

        if width is None:
            return (stop, stop) if not lead else None
        if width == "*":
            if lead:
                return None if left else (stop, stop)
            end = self.word[stop]
            # A negative width pads on the right. In the last value that is all the spaces left.
            if last and end == size:
                return end, end
            return (stop, end) if pad_right or left else (stop, stop)
        special = body[stop - 1] in "nNfF" and conversion not in "xXp"  # inf and nan are padded with spaces
        if "0" in flags and not left and not special and not (precise and conversion in "diouxX"):
            return (stop, stop) if not lead and length >= width else None
        if left:
            end = stop + max(width - length, 0)
            return (end, end) if not lead and end <= size and self.word[stop] >= end else None
        return (stop, stop) if lead == max(width - length, 0) else None

    def count(self, pad_right=False, open_end=False):
        """Fill self.after[i][pos], the ways (up to 2) that values i onwards split body[pos:].

        With open_end, count instead whether the line stops inside a text value that is still to close: the
        last value of a message always may, and any other one when no quote followed by a space is left.
        """
        body, size = self.body, len(self.body)
        rest = len(body.rstrip())
        after = [0 if open_end else int(pos >= rest) for pos in range(size + 1)]
        self.after = [after]
        for index in range(len(self.specs) - 1, -1, -1):
            ways = [0] * (size + 1)
            if self.specs[index][3] == "s":
                later, closable = 0, False  # ways through, and whether there is, a closing quote further right
                last = index == len(self.specs) - 1
                for pos in range(size - 1, -1, -1):
                    close = pos + 2
                    if close < size and body[close] == '"' and (close + 1 == size or body[close + 1] == " "):
                        later = min(2, later + after[close + 1])
                        closable = closable or close + 1 < size  # one followed by more values
                    if body.startswith(' "', pos):
                        ways[pos] = 1 if open_end and (last or not closable) else later
            else:
                total = [0]
                for value in after:
                    total.append(total[-1] + value)
                for pos in range(size):
                    if body[pos] == " ":
                        ends = self.ends(index, pos + 1, pad_right)
                        if ends:
                            ways[pos] = min(2, total[ends[1] + 1] - total[ends[0]])
            after = ways
            self.after.append(after)
        self.after.reverse()
        return after[self.start]

    def split(self, pad_right):
        """The values and where they stop, once count() has found exactly one way."""
        body, size, pos, values = self.body, len(self.body), self.start, []
        for index, spec in enumerate(self.specs):
            after = self.after[index + 1]
            if spec[3] == "s":
                end = next(
                    q + 1
                    for q in range(pos + 2, size)
                    if body[q] == '"' and (q + 1 == size or body[q + 1] == " ") and after[q + 1]
                )
                values.append(body[pos + 2 : end - 1])
            else:
                first, last = self.ends(index, pos + 1, pad_right)
                end = next(e for e in range(first, last + 1) if after[e])
                values.append(body[pos + 1 : end])
            pos = end
        return values, pos


def fill(fmt, values, newline="\n"):
    values = iter(values)
    body = re.sub(r"\r?\n", lambda _: newline, fmt[len(tag_of(fmt)) :])
    return SPECIFIER.sub(lambda m: "%" if m.group(0) == "%%" else next(values), body)


def split_line(text):
    """A line, or several joined, as (body, colour codes left at its end, line ending)."""
    body = text.rstrip("\r\n")
    end = len(body)
    while True:
        at = body.rfind("\x1b", 0, end)
        if at < 0 or not ANSI.fullmatch(body, at, end):
            return body[:end], body[end:], text[len(body) :]
        end = at


def message_of(body, rows):
    """The match of a known code at the start of a message and its row, or (None, None)."""
    prefix = PREFIX.match(body)
    code = CODE.match(body, prefix.end())
    row = rows.get(code.group(1)) if code else None
    level = prefix.group("level")
    if row is None or (level and LEVEL_LETTERS.get(level) != row["level"]):
        return None, None
    return code, row


def decode_message(text, rows):
    """Decode a message, its line ending included. Returns the new text and whether a value is still open."""
    body, colour, ending = split_line(text)
    code, row = message_of(body, rows)
    if not code:
        return text, False
    fmt = row["format"]
    values = Values(fmt, body, code.end())
    pad_right = False
    ways = values.count()
    if not ways and any(spec[1] == "*" for spec in values.specs):
        pad_right = True
        ways = values.count(pad_right)
    if ways == 1:
        found, stop = values.split(pad_right)
        newline = "\r\n" if ending.endswith("\r\n") else "\n"
        return body[: code.start()] + fill(fmt, found, newline) + body[stop:] + colour + ending, False
    if ways:
        return f"{body}{colour} [log_codes: values are ambiguous for {fmt!r}]{ending}", False
    if values.count(open_end=True):
        return text, True
    return f"{body}{colour} [log_codes: values do not fit {fmt!r}]{ending}", False


class Decoder:
    """Decodes a log line by line, holding back a message whose text value goes on to the next line."""

    def __init__(self, rows):
        self.rows = rows
        self.held = []

    def flush(self):
        """Give up on a held message: its lines as they came."""
        text, self.held = "".join(self.held), []
        return text

    def starts_message(self, line):
        body = split_line(line)[0]
        if PREFIX.match(body).group("level"):
            return True
        # Without a header on the held message, a known code is all that marks the next one.
        if PREFIX.match(self.held[0]).group("level"):
            return False
        return message_of(body, self.rows)[0] is not None

    def too_long(self, text):
        message = split_line(text[PREFIX.match(text).end() :])[0]
        return len(message.replace("\r\n", "\n")) > MAX_MESSAGE

    def push(self, line):
        """Take one line with its ending; return what can be printed now."""
        out = ""
        if self.held:
            if not self.starts_message(line):
                self.held.append(line)
                text = "".join(self.held)
                if self.too_long(text):
                    return self.flush()
                decoded, is_open = decode_message(text, self.rows)
                if not is_open:
                    self.held = []
                    return decoded
                return self.flush() if len(self.held) >= MAX_LINES else ""
            out = self.flush()
        decoded, is_open = decode_message(line, self.rows)
        # A line without an ending is the last one; there is nothing to wait for.
        if is_open and line.endswith("\n") and not self.too_long(line):
            self.held = [line]
            return out
        return out + decoded


def decode_line(text, rows):
    """Decode a whole piece of log: one line, or the lines of one message."""
    decoder = Decoder(rows)
    lines = re.findall(r"[^\n]*\n|[^\n]+$", text)
    return "".join(map(decoder.push, lines)) + decoder.flush()


def cmd_list(args):
    rows = {}
    for elf in args.elf:
        for level, fmt in symbol_messages(Path(elf).read_bytes()):
            if level in LEVELS:
                add_row(
                    rows,
                    {
                        "code": code_of(level, fmt),
                        "level": level,
                        "format": fmt,
                        "source": "",
                    },
                )
    repo = Path(__file__).resolve().parent.parent
    strings = source_strings(*(args.src or [repo / "src", repo / "variants"]))
    for row in rows.values():
        row["source"] = find_source(row["format"], strings)
    write_list(rows, args.output)
    unplaced = sum(not row["source"] for row in rows.values())
    print(f"{len(rows)} messages, {unplaced} without a source file", file=sys.stderr)
    if not rows:
        print(
            "log_codes: no coded messages; is this the .elf of a build with MESHTASTIC_LOG_CODE_*?",
            file=sys.stderr,
        )


def cmd_check(args):
    rows = read_list(args.list)
    failed = False
    for image in args.image:
        data = loaded_bytes(Path(image).read_bytes())
        found = {m.decode() for m in IMAGE_CODE.findall(data)}
        missing = sorted(found - rows.keys())
        print(f"{image}: {len(found)} codes, {len(missing)} not in the list")
        for code in missing:
            print(f"  ~{code}")
        # A list with messages but an image without codes usually means a .hex or .uf2 was passed.
        failed = failed or bool(missing) or bool((rows or args.require_codes) and not found)
    if failed:
        raise LogCodeError("codes missing from the list, or none found")


def cmd_merge(args):
    rows = read_list(args.old)
    before = len(rows)
    for row in read_list(args.new).values():
        add_row(rows, row)
    write_list(rows, args.output or args.old)
    print(f"{len(rows) - before} rows added, {len(rows)} in total", file=sys.stderr)


def cmd_decode(args):
    decoder = Decoder(read_list(args.list))
    handle = open(args.log, "rb") if args.log else sys.stdin.buffer
    lines = queue.Queue(maxsize=1000)

    def read():
        for raw in iter(handle.readline, b""):
            lines.put(raw)
        lines.put(b"")

    # Reading on a thread lets a held message go out when the log falls quiet.
    threading.Thread(target=read, daemon=True).start()
    while True:
        try:
            raw = lines.get(timeout=HOLD_SECONDS if decoder.held else None)
        except queue.Empty:
            raw = None  # nothing for a while
        sys.stdout.write(decoder.push(raw.decode("utf-8", "replace")) if raw else decoder.flush())
        sys.stdout.flush()
        if raw == b"":  # end of input
            break


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    commands = parser.add_subparsers(dest="command", required=True)

    cmd = commands.add_parser("list", help="write the list of an image's messages")
    cmd.add_argument("elf", nargs="+")
    cmd.add_argument("-o", "--output")
    cmd.add_argument(
        "--src", action="append", help="where to look for the source files"
    )
    cmd.set_defaults(run=cmd_list)

    cmd = commands.add_parser("check", help="check images against a list")
    cmd.add_argument("list")
    cmd.add_argument("image", nargs="+", help=".elf, .bin or any file of strings")
    cmd.add_argument(
        "--require-codes", action="store_true", help="fail an image without any code"
    )
    cmd.set_defaults(run=cmd_check)

    cmd = commands.add_parser("merge", help="add a new list's rows to an old one")
    cmd.add_argument("old")
    cmd.add_argument("new")
    cmd.add_argument("-o", "--output", help="default: rewrite the old list")
    cmd.set_defaults(run=cmd_merge)

    cmd = commands.add_parser("decode", help="decode a log")
    cmd.add_argument("list")
    cmd.add_argument("log", nargs="?")
    cmd.set_defaults(run=cmd_decode)

    args = parser.parse_args(argv)
    sys.stdout.reconfigure(errors="replace", newline="")  # line endings go out as they came in
    try:
        args.run(args)
    except LogCodeError as error:
        print(f"log_codes: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
