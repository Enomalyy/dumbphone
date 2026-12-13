#!/usr/bin/env python3
"""gen_brightness_curve.py — the quick-panel brightness curve's generator.

The slider travels in TRAVEL space (t = 0..MODEL_BRIGHT_TRAVEL_MAX), not in
percent. The curve gives the low band half the track:

  * t in [0, 500]      -> percent 1..10, linear (granular where it matters:
                          the bottom decade is where the lamp's effect on the
                          eye is greatest);
  * t in (500, 1000]   -> percent 10..100 logarithmic:
                          pct = 10 * 10^((t-500)/500)  (10 at mid-track,
                          ~32 at 75 %, 100 at full).

The percent table is committed into model/settings.c as a literal so every
target (x86 host, xtensa device, wasm) renders and steps IDENTICALLY — no
libm, no ULP drift across platforms. This script regenerates that table and
PROVES the properties the UI and the tests rely on:

  * pct(0) == 1 (the floor: the leftmost position is never off),
  * pct(500) == 10 (the band split lands on 10 % at mid-track),
  * pct(1000) == 100,
  * monotonic non-decreasing over the whole travel,
  * every percent 1..100 appears (the inverse is total),
  * round-trip: for every t, travel(pct(t)) lands within half a low-band
    width (<= 28 travel units) of t, and travel(pct) always maps back to
    the same pct.

Usage:  python3 tools/gen_brightness_curve.py          # verify + print table
        python3 tools/gen_brightness_curve.py --c      # print C literal only
"""
import sys

TRAVEL_MAX = 1000
MID = TRAVEL_MAX // 2          # 500: the band split


def pct_of_travel(t: int) -> int:
    if t <= MID:
        # low band: 1..10 linear, round-half-up
        return 1 + (9 * t * 2 + 500) // (2 * MID)
    # high band: 10 * 10^((t-MID)/MID), round-half-up
    x = (t - MID) / MID
    v = 10.0 * (10.0 ** x)
    return int(v + 0.5)


def table():
    return [pct_of_travel(t) for t in range(TRAVEL_MAX + 1)]


def travel_of_pct(tbl, pct: int) -> int:
    """The track's ends are the range's ends (1 % <-> t=0, 100 % <-> max);
    an interior percent restores to the midpoint of its (contiguous,
    monotonic) preimage."""
    if pct <= 1:
        return 0
    if pct >= 100:
        return TRAVEL_MAX
    lo = hi = -1
    for t, p in enumerate(tbl):
        if p == pct:
            if lo < 0:
                lo = t
            hi = t
    if lo < 0:
        raise AssertionError(f"pct {pct} not on the curve")
    return (lo + hi) // 2


def levels():
    """The key-step table: the curve sampled every TRAVEL_MAX/20, deduped."""
    tbl = table()
    out = []
    step = TRAVEL_MAX // 20
    for t in range(0, TRAVEL_MAX + 1, step):
        p = tbl[t]
        if not out or out[-1] != p:
            out.append(p)
    return out


def verify():
    tbl = table()
    assert tbl[0] == 1, "floor must be 1 %"
    assert tbl[MID] == 10, "mid-track must be 10 %"
    assert tbl[-1] == 100, "full travel must be 100 %"
    for a, b in zip(tbl, tbl[1:]):
        assert b >= a, f"curve not monotonic at {tbl.index(a)}"
    seen = set(tbl)
    assert seen == set(range(1, 101)), "curve must cover exactly 1..100"
    # round-trip t -> pct -> t: within half a low-band width
    half_band = MID / 9.0 / 2.0 + 1.0   # low band is ~55.6 travel per pct
    for t in range(TRAVEL_MAX + 1):
        t2 = travel_of_pct(tbl, tbl[t])
        assert abs(t - t2) <= half_band, f"round-trip drift at t={t}"
        assert tbl[travel_of_pct(tbl, tbl[t])] == tbl[t]
    # pct -> t -> pct is exact for every percent
    for p in range(1, 101):
        assert tbl[travel_of_pct(tbl, p)] == p, f"pct {p} round-trip"
    lv = levels()
    assert lv[0] == 1 and lv[-1] == 100
    assert all(b > a for a, b in zip(lv, lv[1:])), "levels strictly increase"
    assert all(p in seen for p in lv)
    # the fine band: every percent 1..10 is a level
    assert all(p in lv for p in range(1, 11)), "levels must step 1..10 finely"
    return tbl, lv


def main():
    tbl, lv = verify()
    print("// properties verified: floor=1, mid=10, top=100, monotonic, "
          "covers 1..100, round-trip ok, levels ok", file=sys.stderr)
    if "--c" in sys.argv:
        print(f"static const uint8_t k_travel_pct[{TRAVEL_MAX + 1}] = {{")
        for i in range(0, TRAVEL_MAX + 1, 20):
            print("    " + ", ".join(f"{v:3d}" for v in tbl[i:i + 20]) + ",")
        print("};")
        print()
        print(f"const uint8_t MODEL_BRIGHT_LEVELS[MODEL_BRIGHT_LEVELS_N] = {{")
        for i in range(0, len(lv), 10):
            print("    " + ", ".join(f"{v:3d}" for v in lv[i:i + 10]) + ",")
        print("};")
    else:
        print("levels:", lv)


if __name__ == "__main__":
    main()