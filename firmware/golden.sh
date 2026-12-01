#!/usr/bin/env bash
# golden.sh — the golden-frame gate engine (spec §16.1, issue #7).
#
# Usage:  ./golden.sh check    compare every scene with its committed frame
#         ./golden.sh update   rewrite the committed frames from scenes.txt
#                               (the ONLY way a golden frame changes)
#
# scenes.txt is the recipe list: one line per scene,
#     <frame> <kind> <flags...>
# kind=panel renders with --shot (device-pixel panel), kind=window with
# --shot-win (bezel + panel compose). Flags are passed verbatim to
# build-host/dumbphone-desktop. Shot mode freezes the clock at 20:36, so a
# scene is reproducible at any time.
#
# The chat data is pinned too: a scene that names no `--data` is rendered with
# the committed fixtures/chats.sample.json. Without that a scene would read the
# machine's own host/data/chats.json (untracked, Eli's real chats) and its frame
# would be irreproducible from a clone — which is how 33 frames came to differ
# on a clean checkout. A recipe that needs other data names its own file.
#
# Comparison is done on raw pixels: each render is compared against the
# committed PNG converted to PPM (ImageMagick embeds tIME/date chunks in
# PNGs it writes, so byte-comparing PNGs is not a meaningful check).
# `update` writes its frames with those chunks excluded, so a re-run rewrites
# a frame only when its pixels actually moved — a leg that fixes one screen
# does not churn all 90 files.
#
# The steady-state allocation contract (Phase 1, item 3): every scene is also
# checked for steady-state frame allocations. The render binary prints a
# machine-readable `[frame-allocs] steady-state allocs=N (steady ticks=S,
# alloc ticks=T, first-visit lazy ticks=V)` line on stderr and every tick
# that is neither a first-visit lazy-build tick nor the one tick presenting
# a freshly built page must count toward it. The per-scene ceiling lives in
# docs/constraints.json ("steady_state_max_frame_allocs_by_scene") — a scene
# that exceeds its ceiling, or that is missing from the table, fails the
# gate with the count + ceiling in its message, not with a bare "render
# failed". The render below is therefore doubly checked — pixels against
# the committed frame AND allocation against the per-scene ceiling.
#
# `check` never touches ../screenshots/ — renders go to a temp dir. It also
# fails if a committed frame has no recipe here (except the documented
# exclusions below), so a frame can never silently drop out of the gate.
#
# Run with no live dumbphone-desktop instance active: two instances share
# firmware/data/ (the storage stub's directory) and port 8099 when the server
# is on, and a busy machine makes renders flaky.

set -u

FW_DIR=$(cd "$(dirname "$0")" && pwd)
SHOTS="$FW_DIR/../screenshots"
BIN="$FW_DIR/build-host/dumbphone-desktop"
SCENES="$FW_DIR/scenes.txt"

# Frames that are live captures, not frozen states — no recipe, not checked.
EXCLUDED="browser-viewport.png"

mode=${1:-check}
[ "$mode" = check ] || [ "$mode" = update ] || {
    echo "usage: $0 check|update" >&2; exit 2; }

[ -x "$BIN" ] || { echo "golden: $BIN missing — run 'just build-desktop' first" >&2; exit 2; }
command -v magick >/dev/null 2>&1 || { echo "golden: ImageMagick (magick) not found" >&2; exit 2; }
[ -f "$SCENES" ] || { echo "golden: $SCENES missing" >&2; exit 2; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# ---- the worker pool -------------------------------------------------
#
# A scene is a whole process: boot the simulator, drive the keys, render one
# frame, exit — and almost all of that wall time is the process sleeping
# between simulated frames, not computing (a 132-scene run measures ~6 s of
# CPU against ~2 min 15 s of wall clock). So the scenes run several at a time.
# Each render gets its own empty store (`DP_DATA_DIR`), which is exactly what
# the old `rm -rf data/user` per scene did — no scene can see another's state,
# and the firmware/data/ directory is not touched at all any more.
#
# GOLDEN_JOBS overrides the width (default: one per core, at most 16).
jobs=${GOLDEN_JOBS:-$(nproc 2>/dev/null || echo 4)}
[ "$jobs" -gt 16 ] && jobs=16
[ "$jobs" -lt 1 ] && jobs=1

frames=(); kinds=(); flags_of=()
while IFS= read -r line || [ -n "$line" ]; do
    case "$line" in ''|\#*) continue ;; esac
    read -r f_frame f_kind f_flags <<< "$line"
    [ -n "${f_flags:-}" ] || f_flags=""
    frames+=("$f_frame"); kinds+=("$f_kind"); flags_of+=("$f_flags")
done < "$SCENES"
n=${#frames[@]}

# The per-scene steady-state allocation ceilings (docs/constraints.json,
# "steady_state_max_frame_allocs_by_scene") — loaded once, keyed by scene
# name. A scene missing from this table fails the gate.
declare -A ceilings=()
while IFS=$'\x01' read -r k v; do
    ceilings["$k"]="$v"
done < <(python3 - "$FW_DIR/../docs/constraints.json" <<'PY'
import json, sys
cons = json.load(open(sys.argv[1]))
for k, v in cons.get('steady_state_max_frame_allocs_by_scene', {}).get('value', {}).items():
    print(f"{k}\x01{v}")
PY
)

# Seed every render with its own store and the pinned chat data (see the
# header): a recipe that names no --data is rendered from the sample fixture.
render_one() {
    local idx=$1 frame=${frames[$1]} kind=${kinds[$1]} flags=${flags_of[$1]}
    local shot_flag=--shot
    [ "$kind" = window ] && shot_flag=--shot-win
    case " $flags " in
    *" --data "*) ;;
    *) flags="$flags --data $FW_DIR/fixtures/chats.sample.json" ;;
    esac
    mkdir -p "$tmp/store-$idx"
    # The typing-hint frames are committed against the pinned fixture blob
    # (t9_sample.base / t9_sample_he.base), so the shot path must NEVER
    # read the machine's own real dictionary (build-host/t9_dict_en.base) —
    # that would make a render irreproducible from a clean clone. Pin the
    # mapper's backing paths to the fixture; the gate itself rebuilds them.
    # shellcheck disable=SC2086  # flags are verbatim CLI words from scenes.txt
    if ! DP_DATA_DIR="$tmp/store-$idx" \
         DP_DICT_EN_PATH="$FW_DIR/build-host/t9_sample.base" \
         DP_DICT_HE_PATH="$FW_DIR/build-host/t9_sample_he.base" \
         "$BIN" $shot_flag "$tmp/f$idx.ppm" \
         $flags --no-server >/dev/null 2>"$tmp/err-$idx"; then
        tail -3 "$tmp/err-$idx" > "$tmp/fail-$idx" 2>/dev/null || true
    fi
}

running=0
for ((i = 0; i < n; i++)); do
    render_one "$i" &
    running=$((running + 1))
    if [ "$running" -ge "$jobs" ]; then
        wait -n 2>/dev/null || wait
        running=$((running - 1))
    fi
done
wait

# ---- verdicts, in scenes.txt order ----------------------------------
fail=0
failed_scenes=""

for ((i = 0; i < n; i++)); do
    frame=${frames[$i]}
    ref="$SHOTS/$frame.png"
    ppm="$tmp/f$i.ppm"

    # The machine-readable steady-state line, if the binary printed one.
    # The per-scene ceiling (docs/constraints.json,
    # steady_state_max_frame_allocs_by_scene) is the hard contract: the
    # scene must not allocate more than its ceiling-or-zero, and the scene
    # must be in the table.
    steady=""
    if [ -f "$tmp/err-$i" ]; then
        steady=$(grep -o '\[frame-allocs\] steady-state allocs=[0-9]*' "$tmp/err-$i" | tail -1 | sed 's/.*=//')
    fi
    if [ -n "$steady" ]; then
        ceiling=${ceilings[$frame]:-MISSING}
        if [ "$ceiling" = "MISSING" ]; then
            echo "FAIL $frame: steady-state allocs=$steady — no ceiling in docs/constraints.json (steady_state_max_frame_allocs_by_scene)" >&2
            fail=$((fail + 1)); failed_scenes="$failed_scenes $frame(frame-allocs)"
            continue
        fi
        if [ "$steady" -gt "$ceiling" ]; then
            echo "FAIL $frame: steady-state allocs=$steady exceeds ceiling=$ceiling (steady_state_max_frame_allocs_by_scene)" >&2
            fail=$((fail + 1)); failed_scenes="$failed_scenes $frame(frame-allocs)"
            continue
        fi
    fi

    if [ -f "$tmp/fail-$i" ] || [ ! -f "$ppm" ]; then
        echo "FAIL $frame: render failed" >&2
        fail=$((fail + 1)); failed_scenes="$failed_scenes $frame(render)"
        continue
    fi
    # A scene with no committed frame yet is a failure when CHECKING (a frame
    # can never silently drop out) but not when UPDATING: update is the only
    # path allowed to name a frame, so it must be able to seed a new scene's
    # frame too.
    if [ ! -f "$ref" ] && [ "$mode" = check ]; then
        echo "FAIL $frame: no committed frame at $ref" >&2
        fail=$((fail + 1)); failed_scenes="$failed_scenes $frame(missing)"
        continue
    fi

    if [ "$mode" = update ]; then
        magick "$ppm" -define png:exclude-chunk=date,time "$ref" \
            >/dev/null 2>&1 || {
            echo "FAIL $frame: cannot write $ref" >&2
            fail=$((fail + 1)); failed_scenes="$failed_scenes $frame(write)"
            continue; }
        echo "updated $frame.png"
        continue
    fi

    magick "$ref" "$tmp/ref$i.ppm" >/dev/null 2>&1 || {
        echo "FAIL $frame: cannot convert committed PNG to PPM" >&2
        fail=$((fail + 1)); failed_scenes="$failed_scenes $frame(convert)"
        continue; }
    if ! cmp -s "$ppm" "$tmp/ref$i.ppm"; then
        echo "FAIL $frame: differs from committed frame" >&2
        fail=$((fail + 1)); failed_scenes="$failed_scenes $frame"
    fi
done

# Coverage: every committed frame must have a recipe (or be excluded).
if [ "$mode" = check ]; then
    for png in "$SHOTS"/*.png; do
        name=${png##*/}
        covered=0
        for frame in "${frames[@]}"; do
            [ "$frame" = "${name%.png}" ] && { covered=1; break; }
        done
        if [ "$covered" = 0 ]; then
            is_excluded=0
            for ex in $EXCLUDED; do
                [ "$ex" = "$name" ] && is_excluded=1
            done
            if [ "$is_excluded" = 0 ]; then
                echo "FAIL $name: committed frame has no recipe in scenes.txt" >&2
                fail=$((fail + 1)); failed_scenes="$failed_scenes $name(uncovered)"
            fi
        fi
    done
fi

if [ "$fail" -gt 0 ]; then
    echo "golden ($mode): $fail of $n scene(s) failed:$failed_scenes" >&2
    exit 1
fi
echo "golden ($mode): all $n scenes OK"
