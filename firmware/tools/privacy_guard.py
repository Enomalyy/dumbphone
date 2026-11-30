#!/usr/bin/env python3
"""privacy_guard.py — refuse a real chat id landing in a committed file.

Real chat data is about to be imported for the volume work. This guard is
the tripwire: it scans every file `git ls-files` returns and fails on any
E.164-style number or @c.us / @g.us jid that is not a known synthetic
fixture/example value (allowlist below).

Patterns
  E.164 : "+" + 10..15 digits (e.g. +972541234567) — text files only
  jid   : "<digits>@c.us" or "<digits>@g.us" (e.g. 972508123456@c.us) — any file

Text vs binary is decided by the presence of a NUL byte. In binary files
(fonts, golden frames) only the jid pattern can misfire, so only it is
checked there; rendered pixels cannot leak a jid.

Known synthetic ids (tests, docs/relay-protocol.md examples, relay fixtures)
are quarantined in SYNTHETIC_IDS — add nothing there that is not obviously
fake. A new real-looking id anywhere else fails the gate with file:line.

Usage: privacy_guard.py
Exit:  0 iff the tree is clean (after allowlist filtering)
"""

import re
import subprocess
import sys
from pathlib import Path

REPO_DIR = Path(__file__).resolve().parents[2]

E164_RE = re.compile(rb"\+[0-9]{10,15}")
JID_RE = re.compile(rb"[0-9]{1,20}@(?:c|g)\.us")

# Known-synthetic identifiers that appear in tests, docs and relay examples.
# They are placeholders, not real chats — keep them out of the real data path.
SYNTHETIC_IDS = {
    "+972501234567",
    "+972541234567",
    "120363000000000000@g.us",
    "1203630000000000@g.us",
    "1234@g.us",
    "123@c.us",
    "1@c.us",
    "444@c.us",
    "9725081234567@c.us",
    "972508123456@c.us",
    "9725081234@c.us",
    "9725081234@g.us",
    "999@g.us",
    "99@g.us",
    "9@g.us",
}


def committed_files():
    out = subprocess.check_output(["git", "ls-files"], cwd=REPO_DIR, text=True)
    return [f for f in out.splitlines() if f.strip()]


def main():
    files = committed_files()
    violations = []

    for rel in files:
        path = REPO_DIR / rel
        try:
            data = path.read_bytes()
        except OSError as err:
            print(f"privacy-guard: could not read {rel}: {err}", file=sys.stderr)
            violations.append((rel, None, "unreadable"))
            continue

        is_text = b"\x00" not in data
        lines = data.split(b"\n") if is_text else None

        if is_text:
            for lineno, line in enumerate(lines, 1):
                for m in E164_RE.finditer(line):
                    if m.group().decode() not in SYNTHETIC_IDS:
                        violations.append((rel, lineno, m.group().decode()))
                for m in JID_RE.finditer(line):
                    if m.group().decode() not in SYNTHETIC_IDS:
                        violations.append((rel, lineno, m.group().decode()))
        else:
            for m in JID_RE.finditer(data):
                if m.group().decode() not in SYNTHETIC_IDS:
                    violations.append((rel, None, m.group().decode()))
                    break  # one report per binary file is enough

    if violations:
        print(f"privacy-guard: FAIL — {len(violations)} real-looking chat id(s) in committed files:")
        for rel, lineno, value in violations:
            where = f"{rel}:{lineno}" if lineno is not None else rel
            print(f"  {where}: {value}")
        print("\nEither remove the id from the committed file, or (only for a genuinely synthetic "
              "fixture/example) add it to SYNTHETIC_IDS in tools/privacy_guard.py.", file=sys.stderr)
        return 1

    print(f"privacy-guard: PASS ({len(files)} committed files scanned)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
