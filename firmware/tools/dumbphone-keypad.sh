#!/usr/bin/env bash
# Standalone launcher for the Waveshare ESP32-S3 clickable GUI keypad.
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PY_SCRIPT="$SCRIPT_DIR/key_inject.py"

# Re-exec under dialout group if this desktop session predates usermod -aG dialout.
if ! id -Gn | tr ' ' '\n' | grep -qx dialout; then
    if grep -qE '^dialout:.*\beliyahu\b' /etc/group 2>/dev/null; then
        exec sg dialout -c "$(printf '%q ' "$0" "$@")"
    fi
fi

exec python3 "$PY_SCRIPT" "$@"
