# firmware — two independent build paths

ESP-IDF image for the ESP32-S3 and the Tier-1 Linux desktop simulator (SDL2 + LVGL). Separate build dirs, one CLI: this folder's `justfile`. Never drive the build from an IDE. The UI lives in `ui/`; the design authority is `../ui-architecture.md` — **§10 is the add-a-page procedure; read it before building any page.**

## Build targets (run from this folder)
| Target | What it proves |
|---|---|
| `build-s3` | the device image: the full UI, model and HAL for esp32s3 (issue #17); does **not** flash anything |
| `run-qemu` | the image boots under xtensa QEMU, UART streamed |
| `flash-s3` | full flash to tethered board over USB (`ESPPORT` overrides port; includes `t9_dict_en.base` + `t9_dict_he.base` if present) |
| `flash-t9` | flashes ONLY the English (`0x820000`) + Hebrew (`0x8B0000`) T9 base dictionaries (survive app-only reflashes) |
| `build-desktop` | simulator compiles; runs `vendor` + `check-colours` first |
| `run-desktop` | bezelled window + browser viewport on 127.0.0.1:8099 (`--no-server` off; `DUMBPHONE_SERVER_BIND=0.0.0.0` for the tablet) |
| `shot-desktop <screen>` | headless panel frame, clock frozen — golden-frame input; `--theme`/`--font`/`--menu-style` pin appearance deterministically |
| `shot-window <screen> [press]` | composed bezel+panel mock-up, optionally holding a key |
| `geom=WxH …` | any target at another panel geometry (spec §15); non-default writes `<name>-WxH.png` |
| `golden-check` / `golden-update` | compare committed frames to `scenes.txt` recipes / the only frame-rewrite path |
| `test-host` | display-free unit tests split by subsystem (`test/test_{host,ui,msg_store,relay,storage,ws,kernel}.c`); T9 tests read `t9-sample`; tail runs the 4-profile load harness (`test/test_load_harness.c`) |
| `test-hal-ws-esp32` | compiles and runs real `hal/esp32s3/hal_ws_esp32.c` on Linux via `test/esp32_ws_shim.h` under ASan+UBSan and TSan |
| `test-relay-loopback` | live C-client (`transport_relay.c` + `hal_ws_posix.c`) ↔ real Python `relay_server.py` loopback test |
| `test-tsan` | strict ThreadSanitizer stress run (`test_stress.c`, `append_fails == 0`, fails on any race in any file) |
| `test-qemu-selftest` | real Xtensa IDF self-test in QEMU (`CONFIG_DUMBPHONE_SELFTEST=y`: LittleFS, RAM-FatFs LFN/`EEXIST`/`ENOSPC`/B1, non-empty WAL recovery, stack HWM) |
| `load-harness` | the 4 profiles standalone (sustained · burst · 5,000-msg backfill · audio+burst); deterministic, offline, own scratch root `data-load-harness/` |
| `t9-sample` | build `build-host/t9_sample.base` from `fixtures/t9_sample_words.txt` (the T9 tests' dictionary) |
| `t9-dict` / `t9-dict-he` | build the real base dictionaries with `T9_FREQ=<en_50k.txt>` / `T9_FREQ_HE=<he_50k.txt>`; pinned inputs, artefacts never committed |
| `test-asan` | the same tests under ASan + UBSan; the runtime comes from the user prefix (`$DEPS_PREFIX/usr/lib64`, same prefix SDL/jpeg come from) or the system package — no root needed (see `justfile` and `harness-setup.md`) |
| `build-web` | the WebAssembly bundle in `../web/dist` (its own source list) |
| `check` | the gate: desktop build + colours + **asan + s3 + web** + goldens + tests + load harness (~2 min warm); `check-desktop-only` is the fast inner loop |
| `picker` | panel-geometry picker page on :8096 (see `../tools/AGENTS.md`) |
| `publish-web` | build + deploy the web demo (see `../tools/AGENTS.md`) |
| `hil-quick` / `hil-scroll` / `hil-soak` / `hil-monitor` | **optional on-device HIL harness** (`tools/hil_soak.py`): drives the plugged-in ESP32-S3 over USB, checks `dp-perf` latency, `dp-health` memory/stack leaks, and decodes crashes via `addr2line`. Full guide: `../docs/hil/README.md` |

**Gate caveat:** never run `check` or shots with a live `dumbphone-desktop` up — two instances share `data/` and port 8099.

## Flashing the Waveshare ESP32-S3 board (USB-Serial-JTAG)
1. **Find the port:** `ls /dev/ttyACM*` (usually `/dev/ttyACM0` or `/dev/ttyACM1` after replug).
2. **Release the port:** close any running `tools/key_inject.py` (or `Dumbphone Keypad` GUI) and serial monitor first — `esptool` needs an exclusive lock.
3. **Permissions:** user must be in `dialout` (if the shell predates `usermod -aG dialout`, wrap with `sg dialout -c "..."`).
4. **Flash commands (from `firmware/` after `. env.sh`):**
   - **Fast app-only reflash (~15 s, keeps flashed T9 dicts & NVS Wi-Fi creds intact):** `idf.py -p /dev/ttyACM0 app-flash`
   - **Full flash (app + bootloader + partition table + EN/HE T9 dicts):** `idf.py -p /dev/ttyACM0 flash`
   - **T9 dicts only (~6 s):** `just flash-t9`
5. **Driving keys without physical T9 hardware:** `hal_input_esp32.c` accepts USB-serial keys over `/dev/ttyACM*`; use `tools/key_inject.py` (clickable GUI, `--cli`, or scripted `--send "OK,DOWN,OK"` for agents).
6. **Automated on-device HIL testing (optional):** run `just hil-quick`, `just hil-scroll`, `just hil-soak 5`, or `just hil --build --flash --profile standard --json /tmp/hil.json` (uses isolated `build-hil/` so it never collides with `build/` or `sdkconfig`). See `../docs/hil/README.md` for all profiles, budgets, custom JSON scenarios, and live monitor mode.

## Source map
- `ui/` — the whole UI: one `menu_t` renderer, page modules, theme tokens, keymaps, page registry. Read `ui/AGENTS.md`.
- `model/` — data layer (chats, contacts, call log, settings, and the T9 engine `t9.c`/`t9_dict.c` + `tools/t9_dict_build.py`); pages are readers only. Read `model/AGENTS.md`.
- `host/` — SDL2 HAL backends, `bezel.c` (physical-key table), `frame_server.c` (browser viewport over HTTP/WebSocket), fixture loading, stubs.
- `hal/` — contract headers (display, input, audio, modem, storage, net, ws, flash mapping via `hal_flash.h`, `hal_posixio.c`, and `hal_mem.h`'s `DP_BIG_BSS`) plus the S3 backends in `hal/esp32s3/`: display (ST7796S over SPI), input (FT6336U + BOOT/PWR), storage (LittleFS `/flash` + SDMMC FatFs `/sdcard` + NVS system), flash (partition mmap for T9), `hal_ws_esp32.c`, `hal_net_esp32.c` (Wi-Fi STA, creds in gitignored `sdkconfig.local` or NVS), and `ui_port_esp32.c`. Audio and modem are still header-only.
- `vendor/lvgl` — LVGL pinned v9.4.0; `just vendor` fetches it on a fresh clone.
- `main/` — ESP-IDF entry: bring up the backends, then one FreeRTOS task that owns LVGL (pinned to core 1).
- `test/` — host unit tests · `fixtures/` — sample chat JSON for fresh clones · `data/` — runtime user storage, wiped by the gate.
- `scenes.txt` + `golden.sh` — golden-frame recipes and comparison engine.

## Rules
- Colour: palette roles only — literals live in `ui/ui_theme.c` and `host/src/bezel.c`; `check-colours` (inside `build-desktop`) fails the build on any other literal.
- All shared metrics, fonts and sizes are tokens in `ui/ui_theme.h`; geometry derives from `ui/ui_geometry.c` (spec §15).
- A pixel-moving change names its frames in the commit; goldens stay AE=0 otherwise.
