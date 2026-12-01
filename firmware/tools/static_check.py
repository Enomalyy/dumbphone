#!/usr/bin/env python3
"""static_check.py — curated static-analysis gate (baseline-quarantined).

Runs cppcheck --enable=warning over firmware/{ui,model,hal,main,host/src} with
C11 and the project include roots. The warning set is the curated rule set this
repo wants:

  signedness            CheckType::checkSignConversion
  unchecked returns     CheckFunctions::checkIgnoredReturnValue
  format strings        CheckIO::checkWrongPrintfScanfArguments, sprintfOverlappingData
  bounds                CheckBufferOverrun::arrayIndex (+ arrayIndexOutOfBoundsCond)

Today's hits are quarantined in tools/static_baseline.txt so this gate blocks
*new* findings, not the known ones. The baseline tracks per-key occurrence
counts: a key may not fire more often than its baseline allows without an
explicit widening. `--update-baseline` rewrites the baseline from the current
findings (explicit operation, e.g. when a finding is genuinely fixed or the
tree is intentionally moved); it never runs from `just check`. Growing the
baseline (new keys or higher counts) requires `--allow-grow` — baseline
widening is a deliberate act, never a side effect of `just check`.

Usage: static_check.py [--update-baseline [--allow-grow]]
Exit:  0 iff there are no findings not in the baseline and the baseline did not grow
"""

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

FW_DIR = Path(__file__).resolve().parents[1]
BASELINE = FW_DIR / "tools" / "static_baseline.txt"
TARGETS = ["ui", "model", "hal", "main", "host/src"]
INCLUDES = [
    "-I", str(FW_DIR),
    "-I", str(FW_DIR / "ui"),
    "-I", str(FW_DIR / "model"),
    "-I", str(FW_DIR / "hal"),
    "-I", str(FW_DIR / "main"),
    "-I", str(FW_DIR / "host" / "src"),
    "-I", str(FW_DIR / "vendor"),
    "-I", str(FW_DIR / "vendor" / "lvgl"),
    "-I", str(FW_DIR / "vendor" / "lvgl" / "src"),
    "-I", str(FW_DIR / "components" / "lvgl"),
]
# host/src/ui_port_host.c bakes a runtime font path via -DFONT_DIR (host/CMakeLists.txt).
DEFINES = [f"-DFONT_DIR=\"{FW_DIR}/host/assets/fonts\""]

# A finding line:  <path>:<line>:<col>: <error|warning>: <message> [<checkId]
FINDING_RE = re.compile(r"^([^:]+):(\d+):(\d+): (error|warning): (.*?) \[([A-Za-z]+)\]\s*$")


def run_cppcheck():
    cppcheck = shutil.which("cppcheck")
    if not cppcheck:
        print("static-check: cppcheck not found in PATH (pip install --user cppcheck)", file=sys.stderr)
        return None, 1
    cmd = [
        cppcheck, "--enable=warning", "--std=c11", "-q",
        *DEFINES, *INCLUDES, *TARGETS,
    ]
    proc = subprocess.run(cmd, cwd=FW_DIR, capture_output=True, text=True)
    if proc.returncode not in (0, 2):  # cppcheck exits 0 on clean, 2 on errors; 1 = bad usage
        print(f"static-check: cppcheck exited {proc.returncode}", file=sys.stderr)
        print(proc.stdout, file=sys.stderr)
        print(proc.stderr, file=sys.stderr)
        return None, 1
    out = proc.stdout + proc.stderr
    findings = []
    for raw in out.splitlines():
        m = FINDING_RE.match(raw.strip())
        if not m:
            continue
        path, line, col, severity, message, check_id = m.groups()
        message = re.sub(r"\s+", " ", message).strip()
        # Project-relative path for stable keys regardless of invocation cwd.
        try:
            path = str(Path(path).resolve().relative_to(FW_DIR))
        except ValueError:
            pass
        findings.append((path, int(line), check_id, message))
    return findings, 0


def key(finding):
    path, _line, check_id, message = finding
    return f"{path}|{check_id}|{message}"


def occurrences(findings):
    counts = {}
    for f in findings:
        k = key(f)
        counts[k] = counts.get(k, 0) + 1
    return counts


def baseline_counts():
    if not BASELINE.exists():
        return {}
    counts = {}
    for raw in BASELINE.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split("|", 3)
        if len(parts) == 3:
            parts.append("1")  # legacy 3-field line: count 1
        if len(parts) != 4:
            print(f"static-check: malformed baseline line ({line!r})", file=sys.stderr)
            continue
        path, check_id, message, count = parts
        try:
            counts[f"{path}|{check_id}|{message}"] = int(count)
        except ValueError:
            print(f"static-check: malformed baseline count in line ({line!r})", file=sys.stderr)
    return counts


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--update-baseline", action="store_true",
                    help="rewrite tools/static_baseline.txt from current findings")
    ap.add_argument("--allow-grow", action="store_true",
                    help="allow the baseline to grow (raise counts or add keys)")
    args = ap.parse_args()

    findings, rc = run_cppcheck()
    if rc:
        return 1

    current = occurrences(findings)
    baseline = baseline_counts()

    if args.update_baseline:
        new_total = sum(current.values())
        old_total = sum(baseline.values())
        grown = (new_total > old_total) or any(
            current.get(k, 0) > baseline.get(k, 0) for k in set(current) | set(baseline)
        )
        if grown and not args.allow_grow:
            print("static-check: baseline would grow "
                  f"({old_total} -> {new_total} findings); re-run with --allow-grow "
                  "only after deliberate review", file=sys.stderr)
            return 1
        lines = ["# Baseline quarantine for static_check.py (cppcheck --enable=warning).",
                 "# One finding per line: <relpath>|<checkId>|<message>|<count>. Keep sorted and unique.",
                 "# Do not widen it: fix the code, or --update-baseline --allow-grow after a deliberate change."]
        lines += sorted(f"{k}|{v}" for k, v in current.items())
        BASELINE.write_text("\n".join(lines) + "\n")
        print(f"static-check: baseline rewritten ({len(current)} keys, {new_total} findings)")
        return 0

    new_keys = {k: v for k, v in current.items() if k not in baseline}
    over_counts = {k: (current[k], baseline[k]) for k in current if k in baseline and current[k] > baseline[k]}
    stale = {k: v for k, v in baseline.items() if current.get(k, 0) < v}

    if stale:
        print(f"static-check: note — {len(stale)} baseline entr{'y is' if len(stale)==1 else 'ies are'} no longer present or under-reported (stale):")
        for k in sorted(stale):
            print(f"  stale: {k} (baseline {stale[k]}, current {current.get(k, 0)})")

    if new_keys or over_counts:
        print(f"static-check: FAIL — baseline would grow ({len(new_keys)} new key(s), "
              f"{len(over_counts)} over-count key(s)):", file=sys.stderr)
        for k, v in sorted(new_keys.items()):
            print(f"  NEW: {k} (x{v})", file=sys.stderr)
        for k, (cur, base) in sorted(over_counts.items()):
            print(f"  OVER: {k} (baseline {base}, current {cur})", file=sys.stderr)
        print("\nFix the code, or regenerate the baseline (tools/static_check.py "
              "--update-baseline --allow-grow) only after a deliberate change.", file=sys.stderr)
        return 1

    total = sum(current.values())
    quarantined = sum(current[k] for k in current if k in baseline)
    print(f"static-check: PASS ({total} findings, {quarantined} quarantined by baseline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
