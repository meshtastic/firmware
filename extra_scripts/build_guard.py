#!/usr/bin/env python3
# trunk-ignore-all(ruff/F821)
# trunk-ignore-all(flake8/F821): For SConstruct imports
#
# Makes concurrent local builds safe, whoever starts them (CLI, IDE, MCP, agents).
#
# pioarduino's HybridCompile keeps one copy of the Arduino framework and its rebuilt
# IDF libs in the shared packages dir, but records which custom_sdkconfig they were
# built for in <project>/sdkconfig.defaults. With several checkouts that record goes
# stale: an identical config is rebuilt for no reason, or, worse, a checkout links
# against libs another one built with a different config.
#
#   1. One build at a time per checkout and env, and one ESP32 build at a time per
#      packages dir.
#   2. A copy of the record is kept inside the libs package and restored before the
#      platform compares it. Reinstalling the package drops the copy with it, so a
#      checkout without this script cannot leave a wrong one behind.
#   3. Warn if sources changed while the build was running.
#
# Does nothing in CI, where a job builds one env in a fresh install. The firmware build
# container only gets GITHUB_ACTIONS passed in, not CI, so both are checked.
#
# Must be the first pre: script, before anything touches the framework packages.
import atexit
import os
import shutil
import sys
import time
from pathlib import Path

Import("env")

# HybridCompile runs a nested "pio run" once the IDF libs are done. It inherits this
# variable and must not wait for the locks its parent is holding.
NESTED = "MESHTASTIC_BUILD_GUARD"
LIBS_PACKAGE = "framework-arduinoespressif32-libs"
RECORD = "meshtastic-sdkconfig.defaults"


def try_lock(path):
    path.parent.mkdir(parents=True, exist_ok=True)
    handle = open(path, "a+b")
    try:
        if os.name == "nt":
            import msvcrt

            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl

            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        handle.close()
        return None
    return handle


def lock(path):
    # Held until this process exits; the OS releases it even after a crash.
    handle = try_lock(path)
    if not handle:
        print("Waiting for another build to finish (%s)" % path, flush=True)
        while not handle:
            time.sleep(1)
            handle = try_lock(path)
    return handle


# copy2 keeps the mtime: esp32_pre.py and save_record() both take a record that is newer
# than the libs as a sign that the compile it announced never finished.
def restore_record(libs, local):
    if not (libs / "sdkconfig").exists():
        return  # stock libs, the platform does not consult the record
    if (libs / RECORD).exists():
        shutil.copy2(libs / RECORD, local)
    elif local.exists():
        local.unlink()  # unknown origin: rebuild once instead of trusting it


def save_record(libs, local):
    built = libs / "sdkconfig"  # written last by a completed compile
    if not built.exists() or not local.exists():
        return
    if local.stat().st_mtime <= built.stat().st_mtime:
        shutil.copy2(local, libs / RECORD)


def source_mtimes(project):
    mtimes = {}
    for top in ("src", "variants"):
        for folder, _, names in os.walk(project / top):
            for name in names:
                path = os.path.join(folder, name)
                try:
                    mtimes[path] = os.path.getmtime(path)
                except OSError:
                    pass  # deleted while walking
    return mtimes


def warn_if_sources_changed(project, before):
    # Comparing both ways also catches files that were added or deleted.
    changed = set(before.items()) ^ set(source_mtimes(project).items())
    if changed:
        sys.stderr.write(
            "\nWARNING: %s changed during this build. "
            "Do not trust the result, build again.\n" % min(changed)[0]
        )


in_ci = os.environ.get("CI") or os.environ.get("GITHUB_ACTIONS")

if not in_ci and not os.environ.get(NESTED):
    config = env.GetProjectConfig()
    project = Path(env.subst("$PROJECT_DIR"))
    workspace = Path(config.get("platformio", "workspace_dir"))
    guard_locks = [lock(workspace / ("build-%s.lock" % env["PIOENV"]))]

    if env.PioPlatform().name == "espressif32":
        # Resolved, so that checkouts reaching it through different links share the lock.
        packages = Path(config.get("platformio", "packages_dir")).resolve()
        guard_locks.append(lock(packages.with_name(packages.name + ".esp32.lock")))
        # The package list was read before the lock was taken, possibly while another
        # build was reinstalling the framework.
        env.PioPlatform().pm.memcache_reset()
        libs = packages / LIBS_PACKAGE
        local = project / "sdkconfig.defaults"
        restore_record(libs, local)
        atexit.register(save_record, libs, local)

    atexit.register(warn_if_sources_changed, project, source_mtimes(project))
    os.environ[NESTED] = "1"
    env["ENV"][NESTED] = "1"
