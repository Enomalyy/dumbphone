#!/usr/bin/env python3
"""static_check.py — curated static-analysis gate (baseline-quarantined).

Runs cppcheck --enable=warning over firmware/{ui,model,hal} with C11. The
warning set is the curated rule set this repo wants:

  signedness            CheckType::checkSignConversion
  unchecked returns     CheckFunctions::checkIgnoredReturnValue
  format strings        CheckIO::checkWrongPrintfScanfArguments, sprintfOverlappingData
  bounds                CheckBufferOverrun::arrayIndex (+ arrayIndexOutOfBoundsCond)

Today's hits are quarantined in tools/static_baseline.txt so this gate blocks
*new* findings, not the known ones. `--update-baseline` rewrites the baseline
from the current findings (explicit operation, e.g. when a finding is genuinely
fixed or the tree is intentionally moved); it is never called by `just check`.

Usage: static_check.py [--update-baseline]
Exit:  0 iff there are no findings not in the baseline
"""

import argparse
import re
import shutil
import subprocess
import sys
from pathlib import Path

FW_DIR = Path(__file__).resolve().parents[1]
BASELINE = FW_DIR / "tools" / "static_baseline.txt"
TARGETS = ["ui", "model", "hal"]
INCLUDES = ["-I", str(FW_DIR / "vendor")]

# A finding line:  <path>:<line>:<col>: <error|warning>: <message> [<checkId]
FINDING_RE = re.compile(r"^([^:]+):(\d+):(\d+): (error|warning): (.*?) \[([A-Za-z]+)\]\s*$")


def run_cppcheck():
    cppcheck = shutil.which("cppcheck")
    if not cppcheck:
        print("static-check: cppcheck not found in PATH (pip install --user cppcheck)", file=sys.stderr)
        return None, 1
    cmd = [
        cppcheck, "--enable=warning", "--std=c11", "-q",
        *INCLUDES, *TARGETS,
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
        findings.append((path, int(line), check_id, message))
    return findings, 0


def baseline_keys():
    if not BASELINE.exists():
        return set()
    keys = set()
    for raw in BASELINE.read_text().splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split("|", 2)
        if len(parts) != 3:
            print(f"static-check: malformed baseline line ({line!r})", file=sys.stderr)
            continue
        keys.add(f"{parts[0]}|{parts[1]}|{parts[2]}")
    return keys


def key(finding):
    path, _line, check_id, message = finding
    return f"{path}|{check_id}|{message}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--update-baseline", action="store_true",
                    help="rewrite tools/static_baseline.txt from current findings")
    args = ap.parse_args()

    findings, rc = run_cppcheck()
    if rc:
        return 1

    current = {key(f) for f in findings}
    # Distinct messages are kept as separate keys even if the same file+check repeats.

    if args.update_baseline:
        lines = ["# Baseline quarantine for static_check.py (cppcheck --enable=warning).",
                 "# One finding per line: <relpath>|<checkId>|<message>. Keep sorted and unique.",
                 "# Do not widen it: fix the code, or --update-baseline after a deliberate change."]
        lines += sorted(current)
        BASELINE.write_text("\n".join(lines) + "\n")
        print(f"static-check: baseline rewritten ({len(current)} entries)")
        return 0

    baseline = baseline_keys()
    new_findings = sorted(current - baseline)
    stale = sorted(baseline - current)

    if stale:
        print(f"static-check: note — {len(stale)} baseline entr{'y is' if len(stale)==1 else 'ies are'} no longer present (stale):")
        for k in stale:
            print(f"  stale: {k}")

    if new_findings:
        print(f"static-check: FAIL — {len(new_findings)} new finding(s) not in the baseline:")
        for k in new_findings:
            print(f"  NEW: {k}")
        print("\nFix the code, or regenerate the baseline (tools/static_check.py --update-baseline)"
              " only after a deliberate change.", file=sys.stderr)
        return 1

    print(f"static-check: PASS ({len(current)} findings, {len(baseline & current)} quarantined by baseline)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
