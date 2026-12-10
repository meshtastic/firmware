#!/usr/bin/env python3
# trunk-ignore-all(ruff/F821)
# trunk-ignore-all(flake8/F821): For SConstruct imports
"""Pre-build script: embed the ESP32-C6 coprocessor firmware into the flash image.

Registered as a ``pre:`` extra_script for CrowPanel Advanced ESP32-P4 variants
that use the ``crowpanel-p4-16MB-c6.csv`` partition table.  Resolves the
partition CSV itself (``$PARTITIONS_TABLE_CSV`` is unavailable at pre-script
time), locates the ``c6fw`` data partition, copies the bundled C6 image into
the build directory, and appends it to ``FLASH_EXTRA_IMAGES`` so both upload
and factory merge-bin include it.
"""

import glob
import os
import re
import sys

Import("env")  # noqa: F821

EXPECTED_CSV = "crowpanel-p4-16MB-c6.csv"
ESP_IMAGE_MAGIC = 0xE9


def resolve_partitions_csv(env):
    raw = env.GetProjectOption("board_build.partitions", None)
    if raw is None:
        return None
    if os.path.isabs(raw):
        return raw
    candidates = [
        os.path.join(str(env.subst("$PROJECT_DIR")), raw),
        os.path.join(str(env.subst("$FRAMEWORK_DIR")), "tools", "partitions", raw),
    ]
    for c in candidates:
        if os.path.isfile(c):
            return c
    return None


def find_c6fw_offset(csv_path):
    with open(csv_path) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            tokens = [t.strip() for t in line.split(",")]
            if len(tokens) >= 5 and tokens[0] == "c6fw":
                return int(tokens[3], 16)
    return None


def read_app_version(image_path):
    with open(image_path, "rb") as f:
        header = f.read(4096)
    if len(header) < 1 or header[0] != ESP_IMAGE_MAGIC:
        return None
    matches = re.findall(rb"[ -~]{4,}", header[32:372])
    return matches[0].decode() if matches else "unknown"


def find_c6_image(env):
    """Locate the C6 image in the installed framework-arduinoespressif32-libs package."""
    framework_dir = ""
    try:
        framework_dir = env.PioPlatform().get_package_dir("framework-arduinoespressif32")
    except Exception:
        pass
    if not framework_dir:
        framework_dir = str(env.subst("$FRAMEWORK_DIR"))
    hosted_dir = os.path.join(os.path.dirname(framework_dir), "framework-arduinoespressif32-libs", "hosted")
    pattern = os.path.join(hosted_dir, "esp32c6-v*.bin")
    matches = glob.glob(pattern)
    if not matches:
        return None
    if len(matches) == 1:
        return matches[0]
    def version_key(path):
        m = re.search(r"esp32c6-v(\d+)\.(\d+)\.(\d+)\.bin$", os.path.basename(path))
        return tuple(int(x) for x in m.groups()) if m else (0, 0, 0)
    return max(matches, key=version_key)


def main():
    csv_path = resolve_partitions_csv(env)
    if csv_path is None:
        print("[c6-flash-image] board_build.partitions not resolved, skipping.")
        return

    if os.path.basename(csv_path) != EXPECTED_CSV:
        print(
            f"[c6-flash-image] partition table is '{os.path.basename(csv_path)}', "
            f"expected '{EXPECTED_CSV}', skipping."
        )
        return

    c6fw_offset = find_c6fw_offset(csv_path)
    if c6fw_offset is None:
        print(f"[c6-flash-image] no 'c6fw' row in {csv_path}, skipping.")
        return

    src = find_c6_image(env)
    if src is None:
        print(
            "[c6-flash-image] ERROR: no esp32c6-v*.bin found in framework hosted dir.\n"
            "  Ensure the espressif32 platform is installed.",
            file=sys.stderr,
        )
        env.Exit(1)
        return

    version = read_app_version(src)
    if version is None:
        print(
            f"[c6-flash-image] ERROR: bad image magic in {src}",
            file=sys.stderr,
        )
        env.Exit(1)
        return

    build_dir = env.subst("$BUILD_DIR")
    os.makedirs(build_dir, exist_ok=True)
    dst = os.path.join(build_dir, "c6fw.bin")

    import shutil

    shutil.copy2(src, dst)

    size = os.path.getsize(dst)
    print(
        f"[c6-flash-image] c6fw.bin v{version} ({size} bytes) -> "
        f"offset 0x{c6fw_offset:x}"
    )

    env.Append(FLASH_EXTRA_IMAGES=[(hex(c6fw_offset), dst)])
    env.Append(CPPDEFINES=[("C6_TARGET_FW", version)])


main()
