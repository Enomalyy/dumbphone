#!/usr/bin/env python3
"""privacy_guard.py — refuse real chat IDs, phone numbers, or known contacts in the tree.

Scans repository files (`git ls-files` when inside a tracked git checkout,
falling back to a directory walk that skips `.git/`, build directories,
`vendor/`, `node_modules/`, and git-ignored runtime scratch dirs when exported
via `git archive`, unpacked in CI, or run in a review sandbox) and fails on:

  1. WhatsApp JIDs (`<digits>@c.us`, `@g.us`, `@lid`, `@s.whatsapp.net`,
     `@broadcast`, `@newsletter`, including `:device`/`.device` suffixes and
     legacy `<creator>-<ts>@g.us` group IDs) — text and binary files.
  2. WAHA composite message IDs (`true_<jid>_<key>[_<participant>]` and
     `false_...`, with or without `@domain`) — text and binary files.
  3. E.164 and local phone numbers, with or without `+`, spaces, dashes, dots,
     or parentheses (e.g. `+972541234567`, `+972 54-123-4567`, `972-54-1234567`,
     `972541234567`, `15551234567`, `+1 (555) 123-4567`, `052-123-4567`) —
     text files.
  4. Known contact and group names from `~/whatsapp-chat/contacts.md` **only
     when present** (never required, never committed) — non-markdown text
     files (fixtures, data, scene recipes, source, and tests), excluding
     generic kinship words (`Mom`, `Dad`, `Imma`, `Abba`, etc.) so invented
     sample fixtures pass cleanly. When `contacts.md` is present, its real
     JIDs and phone numbers also override the synthetic allowlists below.

What this guard still cannot catch:
  - Text rendered into compressed screenshot pixels (`.png` / `.jpg`), where no
    UTF-8 or JID byte sequence survives DEFLATE/JPEG compression.
  - Plain human names or message prose when `~/whatsapp-chat/contacts.md` is
    absent (CI / exported archive), or contacts not listed in `contacts.md`,
    single-first-name mentions of `"First Last"` entries, or spelling/script
    transliterations.
  - Stripped short stanza IDs (`3EBF1A2C`) that carry no JID or phone number,
    or custom binary/compressed encodings of numeric IDs.

Usage: privacy_guard.py [root_dir]
Exit:  0 iff clean (after synthetic fixture/doc placeholder filtering)
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
from pathlib import Path

REPO_DIR = Path(__file__).resolve().parents[2]
SELF_REL = "firmware/tools/privacy_guard.py"

JID_DOMAINS = r"(?:c\.us|g\.us|lid|s\.whatsapp\.net|broadcast|newsletter)"

WAHA_ID_RE = re.compile(
    rf"(?<![A-Za-z0-9])((?:true|false)_[0-9]+(?:[-.:][0-9]+)*(?:@{JID_DOMAINS})?"
    rf"_[A-Za-z0-9]{{1,64}}(?:_[0-9]+(?:[-.:][0-9]+)*(?:@{JID_DOMAINS})?)?)(?![A-Za-z0-9])",
    re.IGNORECASE,
)
JID_RE = re.compile(
    rf"(?<![A-Za-z0-9])([0-9]+(?:[-.:][0-9]+)*@{JID_DOMAINS})(?![A-Za-z0-9.])",
    re.IGNORECASE,
)

WAHA_BIN_RE = re.compile(WAHA_ID_RE.pattern.encode("ascii"), re.IGNORECASE)
JID_BIN_RE = re.compile(JID_RE.pattern.encode("ascii"), re.IGNORECASE)

PLUS_PHONE_RE = re.compile(
    r"(?<![A-Za-z0-9_+])"
    r"(\+[1-9][0-9]{0,3}(?:[ -.]?\([0-9]{1,4}\)[ -.]?|[ -.]?[0-9]){6,14})"
    r"(?![0-9])"
)
SEP_PHONE_RE = re.compile(
    r"(?<![A-Za-z0-9_+.-])("
    r"(?:0[2345789][0-9]?[ -][0-9]{3}[ -]?[0-9]{4})"
    r"|(?:\([2-9][0-9]{2}\)[ -]?[2-9][0-9]{2}-[0-9]{4})"
    r"|(?:[2-9][0-9]{2}-[2-9][0-9]{2}-[0-9]{4})"
    r"|(?:[1-9][0-9]{0,2}[ -]\(?[0-9]{1,4}\)?[ -](?:[0-9]{3,4}[ -][0-9]{3,4}|[0-9]{6,8}))"
    r")(?![A-Za-z0-9_.-])"
)
BARE_PHONE_RE = re.compile(
    r"(?<![A-Za-z0-9_+.\-@:])("
    r"1[2-9][0-9]{2}[2-9][0-9]{6}"
    r"|[2-9][0-9]{9,14}"
    r"|05[0-9]{8}"
    r"|0[23489][0-9]{7}"
    r")(?![A-Za-z0-9_.\-@])"
)

# Known-synthetic identifiers used in unit tests, protocol docs, and mock UI fixtures.
# Add nothing here that is not obviously fake.
SYNTHETIC_JIDS = {
    "1@c.us",
    "123@c.us",
    "444@c.us",
    "9@g.us",
    "99@g.us",
    "999@g.us",
    "1234@g.us",
    "1203630000000000@g.us",
    "120363000000000000@g.us",
    "9725081234@c.us",
    "9725081234@g.us",
    "972508123456@c.us",
    "972508123456@s.whatsapp.net",
    "9725081234567@c.us",
    "972501234567-1612345678@g.us",
    # F7 load-harness / WAHA-import fixture placeholders (all obviously
    # fake: zero-padded sequences built for the paged-store tests)
    "9725000001@c.us",
    "9725000002@c.us",
    "9725000003@c.us",
    "9725000004@c.us",
    "120363000000000001@g.us",
    "120363000000000002@g.us",
    "97251000000@c.us",
    "97251000001@c.us",
    # canonical-chat-key tests: the lid space and a reserved default domain
    "9@lid",
    "9@example.com",
    # M25(c) JID-space-flip fixture: the WAHA server reports this chat in
    # s.whatsapp.net space and the relay must emit it as 123@c.us (device
    # space). 123 is obviously not a real phone number; the composite
    # WAHA ids (false_123@s.whatsapp.net_J1/J2) clear via this JID segment.
    "123@s.whatsapp.net",
    # Relay/loopback + UI fixtures: single- and double-digit local parts and
    # the canonical 555 fiction — obviously fake, zero chance of a real JID
    "2@c.us",
    "99@c.us",
    "15551234@c.us",
}

SYNTHETIC_PHONES = {
    # Synthetic test / protocol-doc E.164 examples
    "972501234567",
    "0501234567",
    "972541234567",
    "0541234567",
    "9725081234",
    "972508123456",
    "9725081234567",
    "15551234567",
    # F7 SMS-fixture placeholder (the 3-part Hebrew thread's sender)
    "972541112233",
    # Mock static contacts in firmware/model/contacts.c
    "0521234567",
    "0549876543",
    "0501112223",
    "026234567",
    "0587778889",
    "025301234",
    "0534445556",
    "0592223334",
}

GENERIC_NAME_STOPWORDS = {
    "mom",
    "dad",
    "ima",
    "imma",
    "abba",
    "aba",
    "grandma",
    "grandpa",
    "safta",
    "saba",
    "family",
    "work",
    "doctor",
    "school",
    "dentist",
    "team",
    "eliyahu",
    "eli",
}

WALK_SKIP_DIRS = {
    ".git",
    ".hg",
    ".svn",
    ".pi-web",
    "__pycache__",
    ".pytest_cache",
    ".mypy_cache",
    ".ruff_cache",
    "node_modules",
    "vendor",
    "managed_components",
}

WALK_SKIP_REL_DIRS = {
    "data",
    "firmware/data",
    "firmware/host/data",
    "web/dist",
}

WALK_SKIP_REL_FILES = {
    "firmware/sdkconfig",
    "firmware/sdkconfig.old",
    "firmware/dependencies.lock",
    "firmware/compile_commands.json",
    "firmware/devices.json",
}


def norm_jid(raw: str) -> str:
    local, sep, domain = raw.strip().lower().partition("@")
    if not sep:
        return local
    # Strip multi-device suffix (:12 or .1) while keeping legacy group hyphens.
    local = re.sub(r"[:.][0-9]+$", "", local)
    return f"{local}@{domain}"


def phone_variants(raw: str) -> set[str]:
    digits = re.sub(r"\D", "", raw)
    if not digits:
        return set()
    out = {digits}
    if digits.startswith("972") and len(digits) in (11, 12):
        out.add("0" + digits[3:])
    elif digits.startswith("0") and len(digits) in (9, 10):
        out.add("972" + digits[1:])
    elif digits.startswith("1") and len(digits) == 11:
        out.add(digits[1:])
    elif len(digits) == 10 and digits[0] in "23456789":
        out.add("1" + digits)
    return out


def discover_files(root: Path) -> tuple[list[str], str]:
    """Prefer `git ls-files` inside a tracked checkout; fall back to walking."""
    try:
        proc = subprocess.run(
            ["git", "ls-files"],
            cwd=root,
            text=True,
            capture_output=True,
            check=False,
        )
        if proc.returncode == 0:
            files = [f for f in proc.stdout.splitlines() if f.strip()]
            # Verify `root` itself has tracked files (an unpacked archive sitting
            # inside an outer git repo returns rc=0 with 0 tracked files).
            if SELF_REL in files:
                return sorted(files), "git-ls-files"
    except (FileNotFoundError, subprocess.SubprocessError, OSError):
        pass

    walked: list[str] = []
    for dirpath, dirnames, filenames in os.walk(root):
        rel_dir = Path(dirpath).relative_to(root)
        rel_dir_posix = "" if rel_dir == Path(".") else rel_dir.as_posix()

        kept_dirs: list[str] = []
        for d in sorted(dirnames):
            if d in WALK_SKIP_DIRS:
                continue
            if d == "build" or d.startswith("build-") or d.startswith("cmake-build-"):
                continue
            child_rel = f"{rel_dir_posix}/{d}" if rel_dir_posix else d
            if child_rel in WALK_SKIP_REL_DIRS:
                continue
            if rel_dir_posix == "firmware" and d.startswith("data-"):
                continue
            kept_dirs.append(d)
        dirnames[:] = kept_dirs

        for fname in sorted(filenames):
            rel_file = f"{rel_dir_posix}/{fname}" if rel_dir_posix else fname
            if rel_file in WALK_SKIP_REL_FILES:
                continue
            walked.append(rel_file)

    return walked, "walk"


def clean_contact_label(text: str) -> str:
    # Strip trailing decorative symbols/emoji while keeping Latin/Hebrew letters, digits, punctuation.
    cleaned = re.sub(r"[^\w\u0590-\u05FF .'\-]+$", "", text, flags=re.UNICODE).strip()
    return re.sub(r"\s+", " ", cleaned)


def load_local_contacts() -> tuple[list[tuple[str, re.Pattern[str]]], set[str], set[str], bool]:
    """Load contact names, JIDs, and phones from ~/whatsapp-chat/contacts.md when present."""
    override = os.environ.get("PRIVACY_GUARD_CONTACTS")
    contacts_path = (
        Path(override).expanduser()
        if override is not None
        else Path.home() / "whatsapp-chat" / "contacts.md"
    )
    if not contacts_path.is_file():
        return [], set(), set(), False

    try:
        content = contacts_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return [], set(), set(), False

    names: set[str] = set()
    real_jids: set[str] = set()
    real_phones: set[str] = set()

    for m in JID_RE.finditer(content):
        real_jids.add(norm_jid(m.group(1)))
    for lid_m in re.finditer(r"\bLID[:\s]+([0-9]{10,20})\b", content):
        real_jids.add(f"{lid_m.group(1)}@lid")
        real_phones.add(lid_m.group(1))
    for rx in (PLUS_PHONE_RE, SEP_PHONE_RE, BARE_PHONE_RE):
        for m in rx.finditer(content):
            digits = re.sub(r"\D", "", m.group(1))
            if 9 <= len(digits) <= 15:
                real_phones.update(phone_variants(digits))

    table_kind: str | None = None
    for raw_line in content.splitlines():
        s = raw_line.strip()
        if s.startswith("## "):
            table_kind = None
            heading = s[3:].strip()
            if heading.lower().startswith("groups") or "(self)" in heading.lower():
                continue
            primary = clean_contact_label(re.split(r"\s*(?:\(|—|--|/)\s*", heading)[0])
            if len(primary) >= 3 and primary.lower() not in GENERIC_NAME_STOPWORDS:
                names.add(primary)
            continue

        if not s.startswith("|"):
            continue
        cols = [c.strip() for c in s.strip("|").split("|")]
        if not cols or set(cols[0]) <= {"-", " ", ":"}:
            continue
        if cols[0] == "Name / Alias":
            table_kind = "contacts"
            continue
        if cols[0] == "Group ID":
            table_kind = "groups"
            continue

        if table_kind == "contacts" and len(cols) >= 2:
            cell0 = re.sub(r"[*`]", "", cols[0]).strip()
            primary = clean_contact_label(re.split(r"\s*(?:\(|—|--|/)\s*", cell0)[0])
            if len(primary) >= 3 and primary.lower() not in GENERIC_NAME_STOPWORDS:
                names.add(primary)
            for quoted in re.findall(r'"([^"]{3,})"', f"{cols[0]} {cols[1]}"):
                q = clean_contact_label(quoted)
                if len(q) >= 3 and q.lower() not in GENERIC_NAME_STOPWORDS:
                    names.add(q)
        elif table_kind == "groups" and len(cols) >= 3:
            for quoted in re.findall(r'"([^"]{4,})"', cols[2]):
                q = clean_contact_label(quoted)
                if len(q) >= 4 and q.lower() not in GENERIC_NAME_STOPWORDS:
                    names.add(q)

    compiled_names: list[tuple[str, re.Pattern[str]]] = []
    for name in sorted(names, key=lambda n: (-len(n), n.lower())):
        pat = re.compile(
            r"(?<![\w\u0590-\u05FF])" + re.escape(name) + r"(?![\w\u0590-\u05FF])",
            re.IGNORECASE,
        )
        compiled_names.append((name, pat))

    return compiled_names, real_jids, real_phones, True


def is_allowed_jid(raw: str, real_jids: set[str], real_phones: set[str]) -> bool:
    nj = norm_jid(raw)
    if nj in real_jids:
        return False
    local = nj.partition("@")[0]
    digits = re.sub(r"\D", "", local.split("-", 1)[0])
    if digits and (phone_variants(digits) & real_phones):
        return False
    return nj in SYNTHETIC_JIDS


def is_allowed_phone(raw: str, real_phones: set[str]) -> bool:
    variants = phone_variants(raw)
    if not variants:
        return True
    if variants & real_phones:
        return False
    return bool(variants & SYNTHETIC_PHONES)


def is_allowed_waha_id(raw: str, real_jids: set[str], real_phones: set[str]) -> bool:
    parts = raw.split("_")
    # Format: (true|false)_<chat>[_<keyId>[_<participant>]]
    if len(parts) < 3:
        return False
    id_segments = [parts[1]]
    if len(parts) >= 4:
        id_segments.append(parts[3])
    for seg in id_segments:
        if "@" in seg:
            if not is_allowed_jid(seg, real_jids, real_phones):
                return False
        else:
            if not is_allowed_phone(seg, real_phones):
                return False
    return True


def is_prose_doc(rel: str) -> bool:
    return rel.endswith(".md") or rel in ("ESP32 phone.txt", "LICENSE")


def overlaps(span: tuple[int, int], occupied: list[tuple[int, int]]) -> bool:
    s, e = span
    return any(s < oe and os_ < e for os_, oe in occupied)


def scan_text_file(
    rel: str,
    text: str,
    contact_patterns: list[tuple[str, re.Pattern[str]]],
    real_jids: set[str],
    real_phones: set[str],
) -> list[tuple[str, int | None, str, str]]:
    violations: list[tuple[str, int | None, str, str]] = []
    check_names = bool(contact_patterns) and not is_prose_doc(rel)

    for lineno, line in enumerate(text.splitlines(), 1):
        occupied: list[tuple[int, int]] = []

        for m in WAHA_ID_RE.finditer(line):
            span = m.span(1)
            occupied.append(span)
            val = m.group(1)
            if not is_allowed_waha_id(val, real_jids, real_phones):
                violations.append((rel, lineno, "waha-id", val))

        for m in JID_RE.finditer(line):
            span = m.span(1)
            if overlaps(span, occupied):
                continue
            occupied.append(span)
            val = m.group(1)
            if not is_allowed_jid(val, real_jids, real_phones):
                violations.append((rel, lineno, "jid", val))

        for rx in (PLUS_PHONE_RE, SEP_PHONE_RE):
            for m in rx.finditer(line):
                span = m.span(1)
                if overlaps(span, occupied):
                    continue
                val = m.group(1)
                digits = re.sub(r"\D", "", val)
                if not (9 <= len(digits) <= 15):
                    continue
                occupied.append(span)
                if not is_allowed_phone(val, real_phones):
                    violations.append((rel, lineno, "phone", val))

        for m in BARE_PHONE_RE.finditer(line):
            span = m.span(1)
            if overlaps(span, occupied):
                continue
            occupied.append(span)
            val = m.group(1)
            if not is_allowed_phone(val, real_phones):
                violations.append((rel, lineno, "phone", val))

        if check_names:
            name_occupied: list[tuple[int, int]] = []
            for _name, pat in contact_patterns:
                for m in pat.finditer(line):
                    span = m.span(0)
                    if overlaps(span, name_occupied):
                        continue
                    name_occupied.append(span)
                    violations.append((rel, lineno, "contact", m.group(0)))

    return violations


def scan_binary_file(
    rel: str,
    data: bytes,
    real_jids: set[str],
    real_phones: set[str],
) -> list[tuple[str, int | None, str, str]]:
    for m in WAHA_BIN_RE.finditer(data):
        val = m.group(1).decode("ascii", errors="replace")
        if not is_allowed_waha_id(val, real_jids, real_phones):
            return [(rel, None, "waha-id", val)]
    for m in JID_BIN_RE.finditer(data):
        val = m.group(1).decode("ascii", errors="replace")
        if not is_allowed_jid(val, real_jids, real_phones):
            return [(rel, None, "jid", val)]
    return []


def main(argv: list[str] | None = None) -> int:
    args = argv if argv is not None else sys.argv[1:]
    root = Path(args[0]).resolve() if args else REPO_DIR

    files, mode = discover_files(root)
    contact_patterns, real_jids, real_phones, contacts_present = load_local_contacts()
    contacts_tag = (
        f"contacts=loaded({len(contact_patterns)} names)"
        if contacts_present
        else "contacts=absent"
    )

    violations: list[tuple[str, int | None, str, str]] = []

    for rel in files:
        path = root / rel
        if path.is_symlink() and not path.exists():
            continue
        try:
            data = path.read_bytes()
        except OSError as err:
            print(f"privacy-guard: could not read {rel}: {err}", file=sys.stderr)
            violations.append((rel, None, "io", "unreadable"))
            continue

        if b"\x00" not in data:
            text = data.decode("utf-8", errors="replace")
            violations.extend(
                scan_text_file(rel, text, contact_patterns, real_jids, real_phones)
            )
        else:
            violations.extend(scan_binary_file(rel, data, real_jids, real_phones))

    summary = f"({len(files)} files scanned, mode={mode}, {contacts_tag})"
    if violations:
        print(
            f"privacy-guard: FAIL {summary} — {len(violations)} privacy violation(s):"
        )
        for rel, lineno, kind, value in violations:
            where = f"{rel}:{lineno}" if lineno is not None else rel
            print(f"  {where} [{kind}]: {value}")
        print(
            "\nRemove the real identifier/contact from the file, or (only for a genuinely "
            "synthetic test/doc placeholder) add it to SYNTHETIC_JIDS / SYNTHETIC_PHONES in "
            "firmware/tools/privacy_guard.py.",
            file=sys.stderr,
        )
        return 1

    print(f"privacy-guard: PASS {summary}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
