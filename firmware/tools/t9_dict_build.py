#!/usr/bin/env python3
"""t9_dict_build.py — build the base T9 dictionary blob (issue #34 P1a).

The design authority is docs/t9-keyboard-design.md §2/§3; this tool implements
that layout exactly:

    header (64 B)
    entry table   (8 B per word, sorted by T9 key, best frequency first)
    4-digit LUT   (4096 x u32: where each 4-digit prefix's slice starts)
    prefix table  (584 x u16[6]: top candidates for 1, 2 and 3 digits)
    string pool   (NUL-terminated display words)

The base dictionary is read-only flash, memory-mapped on the S3, and costs no
RAM. Inputs are frequency-ranked word lists (word<TAB>count) — OpenSubtitles
dialogue ranking from hermitdave/FrequencyWords — optionally validated against
a spelling list (/usr/share/dict/words) so junk tokens never become candidates.

Reproducibility: `--pins FILE` makes the build refuse any input whose sha256
does not match the pinned value. Pins live in the repo; the inputs (multi-MB)
and the blob (an artefact) do not.

    tools/t9_dict_build.py --freq en_50k.txt --spell /usr/share/dict/words \
        --lang latin --limit 30000 --pins tools/t9_dict.pins \
        --out build-host/t9_dict_en.base
"""

import argparse
import hashlib
import json
import struct
import sys
import zlib

MAGIC = b"T9D1"
VERSION = 1
HEADER_LEN = 64
ENTRY_LEN = 8
LUT_N = 4096          # 8**4
PREFIX_N = 8 + 64 + 512
PREFIX_TOP = 6        # candidates kept per 1-3 digit prefix
PREFIX_EXACT_MAX = 4  # of those, how many may be exact-length matches
WORD_MAX = 12         # key length cap (letters), part of the format
POOL_OFFSET_BITS = 20

LANG_LATIN = 0
LANG_HEBREW = 1

# --- key tables -----------------------------------------------------------
# Latin: classic 3-letter groups, apostrophes never produce a digit.
LATIN_KEYS = {
    "abc": "2", "def": "3", "ghi": "4", "jkl": "5",
    "mno": "6", "pqrs": "7", "tuv": "8", "wxyz": "9",
}

# Hebrew, per docs/t9-keyboard-design.md and issue #34's Hebrew comment:
# 22 letters over the same 8 keys (alphabetical groups of three), and the
# five final forms fold onto their base letter so the 8x8x8x8 space holds.
#   2 אבג   3 דהו   4 זחט   5 יכל   6 מנס   7 עפצ   8 קרש   9 ת
HEBREW_KEYS = {
    "אבג": "2", "דהו": "3", "זחט": "4", "יכלך": "5",
    "מנסם": "6", "עפצף": "7", "קרשץ": "8", "ת": "9",
}


def build_key_map(lang):
    m = {}
    table = LATIN_KEYS if lang == LANG_LATIN else HEBREW_KEYS
    for letters, digit in table.items():
        for ch in letters:
            m[ch] = digit
    return m


LATIN_EXTRA = set("abcdefghijklmnopqrstuvwxyz'")

# Dialogue words that a spelling list rejects but a phone must know. Deliberately
# short: anything not listed and not spelled is dropped as junk ("'s", "t").
def _allow_list():
    return set("""a i an ok okay yeah yep nope no yes hi hey hello thanks thank bye
goodbye please sorry lol omg wtf btw im ive ill id youre youve youll theyre weve
dont cant wont isnt wasnt arent didnt doesnt couldnt wouldnt shouldnt thats whats
lets hes shes its gonna wanna gotta kinda sorta dunno lemme gimme hmm mm uh um
mr mrs ms dr st vs etc""".split())


LATIN_ALLOW = _allow_list()

# One- and two-letter tokens are the noisiest band in a subtitle count: initials,
# acronym fragments, transliterated filler. A phone needs "of", "to", "ok" —
# it does not need "ba", "cb", "aa". Everything outside these lists is dropped
# from the Latin dictionary; longer words are still validated against the
# spelling list.
LATIN_ONE = set("ai")
# Hebrew's real one-letter words are the function letters (and, in, to, the,
# that, from, as). A subtitle count also carries initials and noise (a bare ג
# at the top of the list); those must not be candidates.
HEBREW_ONE = set("ובלהשמכ")
LATIN_TWO = set("""of to in it is be as at so we he by or on do if me my up an go
no us am ah oh hi ok yo uh um ha eh tv pc dj cd pm gm mr ms dr st vs id ie eg ty
np gg dm om btw""".split())

# Subtitle counts carry contractions without their apostrophe. Put the mark
# back for the unambiguous ones; the key never includes it either way (3668).
# Deliberately not applied to real words that share the spelling (ill, id, wed,
# well, its, hell, shell).
CONTRACTION_DISPLAY = {
    "dont": "don't", "cant": "can't", "wont": "won't", "aint": "ain't",
    "isnt": "isn't", "arent": "aren't", "wasnt": "wasn't", "werent": "weren't",
    "didnt": "didn't", "doesnt": "doesn't", "couldnt": "couldn't",
    "wouldnt": "wouldn't", "shouldnt": "shouldn't", "hasnt": "hasn't",
    "havent": "haven't", "hadnt": "hadn't", "im": "i'm", "ive": "i've",
    "youre": "you're", "youve": "you've", "youll": "you'll",
    "youd": "you'd", "theyre": "they're", "theyve": "they've",
    "theyll": "they'll", "thats": "that's", "whats": "what's",
    "lets": "let's", "hes": "he's", "shes": "she's",
}


class BuildError(Exception):
    pass


def die(msg):
    raise BuildError(msg)


def read_freq(path, keymap):
    """word -> count. Tokens that cannot be produced by the keypad are dropped
    here, so nothing downstream has to think about them twice."""
    words = {}
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            parts = line.split()
            if len(parts) != 2:
                continue
            word, count = parts
            try:
                count = int(count)
            except ValueError:
                continue
            w = word.lower()
            if len(w) < 1 or len(w) > WORD_MAX:
                continue
            if w[0] == "'" or w[-1] == "'":
                continue
            if any(ch not in keymap and ch != "'" for ch in w):
                continue
            if not any(ch in keymap for ch in w):
                continue
            w = CONTRACTION_DISPLAY.get(w, w)
            words[w] = max(words.get(w, 0), count)
    if not words:
        die(f"{path}: no usable words")
    return words


def read_spellings(path):
    out = set()
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            w = line.strip().lower()
            if w and "/" in w:          # dict(1) alternation suffix
                w = w.split("/", 1)[0]
            if w:
                out.add(w)
    return out


def t9_key(word, keymap):
    return "".join(keymap[ch] for ch in word if ch in keymap)


def key_code(digits, n):
    """Value of the first n digits, base 8; missing digits treated as 0.
    Used for the LUT and the prefix table; n is 1..4."""
    v = 0
    for i in range(n):
        d = int(digits[i]) - 2 if i < len(digits) else 0
        v = (v << 3) | d
    return v


def cont_pack(digits):
    """Digits 5..12 trimmed after the key, 3 bits each, MSB first and
    left-aligned in 24 bits so the first continuation digit always sits in
    bits 21..23 (the engine's cont_digit() depends on it)."""
    v = 0
    n = max(0, min(len(digits), WORD_MAX) - 4)
    for i in range(4, min(len(digits), WORD_MAX)):
        v = (v << 3) | (int(digits[i]) - 2)
    return v << (24 - 3 * n)


def rank_byte(count, hi, lo):
    """Log-quantised frequency rank: 0 = most frequent, 255 = least.
    Only the order matters to the engine; the log curve keeps the top of a
    bucket from being compressed into a few values."""
    import math
    if hi <= lo:
        return 0
    t = (math.log(max(count, 1)) - math.log(max(lo, 1))) / (math.log(hi) - math.log(max(lo, 1)))
    t = min(1.0, max(0.0, t))
    # 0 = most frequent. The engine sorts ascending, so invert the log curve.
    return int(round((1.0 - t) * 255))


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def check_pins(pins_path, inputs, lang_name):
    try:
        with open(pins_path, "r", encoding="utf-8") as f:
            pins = json.load(f)
    except FileNotFoundError:
        die(f"{pins_path}: no pins file (create it with --write-pins)")
    for role, path in inputs:
        if path is None:
            continue
        want = pins.get(lang_name, {}).get(role)
        if not want:
            continue        # not pinned for this language/role
        got = sha256_file(path)
        if got != want:
            die(f"{path}: sha256 {got} does not match pinned {want} "
                f"({lang_name}/{role})")
    return pins


def build(args):
    lang = LANG_HEBREW if args.lang == "hebrew" else LANG_LATIN
    keymap = build_key_map(lang)

    if args.pins:
        inputs = [("freq", args.freq), ("spell", args.spell)]
        check_pins(args.pins, inputs, args.lang)

    words = read_freq(args.freq, keymap)

    # One- and two-letter tokens are curated, not spelling-checked: a subtitle
    # count is full of initials and filler that a keypad must not offer.
    if lang == LANG_LATIN:
        short_kept = {w: c for w, c in words.items()
                      if (len(w) > 2 or (len(w) == 1 and w in LATIN_ONE)
                          or (len(w) == 2 and w in LATIN_TWO))}
    else:
        short_kept = {w: c for w, c in words.items()
                      if len(w) > 1 or w in HEBREW_ONE}
    if len(short_kept) != len(words):
        print(f"short-word filter: dropped {len(words) - len(short_kept)} "
              f"token(s) the keypad must not offer")
    words = short_kept

    if args.spell:
        spell = read_spellings(args.spell)
        allow = LATIN_ALLOW if lang == LANG_LATIN else set()
        kept = {}
        for w, c in words.items():
            base = w.replace("'", "")
            if len(w) <= 2:
                kept[w] = c          # curated above
            elif base in spell or w in spell or w in allow or base in allow:
                kept[w] = c
        dropped = len(words) - len(kept)
        words = kept
        if len(words) < 1000:
            die(f"spelling filter left only {len(words)} words — wrong --spell file?")
        print(f"spelling filter: kept {len(words)}, dropped {dropped}")

    # Rank, cap, dedupe by (key, word).
    ordered = sorted(words.items(), key=lambda kv: (-kv[1], kv[0]))
    if args.limit and len(ordered) > args.limit:
        ordered = ordered[:args.limit]

    seen = {}
    for w, c in ordered:
        k = t9_key(w, keymap)
        if not k:
            continue
        seen[(k, w)] = c
    if len(seen) > 0xFFFF:
        die(f"{len(seen)} words exceed the 16-bit entry index — lower --limit")
    if not seen:
        die("no words survived")

    hi = max(seen.values())
    lo = min(seen.values())

    # Sort: by key lexicographically (shorter first), then best frequency first,
    # then the word itself so builds are byte-identical.
    entries = sorted(seen.items(), key=lambda kv: (kv[0][0], -kv[1], kv[0][1]))

    # String pool. Order is the entry order so a scan reads forward; the pool
    # offset field is 20 bits.
    pool = bytearray()
    word_off = []
    for (k, w), _c in entries:
        word_off.append(len(pool))
        pool += w.encode("utf-8") + b"\0"
    if len(pool) >= (1 << POOL_OFFSET_BITS):
        die(f"string pool {len(pool)} B exceeds the 20-bit offset field")

    # 4-digit LUT: start index of each 4-digit prefix among keys >= 4 long.
    lut = [0] * LUT_N
    by_code = {}
    for i, ((k, _w), _c) in enumerate(entries):
        if len(k) >= 4:
            by_code.setdefault(key_code(k, 4), i)
    last = len(entries)
    for code in range(LUT_N - 1, -1, -1):
        if code in by_code:
            last = by_code[code]
        lut[code] = last
    # corner: entries shorter than 4 sort before their longer extensions, and a
    # shorter key can sit between two buckets. LUT values stay non-decreasing;
    # the engine re-checks keylen and prefix, so an interloper is skipped.

    # Prefix table: for 1..3 digits, up to PREFIX_TOP entry indices, exact
    # matches first (best rank), then completions by rank.
    pre = [[0xFFFF] * PREFIX_TOP for _ in range(PREFIX_N)]
    pre_base = {1: 0, 2: 8, 3: 72}
    exact_slots = {n: [] for n in (1, 2, 3)}
    comp_slots = {n: [] for n in (1, 2, 3)}
    for i, ((k, _w), c) in enumerate(entries):
        for n in (1, 2, 3):
            if len(k) < n:
                break
            code = key_code(k, n)
            slot = pre_base[n] + code
            if len(k) == n:
                exact_slots[n].append((c, i, slot))
            else:
                comp_slots[n].append((c, i, slot))

    for n in (1, 2, 3):
        exact_slots[n].sort(key=lambda t: (-t[0], t[1]))
        comp_slots[n].sort(key=lambda t: (-t[0], t[1]))
        # assign exact first, max PREFIX_EXACT_MAX per slot
        per_slot = {}
        for _c, i, slot in exact_slots[n]:
            lst = per_slot.setdefault(slot, [])
            if len(lst) < PREFIX_EXACT_MAX:
                lst.append(i)
        for _c, i, slot in comp_slots[n]:
            lst = per_slot.setdefault(slot, [])
            if len(lst) < PREFIX_TOP:
                lst.append(i)
        for slot, lst in per_slot.items():
            pre[slot] = list(lst) + [0xFFFF] * (PREFIX_TOP - len(lst))

    # Pack.
    entry_off = HEADER_LEN
    lut_off = entry_off + ENTRY_LEN * len(entries)
    pre_off = lut_off + 4 * LUT_N
    pool_off = pre_off + 2 * PREFIX_TOP * PREFIX_N

    body = bytearray()
    for i, ((k, w), c) in enumerate(entries):
        if not (0 < len(k) <= WORD_MAX):
            die(f"bad key length for {w!r}")
        rank = rank_byte(c, hi, lo)
        off = word_off[i]
        w0 = (len(k) & 0xF) | ((rank & 0xFF) << 4) | ((off & 0xFFFFF) << 12)
        w1 = cont_pack(k)
        body += struct.pack("<II", w0, w1)
    for code in range(LUT_N):
        body += struct.pack("<I", lut[code])
    for row in pre:
        body += struct.pack("<" + "H" * PREFIX_TOP, *row)
    body += pool

    total = HEADER_LEN + len(body)
    crc = zlib.crc32(bytes(body)) & 0xFFFFFFFF
    header = struct.pack(
        "<4sHHIIIIIIIII",
        MAGIC, VERSION, 0,
        total, len(entries),
        entry_off, lut_off, pre_off, pool_off, len(pool),
        lang, crc,
    )
    header += b"\0" * (HEADER_LEN - len(header))
    assert len(header) == HEADER_LEN

    blob = header + bytes(body)
    if args.out == "-":
        sys.stdout.buffer.write(blob)
    else:
        with open(args.out, "wb") as f:
            f.write(blob)

    if args.words_out:
        with open(args.words_out, "w", encoding="utf-8") as f:
            for (k, w), c in entries:
                f.write(f"{w}\t{k}\t{c}\n")

    if args.write_pins and args.out != "-":
        pins = {}
        for role, path in (("freq", args.freq), ("spell", args.spell)):
            if path:
                pins[role] = sha256_file(path)
        with open(args.write_pins, "w", encoding="utf-8") as f:
            json.dump({args.lang: pins}, f, indent=2, sort_keys=True)
            f.write("\n")

    print(f"wrote {args.out}: {total} bytes, {len(entries)} words, "
          f"pool {len(pool)} B, lang {args.lang}, crc32 {crc:08x}")
    print(f"  entries {ENTRY_LEN * len(entries)} B, lut {4 * LUT_N} B, "
          f"prefix {2 * PREFIX_TOP * PREFIX_N} B, header {HEADER_LEN} B")
    if args.out != "-":
        print(f"  sha256 {sha256_file(args.out)}")


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--freq", required=True, help="word<TAB>count frequency list")
    ap.add_argument("--spell", help="spelling list to validate against (optional)")
    ap.add_argument("--lang", default="latin", choices=["latin", "hebrew"])
    ap.add_argument("--limit", type=int, default=30000, help="words kept (0 = all)")
    ap.add_argument("--out", required=True, help="blob path ('-' = stdout)")
    ap.add_argument("--words-out", help="optional word/key/count report")
    ap.add_argument("--pins", help="pins file: refuse inputs whose sha256 differs")
    ap.add_argument("--write-pins", help="write the pins file for this build")
    args = ap.parse_args(argv)
    try:
        build(args)
    except BuildError as e:
        print(f"t9_dict_build: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
