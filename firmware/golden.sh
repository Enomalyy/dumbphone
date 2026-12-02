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
# alloc ticks=T, first-visit lazy ticks=V) app_allocs=A render_allocs=R` line
# on stderr, once per render pass (two renders in one invocation produce one
# line per pass). Every tick that is not a first-visit lazy-build tick and
# not the scene's one-time show tick counts toward the totals. app_allocs is
# judged against its own per-scene table (steady_state_max_app_allocs_by_scene):
# 0 wherever the scene's steady state is a still frame — the contract that
# catches any per-refresh lv_malloc — and the scene's legitimate text/list
# writes otherwise (decisions.md §32). The total is judged against
# the per-scene ceiling in docs/constraints.json
# ("steady_state_max_frame_allocs_by_scene"), which exists to cap LVGL's own
# render-time allocation classes (draw tasks, glyph cache fills, bidi text
# shaping) — those move per scene and are not zero. A scene that exceeds its
# total ceiling, or exceeds its app ceiling, or is missing from either table,
# or prints no marker line, fails the gate with the counts in its
# message, not with a bare "render failed". Every pass is judged, not just
# the last — a two-pass render cannot hide a regression behind its tail. The
# render below is therefore doubly checked — pixels against the committed
# frame AND allocations against the contracts.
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
declare -A app_ceilings=()
while IFS=$'\x01' read -r k v a; do
    ceilings["$k"]="$v"
    app_ceilings["$k"]="$a"
done < <(python3 - "$FW_DIR/../docs/constraints.json" <<'PY'
import json, sys
cons = json.load(open(sys.argv[1]))
tot = cons.get('steady_state_max_frame_allocs_by_scene', {}).get('value', {})
app = cons.get('steady_state_max_app_allocs_by_scene', {}).get('value', {})
for k, v in tot.items():
    print(f"{k}\x01{v}\x01{app.get(k, 'MISSING')}")
PY
)

# Baseline mode (DP_ALLOC_BASELINE=1): print every scene's measured app /
# total / render counts instead of judging them. This is how the per-scene
# tables in docs/constraints.json are re-derived after a deliberate change;
# it never rewrites a file, and it is not part of the gate.
BASELINE=${DP_ALLOC_BASELINE:-}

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

    # The machine-readable steady-state lines, if the binary printed them.
    # The per-scene ceiling (docs/constraints.json,
    # steady_state_max_frame_allocs_by_scene) is the hard contract on the
    # TOTAL, and app_allocs must be at or under its per-scene app ceiling
    # (steady_state_max_app_allocs_by_scene) — exact 0 for the 92 scenes
    # whose ceiling is 0, up to 129 for the 59 non-zero scenes. Render-side
    # allocations are judged by the total ceiling; the app ceiling is the
    # exact-zero ratchet for the zero-ceiling scenes. The marker
    # line is MANDATORY — a scene that prints none, or prints a malformed
    # one, fails the gate naming the scene. Every pass is judged, not just
    # the last: a two-pass render emits its own line(s) per pass and each
    # must pass (a suppressed or lie in one pass must not hide behind the
    # tail).
    if [ ! -f "$tmp/err-$i" ] || [ -z "$(grep -o '\[frame-allocs\]' "$tmp/err-$i" 2>/dev/null)" ]; then
        echo "FAIL $frame: no [frame-allocs] line — steady-state report missing (or stdout captured)" >&2
        fail=$((fail + 1)); failed_scenes="$failed_scenes $frame(frame-allocs-missing)"
        continue
    fi
    pass_fail=0
    pass_num=0
    while IFS= read -r line; do
        pass_num=$((pass_num + 1))
        local_steady=$(sed -n 's/.*steady-state allocs=\([0-9]*\).*/\1/p' <<<"$line")
        local_app=$(sed -n 's/.*app_allocs=\([0-9]*\).*/\1/p' <<<"$line")
        local_render=$(sed -n 's/.*render_allocs=\([0-9]*\).*/\1/p' <<<"$line")
        if [ -z "$local_steady" ] || [ -z "$local_app" ]; then
            echo "FAIL $frame: malformed [frame-allocs] line (pass $pass_num): $line" >&2
            pass_fail=1
            continue
        fi
        ceiling=${ceilings[$frame]:-MISSING}
        if [ "$ceiling" = "MISSING" ]; then
            echo "FAIL $frame: steady-state allocs=$local_steady — no ceiling in docs/constraints.json (steady_state_max_frame_allocs_by_scene)" >&2
            pass_fail=1
            continue
        fi
        if [ "$local_steady" -gt "$ceiling" ]; then
            echo "FAIL $frame: steady-state allocs=$local_steady exceeds ceiling=$ceiling (steady_state_max_frame_allocs_by_scene) [pass $pass_num]" >&2
            pass_fail=1
            continue
        fi
        app_ceiling=${app_ceilings[$frame]:-MISSING}
        if [ -n "$BASELINE" ]; then
            echo "BASELINE $frame app=$local_app total=$local_steady render=$local_render"
        elif [ "$app_ceiling" = "MISSING" ]; then
            echo "FAIL $frame: app_allocs=$local_app — no ceiling in docs/constraints.json (steady_state_max_app_allocs_by_scene)" >&2
            pass_fail=1
            continue
        elif [ "$local_app" -gt "$app_ceiling" ]; then
            if [ "$app_ceiling" = "0" ]; then
                echo "FAIL $frame: app_allocs=$local_app — steady-state app allocations must be 0 [pass $pass_num]" >&2
            else
                echo "FAIL $frame: app_allocs=$local_app exceeds app ceiling=$app_ceiling (steady_state_max_app_allocs_by_scene) [pass $pass_num]" >&2
            fi
            pass_fail=1
            continue
        fi
        if [ -z "$local_render" ]; then
            echo "FAIL $frame: malformed [frame-allocs] line (missing render_allocs): $line" >&2
            pass_fail=1
        fi
    done < <(grep -o '\[frame-allocs\].*' "$tmp/err-$i")
    if [ "$pass_fail" -gt 0 ]; then
        fail=$((fail + 1)); failed_scenes="$failed_scenes $frame(frame-allocs)"
        continue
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

# sim-clock telemetry: the [sim-clock] line every render prints (peak UI
# stall, budget violations, over-budget frames) is surfaced per scene.
# Report-only — a scene can never fail because the clock is over budget;
# the counter must only be visible in the gate log.
sim_clock_seen=0
for ((i = 0; i < n; i++)); do
    if [ -f "$tmp/err-$i" ]; then
        line=$(sed -n 's/.*\[sim-clock\] \(.*\)$/\1/p' "$tmp/err-$i" 2>/dev/null | head -1)
        if [ -n "$line" ]; then
            sim_clock_seen=$((sim_clock_seen + 1))
            echo "sim-clock ${frames[$i]}: [sim-clock] $line"
        fi
    fi
done
echo "sim-clock: $sim_clock_seen of $n scenes reported a line"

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
