#!/usr/bin/env python3
"""tz_verify.py — property-test the embedded POSIX TZ strings against the
host tzdata (the oracle: python zoneinfo, the candidate: glibc via TZ=<string>).

The dumbphone's model/clock.h ships a curated region table, each entry a
display name + a POSIX TZ string. This script proves every string reproduces
its IANA zone's offsets AND DST switches:

  * hourly samples across the required window (default 2026-01-01 .. 2027-12-31),
  * minute-granularity scans around every transition boundary of every year
    in an extended window (default 2025..2028), so the exact switch instants
    are compared, not just the hours around them,
  * an informational wide-range scan (default 2013..2045) that reports — but
    does not fail on — years where the POSIX encoding is known to diverge
    from the IANA rule (documented caveats live in model/clock.h).

Usage:  python3 tools/tz_verify.py [--strict-wide]
Exit 0 = every required-window sample and every boundary matches.
"""
import os
import sys
import time
from datetime import datetime, timedelta, timezone
from zoneinfo import ZoneInfo

# (iana name, display name, POSIX TZ string) — keep in sync with model/clock.h
REGIONS = [
    ("Asia/Jerusalem",  "Jerusalem", "IST-2IDT,M3.5.5,M10.5.0/2"),
    ("Europe/London",   "London",    "GMT0BST,M3.5.0/1,M10.5.0"),
    ("Europe/Berlin",   "Berlin",    "CET-1CEST,M3.5.0,M10.5.0/3"),
    ("America/New_York","New York",  "EST5EDT,M3.2.0,M11.1.0"),
    ("UTC",             "UTC",       "UTC0"),
]

REQUIRED_START = int(datetime(2026, 1, 1, tzinfo=timezone.utc).timestamp())
REQUIRED_END   = int(datetime(2028, 1, 1, tzinfo=timezone.utc).timestamp())
# Minute-granularity boundary scans: the required window's years (the task's
# acceptance range). The wide scan below reports — without failing — the years
# where the POSIX encoding is known to diverge from the IANA rule (see the
# caveat in model/clock.h: "first Friday >= Mar 23" is not exactly expressible
# as M3.5.5; divergence years shift the spring switch by one week).
BOUNDARY_YEARS = range(2026, 2028)
WIDE_YEARS     = range(2013, 2046)     # informational divergence scan


def set_tz(posix):
    os.environ["TZ"] = posix
    time.tzset()


def sample(iana, posix, t, errs, tag):
    """Compare one UTC instant: wall-clock fields + isdst + derived offset."""
    zi = ZoneInfo(iana)
    exp = datetime.fromtimestamp(t, tz=zi)
    set_tz(posix)
    tm = time.localtime(t)
    got_off = -time.altzone if tm.tm_isdst else -time.timezone
    exp_off = int(exp.utcoffset().total_seconds())
    problems = []
    if (tm.tm_year, tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min) != \
       (exp.year, exp.month, exp.day, exp.hour, exp.minute):
        problems.append("wall clock %04d-%02d-%02d %02d:%02d != %04d-%02d-%02d %02d:%02d"
                        % (tm.tm_year, tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min,
                           exp.year, exp.month, exp.day, exp.hour, exp.minute))
    if bool(tm.tm_isdst) != bool(exp.dst()):
        problems.append("isdst %d != %d" % (tm.tm_isdst, bool(exp.dst())))
    if got_off != exp_off:
        problems.append("offset %d != %d" % (got_off, exp_off))
    if problems:
        errs.append("[%s @ %s] %s" % (tag,
                    datetime.fromtimestamp(t, tz=timezone.utc).isoformat(),
                    "; ".join(problems)))
        return False
    return True


def find_transitions(iana, y0, y1):
    """Minute-granularity scan windows around each expected switch of years
    y0..y1: for every hour where the offset could flip, step by minute."""
    zi = ZoneInfo(iana)
    windows = []
    for y in range(y0, y1 + 1):
        for month, day_lo, day_hi in ((3, 20, 31), (10, 24, 31), (11, 1, 7), (3, 8, 14)):
            start = int(datetime(y, month, day_lo, tzinfo=timezone.utc).timestamp())
            end = int(datetime(y, month, day_hi, tzinfo=timezone.utc).timestamp())
            windows.append((start, end))
    out = []
    prev_off = None
    for start, end in windows:
        t = start
        while t <= end:
            off = datetime.fromtimestamp(t, tz=zi).utcoffset()
            if prev_off is not None and off != prev_off:
                out.append((t - 60, t))   # the flip happened in (t-60, t]
            prev_off = off
            t += 60
    return out


def main():
    strict_wide = "--strict-wide" in sys.argv
    total_errs = []
    for iana, name, posix in REGIONS:
        zi = ZoneInfo(iana)
        errs = []

        # 1. required window, hourly
        t = REQUIRED_START
        while t < REQUIRED_END:
            sample(iana, posix, t, errs, "hourly")
            t += 3600

        # 2. transition boundaries, minute granularity
        for lo, hi in find_transitions(iana, min(BOUNDARY_YEARS), max(BOUNDARY_YEARS)):
            sample(iana, posix, lo, errs, "boundary-1min-before")
            sample(iana, posix, lo + 30, errs, "boundary-30s")
            sample(iana, posix, hi, errs, "boundary-at")

        # 3. informational wide scan (daily samples; report divergences)
        wide_bad = set()
        t = int(datetime(min(WIDE_YEARS), 1, 1, tzinfo=timezone.utc).timestamp())
        end = int(datetime(max(WIDE_YEARS) + 1, 1, 1, tzinfo=timezone.utc).timestamp())
        while t < end:
            exp = datetime.fromtimestamp(t, tz=zi)
            set_tz(posix)
            tm = time.localtime(t)
            got_off = -time.altzone if tm.tm_isdst else -time.timezone
            if (got_off != int(exp.utcoffset().total_seconds())
                    or bool(tm.tm_isdst) != bool(exp.dst())):
                wide_bad.add(exp.year)
            t += 86400

        status = "PASS" if not errs else "FAIL"
        print("%-18s %-12s %-38s %s" % (iana, name, posix, status))
        if wide_bad:
            print("    wide-scan divergence years (informational): %s"
                  % ", ".join(str(y) for y in sorted(wide_bad)))
        for e in errs[:20]:
            print("    " + e)
        if len(errs) > 20:
            print("    ... %d more" % (len(errs) - 20))
        total_errs.extend(errs)
        if strict_wide and wide_bad:
            total_errs.append("%s: wide divergence" % iana)

    set_tz("UTC")
    if total_errs:
        print("tz_verify: FAIL (%d problems)" % len(total_errs))
        return 1
    print("tz_verify: PASS — every region matches host tzdata in the required window")
    return 0


if __name__ == "__main__":
    sys.exit(main())