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



def stale_elf(fw_dir, elf):
    """Return (stale, newest_src) for a stale ELF, else (False, None)."""
    newest = None
    newest_mtime = 0.0
    for dirpath, dirs, files in os.walk(fw_dir):
        skip = {"build", "build-host", "__pycache__", ".git"}
        dirs[:] = [d for d in dirs if d not in skip]
        for name in files:
            if not name.endswith((".c", ".h")):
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
    args = ap.parse_args()

    fw = os.path.abspath(args.firmware_dir)
    build = os.path.join(fw, "build")
    elf = os.path.join(build, "dumbphone.elf")
    sdkconfig = os.path.join(fw, "sdkconfig")

    if not os.path.isfile(elf):
        print("qemu_boot: FAIL - ELF %s not found (run `just build-s3` first)" % elf)
        return 2

    stale, newest_src = stale_elf(fw, elf)
    if stale:
        print("qemu_boot: FAIL - ELF %s is older than source file %s\n"
              "           rebuild with `just build-s3` first)" % (elf, newest_src))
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
        "-nic", "user,model=open_eth",
        "-serial", "mon:stdio",
    ]
    with open(sdkconfig) as fh:
        is_oct = re.search(r"^CONFIG_SPIRAM_MODE_OCT=y", fh.read(), re.M)
    if is_oct:
        qemu_args += ["-global", "driver=ssi_psram,property=is_octal,value=true"]

    print("qemu_boot: booting %s (timeout %ds)" % (flash_bin, args.timeout))
    proc = subprocess.run(["timeout", "-k", "5", str(args.timeout)] + qemu_args,
                          cwd=fw, capture_output=True, text=True, timeout=args.timeout + 15)
    output = proc.stdout or ""

    expected = [
        "dumbphone boot (esp32s3 image)",
        # Phase 0: logged from ui_task(), after ui_shell_init() — steady state.
        "internal_sram_free >= 65536",
        "psram_free >= 3270000",
    ]
    missing = [line for line in expected if line not in output]
    if missing:
        print("qemu_boot: FAIL - missing expected boot line(s): %s" % ", ".join(repr(m) for m in missing))
        if proc.stderr:
            print("\nstderr:", proc.stderr.strip()[-2000:])
        tail = (output or "").splitlines()[-40:] if output else []
        print("\n".join(tail) if tail else "(no UART output)")
        return 1

    print("qemu_boot: PASS")
    for line in output.splitlines():
        if "internal_sram" in line or "psram_free" in line or "dumbphone boot" in line:
            print("  " + line.strip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
