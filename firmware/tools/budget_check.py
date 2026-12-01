#!/usr/bin/env python3
"""budget_check.py — Phase 0 static gate for the dumbphone image.

Reads the real ESP32-S3 ELF (+ the -fstack-usage .su files) and asserts the
ceilings in docs/constraints.json:

  * .iram0.text + .iram0.vectors + .iram0.text_end + .dram0.data + .dram0.bss
                                               <=  sram_static_iram_dram_max_bytes
  * .ext_ram.bss                            <=  psram_static_bss_max_bytes
  * sizeof(g_page_buf)                      <=  t9_page_buf_max_bytes
  * max per-function .su stack frame in ui/, model/, hal/ and main/
                                               <=  ui_task_max_frame_stack_bytes
  * no .su entry with dynamic visibility (VLA/alloca) anywhere in those roots

It names the symbol + delta when a check fails, so a 100 KB static buffer
cannot land silently. Assertions that need a runtime (frame allocs, LVGL
liveness, QEMU boot) belong to test-host and just test-qemu-boot.

Usage: budget_check.py [--elf PATH] [--constraints PATH] [--build-dir PATH]
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys

FW_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO_DIR = os.path.dirname(FW_DIR)


def find_tool(name):
    found = shutil.which(name)
    if found:
        return found
    # Newest toolchain wins, matching env.sh's own newest-first rule.
    tools = os.path.expanduser("~/.espressif/tools/xtensa-esp-elf")
    if os.path.isdir(tools):
        candidates = []
        for entry in os.listdir(tools):
            candidate = os.path.join(tools, entry, "xtensa-esp-elf", "bin", name)
            if os.path.isfile(candidate):
                candidates.append(candidate)
        if candidates:
            return sorted(candidates)[-1]
    return None


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True)


def load_constraints(path):
    with open(path) as fh:
        raw = json.load(fh)
    out = {}
    for key, spec in raw.items():
        if key.startswith("$"):
            continue
        if isinstance(spec, dict) and "value" in spec:
            out[key] = spec["value"]
    return out


def parse_size_A(text):
    sections = {}
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0].startswith("."):
            try:
                sections[parts[0]] = int(parts[1])
            except ValueError:
                pass
    return sections


def find_symbol_size(elf, nm, symbol):
    res = run([nm, "--size-sort", elf])
    if res.returncode != 0:
        return None, res.stderr.strip()
    for line in res.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[-1] == symbol:
            try:
                return int(parts[0], 16), None
            except ValueError:
                return None, "could not parse size for %r: %r" % (symbol, line)
    return None, "symbol %r not found in %s" % (symbol, os.path.basename(elf))


def parse_su_file(path):
    """[(function_location, bytes)] from one .su file.

    GCC -fstack-usage format (this toolchain):
        <file_path>:<line>:<col>:<function_name>\t<bytes>\t<visibility>
    """
    entries = []
    with open(path, errors="replace") as fh:
        for line in fh:
            line = line.rstrip("\n")
            m = re.match(r"^(.*?):(\d+):(\d+):(.*?)\t(\d+)\t(\S+)\s*$", line)
            if not m:
                continue
            file_, line_, col, name, bytes_, vis = m.groups()
            entries.append(("%s:%s:%s:%s" % (file_, line_, col, name.strip()), int(bytes_), vis))
    return entries



def stale_elf(fw_dir, elf):
    """Return (stale, newest_src, newest_src_mtime) for a stale ELF, else (False, None, None)."""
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
        return False, None, None
    if newest and newest_mtime > elf_mtime:
        return True, newest, newest_mtime
    return False, None, None


def collect_su_frames(build_dir, src_roots):
    """Return (worst_frame, dynamic-visibility count, rel-path list).

    Each .su entry is (function, bytes, visibility). Dynamic visibility means
    a VLA or alloca() — the fixed-frame ceiling cannot bound it, so the caller
    treats any dynamic entry as a hard failure.
    """
    worst = None
    dynamic_hits = []
    for dirpath, _dirs, files in os.walk(build_dir):
        for name in files:
            if not name.endswith(".su"):
                continue
            path = os.path.join(dirpath, name)
            rel = os.path.relpath(path, build_dir).replace("\\", "/")
            # The boundary is encoded in the IDF component target name:
            # <prefix>/__idf_<boundary>.dir/<file>.c.su (optionally with an
            # esp32s3/ subfolder for target-specific sources).
            m = re.search(r"/__idf_([^/]+)\.dir/", rel)
            if not m:
                continue
            if m.group(1) not in src_roots:
                continue
            for func, bytes_, vis in parse_su_file(path):
                if "dynamic" in vis:
                    dynamic_hits.append("%s (%s)" % (func, vis))
                if worst is None or bytes_ > worst[1]:
                    worst = (func, bytes_, rel)
    return worst, dynamic_hits


def main():
    ap = argparse.ArgumentParser(description="Phase 0 static ELF + stack-usage budget gate")
    ap.add_argument("--elf", default=os.path.join(FW_DIR, "build", "dumbphone.elf"))
    ap.add_argument("--build-dir", default=os.path.join(FW_DIR, "build"))
    ap.add_argument("--constraints", default=os.path.join(REPO_DIR, "docs", "constraints.json"))
    ap.add_argument("--symbol", default="g_page_buf")
    args = ap.parse_args()

    constraints = load_constraints(args.constraints)
    elf = os.path.abspath(args.elf)

    print("budget_check: elf=%s" % elf)
    print("           constraints=%s" % args.constraints)
    print()

    nm = find_tool("xtensa-esp-elf-nm") or find_tool("xtensa-esp32s3-elf-nm")
    size = find_tool("xtensa-esp-elf-size") or find_tool("xtensa-esp32s3-elf-size")
    if not nm or not size:
        print("budget_check: FAIL - xtensa toolchain not found (PATH or ~/.espressif/tools/xtensa-esp-elf/)")
        return 2

    if not os.path.isfile(elf):
        print("budget_check: FAIL - ELF %s not found (run `just build-s3` first)" % elf)
        return 2

    stale, newest_src, _ = stale_elf(FW_DIR, elf)
    if stale:
        print("budget_check: FAIL - ELF %s is older than source file %s\n"
              "             rebuild with `just build-s3` first)" % (elf, newest_src))
        return 2

    failures = []

    # --- 1. static SRAM ---
    res = run([size, "-A", elf])
    if res.returncode != 0:
        print("budget_check: FAIL - size -A exited %d: %s" % (res.returncode, res.stderr.strip()))
        return 2
    sections = parse_size_A(res.stdout)
    sram_static = sum(sections.get(n, 0) for n in (
        ".iram0.text", ".iram0.vectors", ".iram0.text_end", ".dram0.data", ".dram0.bss"))
    sram_limit = constraints.get("sram_static_iram_dram_max_bytes")
    status = "PASS" if (sram_limit is None or sram_static <= sram_limit) else "FAIL"
    delta = (sram_limit - sram_static) if sram_limit is not None else None
    print("  .iram0.text + .iram0.vectors + .iram0.text_end + .dram0.data + .dram0.bss  = %10s B  (limit %s B, headroom %s B)  [%s]" % (
        format(sram_static, ","),
        format(sram_limit, ",") if sram_limit is not None else "?",
        format(delta, "+,") if delta is not None else "?",
        status))
    for n in (".iram0.text", ".iram0.vectors", ".iram0.text_end", ".dram0.data", ".dram0.bss"):
        print("      %-18s = %10s B" % (n, format(sections.get(n, 0), ",")))
    if status == "FAIL":
        failures.append("static SRAM %s B exceeds %s B" % (format(sram_static, ","), format(sram_limit, ",")))

    # --- 2. static PSRAM ---
    psram_static = sections.get(".ext_ram.bss", 0)
    psram_limit = constraints.get("psram_static_bss_max_bytes")
    status = "PASS" if (psram_limit is None or psram_static <= psram_limit) else "FAIL"
    delta = (psram_limit - psram_static) if psram_limit is not None else None
    print("  .ext_ram.bss                     = %10s B  (limit %s B, headroom %s B)  [%s]" % (
        format(psram_static, ","),
        format(psram_limit, ",") if psram_limit is not None else "?",
        format(delta, "+,") if delta is not None else "?",
        status))
    if status == "FAIL":
        failures.append("static PSRAM .ext_ram.bss %s B exceeds %s B" % (
            format(psram_static, ","), format(psram_limit, ",")))

    # --- 3. sizeof(g_page_buf) ---
    page_buf, err = find_symbol_size(elf, nm, args.symbol)
    t9_limit = constraints.get("t9_page_buf_max_bytes")
    if err:
        print("  sizeof(%s) = UNAVAILABLE (%s)" % (args.symbol, err))
        failures.append("sizeof(%s): %s" % (args.symbol, err))
    else:
        status = "PASS" if (t9_limit is None or page_buf <= t9_limit) else "FAIL"
        delta = (t9_limit - page_buf) if t9_limit is not None else None
        print("  sizeof(%s) = %10s B  (limit %s B, headroom %s B)  [%s]" % (
            args.symbol, format(page_buf, ","),
            format(t9_limit, ",") if t9_limit is not None else "?",
            format(delta, "+,") if delta is not None else "?",
            status))
        if status == "FAIL":
            failures.append("sizeof(%s) = %s B exceeds %s B" % (
                args.symbol, format(page_buf, ","), format(t9_limit, ",")))

    # --- 4. max .su stack frame in ui/, model/, hal/ and main/ ---
    worst, dynamic_hits = collect_su_frames(args.build_dir, ["ui", "model", "dp_hal", "main"])
    stack_limit = constraints.get("ui_task_max_frame_stack_bytes")
    if worst is None:
        print("  max .su stack frame (ui/model/hal/main) = UNAVAILABLE (no .su in build dir)")
        failures.append("no .su files found - rebuild with -fstack-usage (sources.cmake)")
    else:
        func, bytes_, rel = worst
        status = "PASS" if (stack_limit is None or bytes_ <= stack_limit) else "FAIL"
        delta = (stack_limit - bytes_) if stack_limit is not None else None
        print("  max .su stack frame (ui/model/hal/main) = %6s B  [%s]" % (format(bytes_, ","), func))
        print("      file: %s" % rel)
        print("      limit %s B, headroom %s B  [%s]" % (
            format(stack_limit, ",") if stack_limit is not None else "?",
            format(delta, "+,") if delta is not None else "?", status))
        if status == "FAIL":
            failures.append("stack frame %s B in %s exceeds %s B" % (
                format(bytes_, ","), func, format(stack_limit, ",")))

    # --- 4b. dynamic-visibility .su entries (VLA/alloca) are unboundable ---
    if dynamic_hits:
        print("  dynamic-visibility .su entries (must be zero): %d" % len(dynamic_hits))
        for h in dynamic_hits:
            print("      %s" % h)
        failures.append("%d dynamic-visibility .su entries in ui/, model/, hal/, main/" % len(dynamic_hits))
    else:
        print("  dynamic-visibility .su entries            = 0  [PASS]")

    print()
    if failures:
        print("FAIL: %d check(s) failed:" % len(failures))
        for f in failures:
            print("  - %s" % f)
        # Name the largest symbols so a 100 KB buffer does not land silently.
        res = run([nm, "--size-sort", elf])
        lines = [l for l in res.stdout.splitlines() if l.split()]
        if lines:
            print()
            print("largest symbols (nm --size-sort, last 10):")
            for l in lines[-10:]:
                print("  " + l)
        return 1

    headroom_sram = (sram_limit - sram_static) if sram_limit is not None else 0
    headroom_psram = (psram_limit - psram_static) if psram_limit is not None else 0
    print("PASS (headroom: SRAM +%s B, PSRAM +%s B)" % (format(headroom_sram, ","), format(headroom_psram, ",")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
