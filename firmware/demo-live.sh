#!/bin/sh
# demo-live.sh — start the internal live demo (issue #33): the real desktop
# simulator on the relay transport (live WhatsApp traffic via the relay,
# no chat fixture), plus a static server for web/dist, and print the URLs.
#
# Usage: demo-live.sh [--smoke]
#   --smoke   launch the simulator with the FIXTURE transport (no network
#             traffic) for one frame-pump and exit — verifies the machinery
#             without touching Eli's WhatsApp.
#
# The frame server (default port 8099) is the live view; web/dist is the
# static case page (it uses the wasm/fixture build — stream mode lives in
# the dumbphone-demo worktree, which is owned by someone else).
set -e

here=$(cd "$(dirname "$0")" && pwd)
smoke=0
for arg in "$@"; do
    case "$arg" in
        --smoke) smoke=1 ;;
        *) echo "demo-live: unknown argument '$arg'" >&2; exit 2 ;;
    esac
done

sim_bin="$here/build-host/dumbphone-desktop"
web_dist="$here/../web/dist"

if [ ! -x "$sim_bin" ]; then
    echo "demo-live: $sim_bin missing — run 'just build-desktop' first" >&2
    exit 2
fi

if [ "$smoke" = "1" ]; then
    # Smoke: fixture transport, no-server, no network, exits on its own.
    # Shot mode exits on its own once it has pumped frames; no server, no
    # network, fixture transport — verifies the machinery without touching
    # Eli's WhatsApp.
    exec timeout -k 5 120 "$sim_bin" --transport fixture --no-server \
        --shot /tmp/dumbphone-demo-smoke.ppm --frames 40
fi

# The relay transport needs a ws:// URL + device token (the relay server's
# peer; see relay/README.md). Bring them in via the environment or a small
# envfile — no tokens are invented here.
if [ -z "$RELAY_URL" ] || [ -z "$RELAY_TOKEN" ]; then
    echo "demo-live: set RELAY_URL (ws://...) and RELAY_TOKEN (device token) — see relay/README.md" >&2
    exit 2
fi

if [ ! -f "$web_dist/index.html" ]; then
    echo "demo-live: note — web/dist/ missing; run 'just build-web' for the static case page" >&2
fi

sim_log=/tmp/dumbphone-demo.log
web_log=/tmp/dumbphone-web.log

setsid nohup env RELAY_URL="$RELAY_URL" RELAY_TOKEN="$RELAY_TOKEN" "$sim_bin" \
    --transport waha > "$sim_log" 2>&1 &
sim_pid=$!
echo "simulator started (pid $sim_pid), log: $sim_log"

web_pid=""
if [ -f "$web_dist/index.html" ]; then
    setsid nohup python3 -m http.server 8097 --directory "$web_dist" \
        > "$web_log" 2>&1 &
    web_pid=$!
    echo "static server started (pid $web_pid), log: $web_log"
fi

cat <<EOF
Live demo up.
  live frames (relay transport, frame server): http://127.0.0.1:8099/
  static case page (web/dist, fixture build):   http://127.0.0.1:8097/

Notes:
  - The demo case page lives in the dumbphone-demo worktree and streams
    frames from port 8099 with keys/touches forwarded — panel touch
    forwarding there is a known gap (#33; that tree is out of scope here).
  - Stop the demo: kill $sim_pid$(if [ -n "$web_pid" ]; then echo " $web_pid"; fi)
EOF
