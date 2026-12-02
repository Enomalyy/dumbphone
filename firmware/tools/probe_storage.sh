#!/usr/bin/env bash
# tools/probe_storage.sh — host vs WASM storage-parity check (leg 38).
#
# Compiles the SAME fixture (tools/probe_storage.c) three ways:
#   native  — plain cc, -DDP_HOST_BUILD=1
#   wasm    — Emscripten, the same flags web/build.sh uses for the browser
#             build (the exact flags, minus LVGL/SDL, which the probe never
#             touches)
# and diffs the printed output. A non-empty diff means the two builds agree
# on nothing; exit 1. Requires the emsdk env (EMSDK or ~/dev-deps/emsdk).
#
# Output lands in build-host/probe-storage-* (gitignored).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FW="$ROOT"
OUT="$FW/build-host/probe"

EMSDK="${EMSDK:-$HOME/dev-deps/emsdk}"
if [ ! -f "$EMSDK/emsdk_env.sh" ]; then
    echo "probe_storage.sh: emsdk not found at $EMSDK (set EMSDK)." >&2
    echo "probe_storage.sh: native build can still be run with --native-only." >&2
    if [ "${1:-}" != "--native-only" ]; then exit 1; fi
    EMSDK=
fi
LIFTW="$FW/vendor/lvgl"
CONF="$FW/host/lv_conf.h"

if [ -n "$EMSDK" ]; then
    # shellcheck disable=SC1091
    . "$EMSDK/emsdk_env.sh" >/dev/null
fi

mkdir -p "$OUT"
rm -rf /tmp/probe-storage-data

SRC="$FW/tools/probe_storage.c $FW/ui/ui_storage.c $FW/model/chat_model.c $FW/model/messages.c $FW/model/sync.c $FW/model/store.c $FW/host/src/hal_stubs.c $FW/host/src/storage_device.c $FW/host/src/dp_sim_clock.c $FW/tools/probe_storage_stubs.c"

# The generated dp_constraints.h the desktop build also makes (same numbers).
CONSTRAINTS_GEN="$OUT/generated"
mkdir -p "$CONSTRAINTS_GEN"
python3 "$FW/tools/gen_dp_constraints.py" \
    "$FW/../docs/constraints.json" "$CONSTRAINTS_GEN/dp_constraints.h"

# Native build — the desktop's exact storage path.
cc -O2 -s -std=gnu11 \
    -I"$FW" -I"$FW/host/include" -I"$LIFTW" -I"$CONSTRAINTS_GEN" \
    -DLV_CONF_PATH="\"$CONF\"" \
    -DDP_HOST_BUILD=1 \
    -ffunction-sections -fdata-sections \
    -Wl,--gc-sections \
    -o "$OUT/probe-storage-native" $SRC \
    && echo "native:   $OUT/probe-storage-native"

NATIVE_OUT="$OUT/probe-native.txt"
"$OUT/probe-storage-native" > "$NATIVE_OUT"

if [ -n "$EMSDK" ]; then
    emcc -O2 -sWASM=1 -sALLOW_MEMORY_GROWTH=1 \
        -sINVOKE_RUN=1 -sEXIT_RUNTIME=1 \
        -sEXPORTED_FUNCTIONS='["_main"]' \
        -I"$FW" -I"$FW/host/include" -I"$LIFTW" -I"$CONSTRAINTS_GEN" \
        -DLV_CONF_PATH="\"$CONF\"" \
        -DDP_HOST_BUILD=1 \
        -ffunction-sections -fdata-sections -Wl,--gc-sections \
        -sENVIRONMENT=node \
        -o "$OUT/probe-storage.js" $SRC \
        && echo "wasm:     $OUT/probe-storage.js"
    NODE="${EMSDK_NODE:-$(command -v node)}"
    "$NODE" "$OUT/probe-storage.js" > "$OUT/probe-wasm.txt"

    echo
    echo "--- native ---"
    cat "$NATIVE_OUT"
    echo "--- wasm ---"
    cat "$OUT/probe-wasm.txt"
    echo
    if diff -u "$NATIVE_OUT" "$OUT/probe-wasm.txt"; then
        echo "PARITY OK: native and MEMFS builds agree"
        exit 0
    else
        echo "PARITY FAIL: native and MEMFS builds differ (see above)" >&2
        exit 1
    fi
fi

# Native-only run: the numbers are still printed and checked in CI.
echo "--- native ---"
cat "$NATIVE_OUT"
