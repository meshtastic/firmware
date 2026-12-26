#!/usr/bin/env python3
"""List, check, merge and decode the log codes of builds made with MESHTASTIC_LOG_CODE_* (src/LogCode.h).

  log_codes.py list firmware.elf -o log-codes.csv       messages coded in an image
  log_codes.py check log-codes.csv firmware.elf         fail on a clash or a code missing from the list
  log_codes.py merge released.csv log-codes.csv         add new rows to the first list; none are ever removed
  log_codes.py decode LIST... [capture.log]             print a log (or stdin) with the messages in full

A code is decoded only where the device puts one, at the start of a message: after the log line's
prefix and tag, if it has them. The device's own syslog header and what "dmshell_client.py --peer-log"
writes count as prefixes, the latter if the thread name is one word. Values are not escaped on the
device, so a line that can be split into values in more than one way is left as it is, with a note. A
coded message is always one line: the device sends 0x1E for a line break inside a value, and decode
turns it back. A message whose text value is not closed on its line was cut: it is called incomplete.

The device ends each coded line with " ~v<version>", or " ~V<version>" if the message lost text to a
buffer: that one is left as it is, as incomplete. A build from another repository than meshtastic/firmware
adds "@owner/repo" to it. decode takes the version off and reads the line with the list whose file name
holds it, and no other: a code missing there is noted and left. A LIST is a .csv file or a folder of them.
For a version that none of them names, such as a fork's own build, the lists of the same release ("2.8.4")
are used, else all the lists given, and that is noted once.
"""

import argparse
import csv
import os
import re
import shutil
import struct
import sys
from pathlib import Path

ALPHABET = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_"
FIELDS = ("code", "level", "format", "source")
LEVELS = "DIWE"

# The sixth character holds the last two bits of the hash, so it is 0-3. That also keeps a
# destructor name in an image or a log, such as "~String", from being taken for a code.
PATTERN = r"~([0-9A-Za-z_-]{5}[0-3])"
# In a log, a space or the end of the line follows a code, as in src/LogCode.h.
CODE = re.compile(PATTERN + r"(?![^ \r\n])")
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
# What Syslog::_sendLog() sends before a message. A header added by a syslog server is not read.
SYSLOG = r"<(?P<pri>\d{1,3})>1 - [^\n]*? - - - (?:\ufeff| )\[\d+\]: "
# What format_peer_log_record() in bin/dmshell_client.py writes before the level. The thread name follows that.
PEER_LOG = r"\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d{3} node_time=\d+ "
PREFIX = re.compile(
    rf"(?:{SYSLOG}|(?P<peer>{PEER_LOG}))?(?:{ANSI.pattern})*"
    rf"(?:(?P<level>DEBUG|INFO |WARN |ERROR|CRIT |TRACE|HEAP ) (?:{ANSI.pattern})*"
    r"(?(peer)\S+ |\| (?:\?\?:\?\?:\?\?|\d\d:\d\d:\d\d) \d+(?:\.\d+)? ))?"
    r"(?:\[heap \d+\] )?(?:\[[^\]\x1b]*\] )?"
    rf"(?:{ANSI.pattern})*"
)
# What the device sends for a line break inside a value, so that a coded message stays one line.
BREAK = "\x1e"
# A version as bin/readprops.py makes it: "2.8.4.1555946", or "2.8.4" without git. "-d" would mark a dirty tree.
VERSION = r"(\d+\.\d+\.\d+)(?:\.[0-9a-f]{7,40})?(?:-d)?"
REPO = r"[\w.-]+/[\w.-]+"
# What src/LogCode.h ends a coded line with, "V" for a message that was cut. Only the last on a line counts:
# a value may hold such text.
# Groups: the mark, the version, its release, and the repository a fork adds.
LINE_VERSION = re.compile(rf" ~([vV])({VERSION})(?:@({REPO}))?$")
FILE_VERSION = re.compile(rf"(?<![\d.]){VERSION}")
LEVEL_LETTERS = {"DEBUG": "D", "INFO ": "I", "WARN ": "W", "ERROR": "E"}
# The syslog severity each level is sent with (SYSLOG_* in src/DebugConfiguration.h).
SEVERITY_LETTERS = {7: "D", 6: "I", 4: "W", 3: "E"}
# Longer than any specifier printf takes in practice; a list with one is refused rather than parsed slowly.
LONGEST_SPECIFIER = 32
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
        reader = csv.DictReader(handle)
        if reader.fieldnames and not {"code", "level", "format"} <= set(reader.fieldnames):
            raise LogCodeError(f"{path}: not a list of log codes")
        if reader.fieldnames and len(set(reader.fieldnames)) != len(reader.fieldnames):
            raise LogCodeError(f"{path}: two columns share a name, and one would be lost")
        for row in reader:
            if any(len(spec) > LONGEST_SPECIFIER for spec in SPECIFIER.findall(row["format"])):
                raise LogCodeError(f"{path}: ~{row['code']} has a specifier no printf takes")
            if row["code"] != code_of(row["level"], row["format"]):
                raise LogCodeError(
                    f"{path}: ~{row['code']} does not match its message {row['format']!r}"
                )
            add_row(rows, row)
    return rows


# Stands for a code that the lists merged for a fallback give more than one message.
CLASH = {"clash": True}


def merge_rows(lists):
    """One set of rows from several lists; a code they disagree on maps to CLASH."""
    merged = {}
    for rows in lists:
        for code, row in rows.items():
            old = merged.setdefault(code, row)
            if old is not CLASH and (old["level"], old["format"]) != (row["level"], row["format"]):
                merged[code] = CLASH
    return merged


def read_lists(paths):
    """All rows of the lists, and those of each version a file name holds. A folder gives its .csv files."""
    lists, versions = [], {}
    for path in map(Path, paths):
        files = sorted(path.glob("*.csv")) if path.is_dir() else [path]
        if not files:
            raise LogCodeError(f"{path}: no lists in this folder")
        for file in files:
            found = read_list(file)
            lists.append(found)
            named = [match.group(0) for match in FILE_VERSION.finditer(file.name)]
            if named:
                merged = versions.setdefault(named[-1], {})
                for row in found.values():
                    add_row(merged, row)
    return merge_rows(lists), versions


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
                if first > at:  # padded on the left
                    return first + 1, first + 1
                end = self.word[at + 1]
                if last and end == size:  # padded on the right, with all the spaces left
                    return end, end
                return (at + 1, end) if pad_right or left else (at + 1, at + 1)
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

        With open_end, count instead whether the line stops inside a text value that is not closed: the
        last value of a message always may, and any other one when no quote followed by a space is left.
        """
        body, size = self.body, len(self.body)
        rest = len(body.rstrip(" \t\r"))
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
    values = (value.replace(BREAK, newline) for value in values)
    body = re.sub(r"\r?\n", lambda _: newline, fmt[len(tag_of(fmt)) :])
    return SPECIFIER.sub(lambda m: "%" if m.group(0) == "%%" else next(values), body)


def split_line(text):
    """A line as (body, colour codes left at its end, line ending)."""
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
    level, pri = prefix.group("level"), prefix.group("pri")
    if row is None or (level and LEVEL_LETTERS.get(level) != row["level"]):
        return None, None
    if pri and SEVERITY_LETTERS.get(int(pri) & 7) != row["level"]:
        return None, None
    return code, row


def release_rows(versions, release, releases=None):
    """The merged rows of the lists of one release, or None; kept in releases, if given, for the next line."""
    if releases is not None and release in releases:
        return releases[release]
    same = [rows_of for named, rows_of in versions.items() if FILE_VERSION.match(named).group(1) == release]
    merged = merge_rows(same) if same else None
    if releases is not None:
        releases[release] = merged
    return merged


def decode_line(line, rows, versions=None, noted=None, releases=None):
    """Decode one line, its ending included. Unknown codes stay; what cannot be told is noted, not guessed.

    versions maps a version to its rows. A line's version that is not in it is noted, once if noted is a set.
    releases, a dict, keeps each release's merged lists from line to line.
    """
    body, colour, ending = split_line(line)
    version = LINE_VERSION.search(body)
    text = body[: version.start()] if version else body
    start = CODE.match(text, PREFIX.match(text).end())
    if not start:
        return line
    note = ""
    if version and versions is not None:
        name, release = version.group(2), version.group(3)
        where = f"{name} of {version.group(4)}" if version.group(4) else name
        if name in versions:
            # Another version may use the code for another message, so its lists are no help.
            rows = versions[name]
            if start.group(1) not in rows:
                return f"{body}{colour} [log_codes: not in the lists for version {where}]{ending}"
        else:
            # A build of the same release, such as a fork's with a pin moved, most likely shares its messages.
            same = release_rows(versions, release, releases)
            if same is not None:
                rows = same
            if noted is None or name not in noted:
                used = f"the lists for {release}" if same is not None else "the lists given"
                note = f" [log_codes: no list for version {where}, using {used}]"
                if noted is not None:
                    noted.add(name)
    unchanged = f"{body}{colour}{note}{ending}"
    if rows.get(start.group(1)) is CLASH:
        return f"{body}{colour} [log_codes: the lists disagree on ~{start.group(1)}]{note}{ending}"
    code, row = message_of(text, rows)
    if not code:
        return unchanged
    fmt = row["format"]
    if version and version.group(1) == "V":
        # What is left can look whole: "12" of a cut 1234567890.
        return f"{body}{colour} [log_codes: message is incomplete: {fmt!r}]{note}{ending}"
    values = Values(fmt, text, code.end())
    ways = values.count()
    found = values.split(False) if ways == 1 else None
    if any(spec[1] == "*" for spec in values.specs):
        # A star width may also pad on the right; where both readings fit and differ, the line is ambiguous.
        right = values.count(True)
        if right == 1 and (not ways or values.split(True) == found):
            ways, found = 1, values.split(True)
        elif right:
            ways = 2
    if ways == 1:
        found, stop = found
        newline = "\r\n" if ending.endswith("\r\n") else "\n"
        return text[: code.start()] + fill(fmt, found, newline) + text[stop:] + colour + note + ending
    if ways:
        problem = f"values are ambiguous for {fmt!r}"
    elif values.count(open_end=True):
        problem = f"message is incomplete: {fmt!r}"
    else:
        problem = f"values do not fit {fmt!r}"
    return f"{body}{colour} [log_codes: {problem}]{note}{ending}"


def list_rows(images, src=None):
    """The rows for the messages coded in ELF files, given as their bytes."""
    rows = {}
    for data in images:
        for level, fmt in symbol_messages(data):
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
    strings = source_strings(*(src or [repo / "src", repo / "variants"]))
    for row in rows.values():
        row["source"] = find_source(row["format"], strings)
    return rows


def report_rows(rows):
    unplaced = sum(not row["source"] for row in rows.values())
    print(f"{len(rows)} messages, {unplaced} without a source file", file=sys.stderr)


def check_image(name, data, rows, require_codes=False):
    """Whether every code found in the image is listed, and some are there if there should be."""
    found = {m.decode() for m in IMAGE_CODE.findall(loaded_bytes(data))}
    missing = sorted(found - rows.keys())
    print(f"{name}: {len(found)} codes, {len(missing)} not in the list")
    for code in missing:
        print(f"  ~{code}")
    # A list with messages but an image without codes usually means a .hex or .uf2 was passed.
    return not missing and bool(found or not (rows or require_codes))


def list_path(build_dir, progname, version):
    """Where a build writes its list: beside the image, with the version in the name for decode to find."""
    name = progname if version in progname else f"{progname}-{version}"
    return f"{build_dir}/{name}.log-codes.csv"


def post_link(elf, out, lib_compile_flag="", defines=()):
    """bin/platformio-custom.py's step after a link: write the list and check the image against it.

    Returns 1 to fail the build. lib_compile_flag and defines are SCons's ARDUINO_LIB_COMPILE_FLAG and
    CPPDEFINES.
    """
    if lib_compile_flag == "Build":
        return 0  # pioarduino's placeholder link, which holds none of the firmware
    muted = any("DEBUG_MUTE" in (define, define[0]) for define in defines)
    try:
        data = Path(elf).read_bytes()
        rows = list_rows([data])
        report_rows(rows)
        if not check_image(elf, data, rows):  # before writing: a failed build keeps the last good list
            raise LogCodeError("codes missing from the list, or none found")
        if rows:  # an empty list would only hide that there is none
            write_list(rows, out)
    except (LogCodeError, OSError) as error:
        print(f"log_codes: {error}", file=sys.stderr)
        return 1
    if not rows and not muted:
        # Not a failure: a compiler older than C++20 builds every level as text, as documented.
        print(
            f"log_codes: warning: nothing in {elf} is coded, so there is no list; "
            "codes need C++20, and the file read must hold the program's symbols",
            file=sys.stderr,
        )
    return 0


def cmd_list(args):
    rows = list_rows((Path(elf).read_bytes() for elf in args.elf), args.src)
    write_list(rows, args.output)
    report_rows(rows)
    if not rows:
        print(
            "log_codes: no coded messages; is this the .elf of a build with MESHTASTIC_LOG_CODE_*?",
            file=sys.stderr,
        )


def cmd_check(args):
    rows = read_list(args.list)
    failed = False
    for image in args.image:
        if not check_image(image, Path(image).read_bytes(), rows, args.require_codes):
            failed = True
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
    lists, logs = [args.list], []
    for path in args.more:
        (lists if path.endswith(".csv") or os.path.isdir(path) else logs).append(path)
    if len(logs) > 1:
        raise LogCodeError(f"one log at a time: {', '.join(logs)}")
    rows, versions = read_lists(lists)
    noted, releases = set(), {}
    handle = open(logs[0], "rb") if logs else sys.stdin.buffer
    for raw in iter(handle.readline, b""):
        line = raw.decode("utf-8", "replace")
        sys.stdout.write(decode_line(line, rows, versions, noted, releases))
        sys.stdout.flush()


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
    cmd.add_argument("list", help="a list, or a folder of lists")
    cmd.add_argument(
        "more", nargs="*", help="more lists or folders, and at most one log; else stdin"
    )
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
