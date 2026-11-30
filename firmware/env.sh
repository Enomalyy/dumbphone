# firmware/env.sh — firmware build environment.
# Source this before any idf.py work (the justfile does it per-recipe).
# Keeps ESP-IDF + its qemu isolated from the global login profile, so bare
# `python3` elsewhere stays the system interpreter.

# Both locations can be overridden from the environment; the defaults are the
# standard ESP-IDF v5.5 install paths.
export IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
export IDF_PYTHON_ENV_PATH="${IDF_PYTHON_ENV_PATH:-$HOME/.espressif/python_env/idf5.5_py3.12_env}"
. "$IDF_PATH/export.sh" >/dev/null 2>&1

# Espressif's qemu-xtensa (idf.py qemu) is an *optional* tool; export.sh does not put
# its bin/ on PATH, but idf.py requires qemu-system-xtensa to be findable.
# Several qemu-xtensa builds can sit side by side; the newest one must win (9.2.2 builds
# before espressif/qemu 013462106a mis-handle the PSRAM address wrap on an OTA table and
# SEGV the host process — decisions.md §26). Pick the highest version, not glob order.
_q_newest=$(
    for _q in "$HOME"/.espressif/tools/qemu-xtensa/*/qemu/bin; do
        [ -x "$_q/qemu-system-xtensa" ] && printf '%s\n' "$_q"
    done | sort -V | tail -1
)
if [ -n "${_q_newest:-}" ]; then
    case ":${PATH}:" in
        *":$_q_newest:"*) ;;
        *) PATH="$_q_newest:$PATH" ;;
    esac
fi
unset _q _q_newest

# qemu-xtensa links against libslirp.so.0; this distro ships it only as a package we
# can't install without root, so a local copy is used instead.
if [ -d "$HOME/.local/lib/dumbphone-qemu" ]; then
    case ":${LD_LIBRARY_PATH:-}:" in
        *":$HOME/.local/lib/dumbphone-qemu:"*) ;;
        *) export LD_LIBRARY_PATH="$HOME/.local/lib/dumbphone-qemu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" ;;
    esac
fi
