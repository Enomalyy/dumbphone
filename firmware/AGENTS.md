# firmware — two independent build paths

ESP-IDF image for the ESP32-S3 and the Tier-1 Linux desktop simulator (SDL2 + LVGL). Separate build dirs, one CLI: this folder's `justfile`. Never drive the build from an IDE. The UI lives in `ui/`; the design authority is `../ui-architecture.md` — **§10 is the add-a-page procedure; read it before building any page.**

## Build targets (run from this folder)
| Target | What it proves |
|---|---|
| `build-s3` | the device image: the full UI, model and HAL for esp32s3 (issue #17); does **not** flash anything |
| `run-qemu` | the image boots under xtensa QEMU, UART streamed |
| `flash-s3` | flashes a tethered board over USB (`ESPPORT` overrides the port) |
| `build-desktop` | simulator compiles; runs `vendor` + `check-colours` first |
| `run-desktop` | bezelled window + browser viewport on 127.0.0.1:8099 (`--no-server` off; `DUMBPHONE_SERVER_BIND=0.0.0.0` for the tablet) |
| `shot-desktop <screen>` | headless panel frame, clock frozen — golden-frame input; `--theme`/`--font`/`--menu-style` pin appearance deterministically |
| `shot-window <screen> [press]` | composed bezel+panel mock-up, optionally holding a key |
| `geom=WxH …` | any target at another panel geometry (spec §15); non-default writes `<name>-WxH.png` |
| `golden-check` / `golden-update` | compare committed frames to `scenes.txt` recipes / the only frame-rewrite path |
| `test-host` | display-free unit tests (`test/test_host.c`); the T9 tests read the sample blob built by `t9-sample` |
| `t9-sample` | build `build-host/t9_sample.base` from `fixtures/t9_sample_words.txt` (the T9 tests' dictionary) |
| `t9-dict` / `t9-dict-he` | build the real base dictionaries with `T9_FREQ=<en_50k.txt>` / `T9_FREQ_HE=<he_50k.txt>`; pinned inputs, artefacts never committed |
| `test-asan` | the same tests under ASan + UBSan; the runtime comes from the user prefix (`$DEPS_PREFIX/usr/lib64`, same prefix SDL/jpeg come from) or the system package — no root needed (see `justfile` and `harness-setup.md`) |
| `build-web` | the WebAssembly bundle in `../web/dist` (its own source list) |
| `check` | the gate: desktop build + colours + **asan + s3 + web** + goldens + tests (~2 min warm); `check-desktop-only` is the fast inner loop |
| `picker` | panel-geometry picker page on :8096 (see `../tools/AGENTS.md`) |
| `publish-web` | build + deploy the web demo (see `../tools/AGENTS.md`) |

**Gate caveat:** never run `check` or shots with a live `dumbphone-desktop` up — two instances share `data/` and port 8099.

## Source map
- `ui/` — the whole UI: one `menu_t` renderer, page modules, theme tokens, keymaps, page registry. Read `ui/AGENTS.md`.
- `model/` — data layer (chats, contacts, call log, settings, and the T9 engine `t9.c`/`t9_dict.c` + `tools/t9_dict_build.py`); pages are readers only. Read `model/AGENTS.md`.
- `host/` — SDL2 HAL backends, `bezel.c` (physical-key table), `frame_server.c` (browser viewport over HTTP/WebSocket), fixture loading, stubs.
- `hal/` — contract headers (display, input, audio, modem, storage, net, flash mapping via `hal_flash.h`, and `hal_mem.h`'s `DP_BIG_BSS` for big statics) plus the S3 backends in `hal/esp32s3/`: display (ST7796U over SPI), input, storage (NVS), flash (partition mmap for the T9 dictionary), and the `ui_port.h` port. Audio, modem and net are still header-only.
- `vendor/lvgl` — LVGL pinned v9.4.0; `just vendor` fetches it on a fresh clone.
- `main/` — ESP-IDF entry: bring up the backends, then one FreeRTOS task that owns LVGL (pinned to core 1).
- `test/` — host unit tests · `fixtures/` — sample chat JSON for fresh clones · `data/` — runtime user storage, wiped by the gate.
- `scenes.txt` + `golden.sh` — golden-frame recipes and comparison engine.

## Rules
- Colour: palette roles only — literals live in `ui/ui_theme.c` and `host/src/bezel.c`; `check-colours` (inside `build-desktop`) fails the build on any other literal.
- All shared metrics, fonts and sizes are tokens in `ui/ui_theme.h`; geometry derives from `ui/ui_geometry.c` (spec §15).
- A pixel-moving change names its frames in the commit; goldens stay AE=0 otherwise.
