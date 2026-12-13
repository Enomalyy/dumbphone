#!/usr/bin/env python3
"""qemu_boot.py — headless boot assertion for the ESP32-S3 image (Phase 0).

Mirrors `idf.py qemu` with the board-true memory size: builds the flash image
via esptool (like idf_py does), burns the IDF-default eFuse image, then boots
in qemu-system-xtensa with `-m 8M` (the N16R8 board's 8 MB of PSRAM — 32 MB is
wrong for this hardware and trips the PSRAM address wrap on the pre-fix
qemu builds).  asserts the UART output contains the boot lines the roadmap
asks for.

Usage: qemu_boot.py [--firmware-dir DIR] [--timeout SECS]
"""

import argparse
import os
import re
import subprocess
import sys

FW_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))



BUILD_INPUT_EXTS = (
    ".c", ".h", ".cpp", ".hpp", ".cc", ".cxx", ".S", ".s", ".inc",
    ".cmake", ".ld", ".lf",
    ".ttf", ".otf", ".bin", ".pem", ".crt", ".der",
)

BUILD_INPUT_NAMES = frozenset((
    "CMakeLists.txt",
    "Kconfig",
    "Kconfig.projbuild",
    "idf_component.yml",
    "sdkconfig",
    "sdkconfig.defaults",
    "partitions.csv",
    "libs.txt",
    "env.sh",
))


def _is_build_input(rel_dir, name):
    # host/ is the Linux SDL2 simulator; only host/assets/ (fonts embedded via
    # EMBED_FILES in components/dp_hal/CMakeLists.txt) feeds the S3 image.
    if rel_dir == "host":
        return False
    # vendor/lvgl is consumed through components/lvgl/CMakeLists.txt, which
    # compiles vendor/lvgl/src/** and includes top-level headers in vendor/lvgl/.
    if rel_dir == "vendor/lvgl":
        return name.endswith(".h")
    if name in BUILD_INPUT_NAMES:
        return True
    if name.startswith(("sdkconfig.defaults.", "Kconfig.")):
        return True
    if rel_dir == "." and name.endswith(".csv"):
        return True
    return name.endswith(BUILD_INPUT_EXTS)


def stale_elf(fw_dir, elf):
    """Return (stale, newest_input) if any S3 build input outdates elf."""
    newest = None
    newest_mtime = 0.0
    for dirpath, dirs, files in os.walk(fw_dir):
        rel_dir = os.path.relpath(dirpath, fw_dir).replace("\\", "/")
        if rel_dir == ".":
            dirs[:] = [
                d for d in dirs
                if d not in {".git", "__pycache__", "build", "data", "fixtures", "test", "tools"}
                and not d.startswith(("build-", "data-"))
            ]
        elif rel_dir == "host":
            dirs[:] = [d for d in dirs if d == "assets"]
        elif rel_dir == "vendor/lvgl":
            dirs[:] = [d for d in dirs if d == "src"]
        else:
            dirs[:] = [d for d in dirs if d not in {".git", "__pycache__"}]
        for name in files:
            if not _is_build_input(rel_dir, name):
                continue
            path = os.path.join(dirpath, name)
            mtime = os.path.getmtime(path)
            if mtime > newest_mtime:
                newest_mtime, newest = mtime, path
    try:
        elf_mtime = os.path.getmtime(elf)
    except OSError:
        return False, None
    if newest and newest_mtime > elf_mtime:
        return True, newest
    return False, None


def main():
    ap = argparse.ArgumentParser(description="Headless QEMU boot assertion")
    ap.add_argument("--firmware-dir", default=FW_DIR)
    ap.add_argument("--timeout", type=int, default=10)
    ap.add_argument("--soak", action="store_true",
                    help="hold the image up for the full window and assert "
                         "no death marker (watchdog panic, abort, reboot) "
                         "— audit B3 survival gate")
    ap.add_argument("--selftest", action="store_true",
                    help="require SELFTEST PASS from CONFIG_DUMBPHONE_SELFTEST=y "
                         "and stack high-water >= 1024 B")
    ap.add_argument("--build-dir", default="build",
                    help="IDF build directory relative to firmware-dir (default: build)")
    args = ap.parse_args()

    fw = os.path.abspath(args.firmware_dir)
    build = os.path.join(fw, args.build_dir)
    elf = os.path.join(build, "dumbphone.elf")
    sdkconfig = os.path.join(fw, "sdkconfig") if args.build_dir == "build" else os.path.join(build, "sdkconfig")
    if not os.path.isfile(sdkconfig):
        sdkconfig = os.path.join(fw, "sdkconfig")

    if not os.path.isfile(elf):
        print("qemu_boot: FAIL - ELF %s not found (run `just build-s3` first)" % elf)
        return 2

    stale, newest_src = stale_elf(fw, elf)
    if stale:
        print("qemu_boot: FAIL - ELF %s is older than build input %s\n"
              "           (rebuild with `just build-s3` first)" % (elf, newest_src))
        return 2

    part_bin = os.path.join(build, "partition_table", "partition-table.bin")
    part_csv = os.path.join(fw, "partitions.csv")
    if os.path.isfile(part_bin) and os.path.isfile(part_csv):
        if os.path.getmtime(part_csv) > os.path.getmtime(part_bin):
            print("qemu_boot: FAIL - %s is older than %s\n"
                  "           (rebuild with `just build-s3` first)" % (part_bin, part_csv))
            return 2

    if not os.path.isfile(sdkconfig):
        print("qemu_boot: FAIL - sdkconfig %s not found (run `just build-s3` first)" % sdkconfig)
        return 2

    # flash image: merge the same parts idf.py qemu merges, at the configured size
    flash_size = None
    with open(sdkconfig) as fh:
        m = re.search(r'^CONFIG_ESPTOOLPY_FLASHSIZE="(.+?)"', fh.read(), re.M)
    if not m:
        print("qemu_boot: FAIL - CONFIG_ESPTOOLPY_FLASHSIZE not found in sdkconfig")
        return 2
    flash_size = m.group(1)

    flash_bin = os.path.join(build, "qemu_flash.bin")
    res = subprocess.run(
        ["python3", "-m", "esptool", "--chip=esp32s3", "merge_bin",
         "--output=" + flash_bin,
         "--fill-flash-size=" + flash_size,
         "@flash_args"],
        cwd=build, capture_output=True, text=True)
    if res.returncode != 0:
        print("qemu_boot: FAIL - esptool merge_bin:\n%s\n%s" % (res.stdout, res.stderr))
        return 2

    # eFuse image: take the IDF's own default for the esp32s3 target.
    idf_path = os.environ.get("IDF_PATH")
    efuse_bin = os.path.join(build, "qemu_efuse.bin")
    if not (idf_path and os.path.isdir(os.path.join(idf_path, "tools", "idf_py_actions"))):
        print("qemu_boot: FAIL - IDF_PATH not set or idf_py_actions missing")
        return 2
    try:
        sys.path.insert(0, os.path.join(idf_path, "tools"))
        from idf_py_actions.qemu_ext import QEMU_TARGETS
        with open(efuse_bin, "wb") as fh:
            fh.write(QEMU_TARGETS["esp32s3"].default_efuse)
    except Exception as exc:  # noqa: BLE001 - report and exit loudly
        print("qemu_boot: FAIL - cannot generate efuse image: %s" % exc)
        return 2

    uart_log = os.path.join(build, "qemu_uart.log")
    if os.path.exists(uart_log):
        os.remove(uart_log)

    # Octal PSRAM model flag, mirroring idf.py qemu (CONFIG_SPIRAM_MODE_OCT).
    qemu_args = [
        "qemu-system-xtensa",
        "-nographic",
        "-machine", "esp32s3",
        "-m", "8M",
        "-drive", "file=" + flash_bin + ",if=mtd,format=raw",
        "-drive", "file=" + efuse_bin + ",if=none,format=raw,id=efuse",
        "-global", "driver=nvram.esp32s3.efuse,property=drive,value=efuse",
        "-global", "driver=timer.esp32s3.timg,property=wdt_disable,value=true",
        "-monitor", "none",
        "-serial", "file:" + uart_log,
    ]
    with open(sdkconfig) as fh:
        is_oct = re.search(r"^CONFIG_SPIRAM_MODE_OCT=y", fh.read(), re.M)
    if is_oct:
        qemu_args += ["-global", "driver=ssi_psram,property=is_octal,value=true"]

    print("qemu_boot: booting %s (timeout %ds)" % (flash_bin, args.timeout))
    proc = subprocess.run(["timeout", "-k", "5", str(args.timeout)] + qemu_args,
                          cwd=fw, capture_output=True, text=True, timeout=args.timeout + 15)
    output = ""
    if os.path.isfile(uart_log):
        with open(uart_log, errors="replace") as fh:
            output = fh.read()

    expected = [
        "dumbphone boot (esp32s3 image)",
        # Phase 0: logged from ui_task(), after ui_shell_init() — steady state.
        "internal_sram_free >= 65536",
        "psram_free >= 3270000",
    ]
    if args.selftest:
        expected.append("SELFTEST PASS")
    missing = [line for line in expected if line not in output]
    if missing:
        print("qemu_boot: FAIL - missing expected boot line(s): %s" % ", ".join(repr(m) for m in missing))
        if proc.stderr:
            print("\nstderr:", proc.stderr.strip()[-2000:])
        tail = (output or "").splitlines()[-40:] if output else []
        print("\n".join(tail) if tail else "(no UART output)")
        return 1

    if args.selftest:
        m = re.search(r"ui_task stack_hwm=(\d+) B", output)
        if not m or int(m.group(1)) < 1024:
            print("qemu_boot: FAIL - ui_task stack_hwm missing or < 1024 B (%s)" % (m.group(1) if m else "missing"))
            return 1
        print("qemu_boot: SELFTEST PASS (ui_task stack_hwm=%s B)" % m.group(1))
        for line in output.splitlines():
            if "SELFTEST" in line or "stack_hwm" in line or "internal_sram" in line or "psram_free" in line:
                print("  " + line.strip())
        return 0

    if args.soak:
        # B3 soak: the image must survive the full window with no death
        # marker. NOTE (stated, audit B3): QEMU cannot actually trigger the
        # task watchdog — this run disables the TIMG wdt and the esp32s3
        # QEMU model does not emulate the MWDT0 timeout interrupt — so this
        # is a survival/no-regression assertion, not proof of IDLE
        # starvation. The starvation itself is pinned by hal/dp_delay.h's
        # _Static_assert (S3 build) and test_host's delay arithmetic.
        death = [m for m in ("Guru Meditation", "panic", "abort()",
                             "Backtrace", "Rebooting", "watchdog")
                 if m.lower() in output.lower()]
        if death:
            print("qemu_boot: FAIL - %ds soak found death marker(s): %s"
                  % (args.timeout, ", ".join(repr(d) for d in death)))
            tail = (output or "").splitlines()[-40:]
            print("\n".join(tail) if tail else "(no UART output)")
            return 1
        print("qemu_boot: PASS (soak %ds, no death markers)" % args.timeout)
        return 0

    print("qemu_boot: PASS")
    for line in output.splitlines():
        if "internal_sram" in line or "psram_free" in line or "dumbphone boot" in line:
            print("  " + line.strip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
