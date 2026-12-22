#!/usr/bin/env python3
"""List, check, merge and decode the log codes of builds made with MESHTASTIC_LOG_CODE_* (src/LogCode.h).

  log_codes.py list firmware.elf -o log-codes.csv       messages coded in an image
  log_codes.py check log-codes.csv firmware.elf         fail on a clash or a code missing from the list
  log_codes.py merge released.csv log-codes.csv         add new rows to the first list; none are ever removed
  log_codes.py decode log-codes.csv [capture.log]       print a log (or stdin) with the messages in full
"""

import argparse
import csv
import re
import struct
import sys
from pathlib import Path

ALPHABET = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_"
FIELDS = ("code", "level", "format", "source")
LEVELS = "DIWE"

# The sixth character holds the last two bits of the hash, so it is 0-3. That also keeps a
# destructor name in an image or a log, such as "~String", from being taken for a code.
PATTERN = r"~([0-9A-Za-z_-]{5}[0-3])"
CODE = re.compile(PATTERN + r"(?![0-9A-Za-z_-])")
# In an image a coded string ends there, or goes on with its first specifier.
IMAGE_CODE = re.compile(PATTERN.encode() + rb'(?=\x00| "?%)')
# logcode::Msg<level, format...>::value, as mangled by GCC and Clang.
SYMBOL = re.compile(rb"_ZN7logcode3MsgILc(n?\d+)EJ((?:Lcn?\d+E)*)EE5valueE")
SPECIFIER = re.compile(r"%[-+ #0-9.*'hljztLq]*[A-Za-z%]")
ANSI = re.compile("(\x1b\\[[0-9;]*m)")
# A message's values end at the end of the line or at the next code. Quotes in a value are not
# escaped on the device, so a value spelling out a whole such ending is read as one.
END = r"(?=\s*$|\s*~[0-9A-Za-z_-]{5}[0-3](?![0-9A-Za-z_-]))"
NUMBERS = {
    "d": r"[-+]?\d+",
    "i": r"[-+]?\d+",
    "u": r"\d+",
    "o": r"[0-7]+",
    "x": r"(?:0x)?[0-9a-f]+",
    "X": r"(?:0X)?[0-9A-F]+",
    "p": r"(?:0x)?[0-9a-fA-F]+|\(nil\)",
}
FLOAT = r"[-+]?(?:(?:0[xX])?[0-9a-fA-F]+(?:\.[0-9a-fA-F]*)?(?:[eEpP][-+]?\d+)?|inf|INF|nan|NAN)"


class LogCodeError(Exception):
    pass


def code_of(level, fmt):
    """The six characters src/LogCode.h derives from a level letter and format string."""
    value = 2166136261
    for byte in f"{level}|{fmt}".encode("utf-8", "surrogateescape"):
        value = ((value ^ byte) * 16777619) & 0xFFFFFFFF
    return "".join(ALPHABET[(value >> shift) & 63] for shift in range(0, 36, 6))


def tag_of(fmt):
    """A leading "[Tag] ", which stays in front of the code on the device."""
    match = re.match(r"\[[^\]%]{0,22}\] ", fmt)
    return match.group(0) if match and match.group(0).index("]") < 24 else ""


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


def write_list(rows, path):
    handle = (
        open(path, "w", newline="", encoding="utf-8", errors="surrogateescape")
        if path
        else sys.stdout
    )
    writer = csv.DictWriter(handle, FIELDS, lineterminator="\n")
    writer.writeheader()
    writer.writerows(rows[code] for code in sorted(rows))
    if path:
        handle.close()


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


def values_pattern(fmt):
    parts = []
    for spec in specifiers(fmt):
        conversion = spec[-1]
        if conversion == "s":
            parts.append(r' "(.*?)"')
            continue
        value = "." if conversion == "c" else f"(?:{NUMBERS.get(conversion, FLOAT)})"
        # A width pads with spaces, after the value with the "-" flag and before it otherwise.
        left = re.match(r"%[-+ #0']*-", spec)
        parts.append(f" ({value} *)" if left else f" ( *{value})")
    return re.compile("".join(parts) + END)


def fill(fmt, values):
    values = iter(values)
    body = fmt[len(tag_of(fmt)) :].rstrip("\n")
    return SPECIFIER.sub(lambda m: "%" if m.group(0) == "%%" else next(values), body)


def decode_text(text, rows):
    """Decode a piece of one line. Returns the new text and the formats whose values did not fit."""
    out, bad, done = [], [], 0
    for match in CODE.finditer(text):
        row = rows.get(match.group(1))
        if match.start() < done or row is None:
            continue
        values = values_pattern(row["format"]).match(text, match.end())
        if values is None:
            bad.append(row["format"])
            continue
        out.append(text[done : match.start()] + fill(row["format"], values.groups()))
        done = values.end()
    out.append(text[done:])
    return "".join(out), bad


def decode_line(line, rows):
    body = line.rstrip("\r\n")
    parts, bad = ANSI.split(body), []
    for index in range(0, len(parts), 2):
        parts[index], failed = decode_text(parts[index], rows)
        bad += failed
    notes = "".join(f" [log_codes: values do not fit {fmt!r}]" for fmt in bad)
    return "".join(parts) + notes + line[len(body) :]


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
        failed = failed or bool(missing) or bool(rows and not found)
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
    rows = read_list(args.list)
    handle = open(args.log, "rb") if args.log else sys.stdin.buffer
    for raw in iter(handle.readline, b""):
        sys.stdout.write(decode_line(raw.decode("utf-8", "replace"), rows))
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
    sys.stdout.reconfigure(errors="replace")
    try:
        args.run(args)
    except LogCodeError as error:
        print(f"log_codes: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
