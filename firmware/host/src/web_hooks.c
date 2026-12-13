/*
 * web_hooks.c — WebAssembly test hooks (web build only).
 *
 * Compiled ONLY by web/build.sh — never by the desktop or S3 builds. Exposes
 * tiny C entry points so the page's ?test=1 harness can drive and verify the
 * real UI from JavaScript: find a named bezel key's centre, hash the panel
 * framebuffer to prove frames change, count pumped frames, and inject a named
 * key through the HAL queue. No UI logic lives here — it calls into the same
 * bezel table and HAL the desktop build uses.
 */

#include <emscripten.h>
#include <SDL.h>
#include <string.h>

#include "bezel.h"
#include "dp_diag.h"
#include "dp_sim_clock.h"
#include "hal/hal_display.h"
#include "hal_sdl_host.h"   /* hal_input_inject_key() */
#include "host/include/transport_ops.h"
#include "model/chat_model.h"
#include "model/messages.h"
#include "model/store.h"
#include "model/sync.h"
#include "ui/ui_shell.h"

/* Centre of a named bezel key in logical window units (pre-scale).
 * Returns 0 on success, -1 if the id is unknown. */
EMSCRIPTEN_KEEPALIVE
int web_key_center(const char *id, int *cx, int *cy)
{
    for (size_t i = 0; i < bezel_button_count(); i++) {
        const bezel_button_t *b = bezel_button(i);
        if (strcmp(b->id, id) == 0) {
            *cx = b->x + b->w / 2;
            *cy = b->y + b->h / 2;
            return 0;
        }
    }
    return -1;
}

/* FNV-1a over a stride sample of the RGB565 panel (runtime size from
 * ui_geometry.c). Cheap, and any visible change in the UI moves the hash. */
EMSCRIPTEN_KEEPALIVE
unsigned int web_frame_hash(void)
{
    const uint16_t *fb = hal_display_framebuffer();
    if (!fb) {
        return 0;
    }
    hal_display_info_t info;
    hal_display_info(&info);
    unsigned int h = 2166136261u;
    for (int i = 0; i < info.width * info.height; i += 7) {
        h ^= fb[i];
        h *= 16777619u;
    }
    return h;
}

/* The composed window size in window pixels (the canvas's native size).
 * The page uses this to fit the canvas and map taps — it must not hardcode
 * a panel geometry (spec §15 / issue #1). */
EMSCRIPTEN_KEEPALIVE
int web_window_size(int *w, int *h)
{
    hal_display_window_size(w, h);
    return 0;
}

/* Framebook: main.c's rAF loop notes every pumped frame, so the harness can
 * prove the loop (and therefore hal_display_pump + ui_shell_run_iteration)
 * is actually running. */
static int g_frames = 0;

EMSCRIPTEN_KEEPALIVE
void web_note_frame(void)
{
    g_frames++;
}

EMSCRIPTEN_KEEPALIVE
int web_frame_count(void)
{
    return g_frames;
}

/* One pump iteration: drain SDL's DOM events, then run the SAME
 * ui_shell_run_iteration() the desktop UI thread runs. Returns non-zero
 * while the app should keep running.
 *
 * Driven by the page's OWN requestAnimationFrame loop (web/index.html)
 * via ccall. Emscripten 7's built-in rAF wrappers
 * (emscripten_request_animation_frame_loop / emscripten_set_main_loop)
 * registered their C callback from main() but never fired it in our
 * verification environment, while a plain page-side rAF + ccall runs at a
 * steady 60fps — same effect, more explicit. */
EMSCRIPTEN_KEEPALIVE
int web_frame_pump(void)
{
    /* The page's rAF loop runs the same per-frame clock the desktop UI
     * thread does: the UI thread is the pumping thread, so begin the frame
     * (closes the previous frame's peak/violation) before any work lands. */
    dp_sim_clock_set_ui_thread(true);
    dp_sim_clock_begin_frame();
    web_note_frame();
    tr_relay_pump(SDL_GetTicks());
    hal_display_pump();
    ui_shell_run_iteration();
    /* Report-only: the budget counter must exist in the WASM build too,
     * but nothing fails a frame here. */
    (void)dp_sim_clock_assert_frame_budget();
    dp_diag_sample();   /* developer telemetry snapshot for the HUD */
    dp_sim_clock_set_ui_thread(false);
    return !(ui_shell_quit_requested() || hal_display_quit_requested());
}

/* Developer telemetry HUD text (Phase 2, item 5): the same snapshot the
 * desktop bezel strip renders, handed to the page's panel as a plain string.
 * Sampling is web_frame_pump()'s job (once per frame); the page polls this
 * once per second — no socket, no polling protocol; the frame is in memory. */
EMSCRIPTEN_KEEPALIVE
int web_diag_text(char *buf, int cap)
{
    /* The browser panel's one-per-second read: dp_diag_take() closes the
     * window that just elapsed, publishes it, and starts a new one — so
     * an idle second reports 0, not the last burst. */
    dp_diag_take();
    dp_diag_format(buf, (size_t)(cap > 0 ? cap : 0));
    return 0;
}

/* Inject a full press (down+up) of a named bezel key through the SAME HAL
 * queue the DOM path feeds — isolates C-side input handling from DOM event
 * delivery. Returns 0 on success, -1 for an unknown name. */
EMSCRIPTEN_KEEPALIVE
int web_press_key(const char *name)
{
    static const struct {
        const char *n;
        hal_key_t k;
    } names[] = {
        { "up", HAL_KEY_UP },         { "down", HAL_KEY_DOWN },
        { "left", HAL_KEY_LEFT },     { "right", HAL_KEY_RIGHT },
        { "ok", HAL_KEY_OK },         { "call", HAL_KEY_CALL },
        { "end", HAL_KEY_END },
        { "shoulder-l", HAL_KEY_SHOULDER_L },
        { "shoulder-r", HAL_KEY_SHOULDER_R },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (strcmp(name, names[i].n) == 0) {
            hal_input_inject_key(names[i].k, true);
            hal_input_inject_key(names[i].k, false);
            return 0;
        }
    }
    return -1;
}

/* ---- Relay transport hooks (web build only) --------------------------- */

/* The relay transport (model/transport_relay.c): driven by the page's
 * rAF loop, exactly like the rest of the pump. The WebSocket itself lives in
 * the page (a static site cannot open one from C) — the page calls
 * web_relay_feed() on each server frame, web_relay_take_command() to pull
 * device->server frames, and web_relay_note_drop() when the socket closes.
 * These hooks are safe no-ops when the relay ops were never selected. */

EMSCRIPTEN_KEEPALIVE
void web_relay_feed(const char *frame, int len)
{
    if (frame) {
        tr_relay_feed(frame, (size_t)(len > 0 ? len : 0));
    }
}

EMSCRIPTEN_KEEPALIVE
const char *web_relay_auth_frame(char *out, int cap)
{
    return tr_relay_auth_frame(out, (size_t)(cap > 0 ? cap : 0));
}

EMSCRIPTEN_KEEPALIVE
const char *web_relay_take_command(char *out, int cap)
{
    return tr_relay_take_command(out, (size_t)(cap > 0 ? cap : 0));
}

EMSCRIPTEN_KEEPALIVE
void web_relay_note_drop(uint32_t now_ms)
{
    /* The reconnect deadline is compared against the pump's SDL_GetTicks()
     * clock (web_frame_pump -> tr_relay_pump). A page passing 0 asks for that
     * same clock here, so a drop noted from JS can never mix epochs with the
     * per-frame pump (Date.now() is not SDL's clock). */
    tr_relay_note_drop(now_ms ? now_ms : SDL_GetTicks());
}

/* The transport's own status line ("relay: live" / "relay: connecting" /
 * "relay: offline" / "relay: misconfigured" / "fixture"). The page renders
 * THIS rather than guessing from WebSocket events: the socket being open is
 * not the same thing as the protocol being live (auth + hello), and the
 * panel should say what the firmware thinks, not what the page hopes. */
EMSCRIPTEN_KEEPALIVE
const char *web_relay_status(void)
{
    return tr_status();
}

/* Rows currently in the live store — the honest chat count for the page's
 * status line. It counts what the panel would list (the store caps at
 * UI_CHAT_MAX), not what the backend offered. */
EMSCRIPTEN_KEEPALIVE
int web_chat_count(void)
{
    return model_chats_live_count();
}

/* ---- Relay transport switch (web build only) ---------------------------- */

/* Switch the device to the relay transport and start it. The page calls this
 * once it has a relay URL + device token (e.g. from its own ?relay=...
 * params) — after that the pump feeds tr_relay_pump() every frame and the
 * WebSocket lives in the page, feeding frames in via web_relay_feed() and
 * draining device->server frames via web_relay_take_command(). Returns 0.
 *
 * Calling it again restarts the relay ops; any fixture events left in the
 * fixture queue are dropped by tr_stop().
 *
 * The live store is wiped as part of the swap. main() starts the fixture on
 * the web build (main.c's __EMSCRIPTEN__ branch — the page supplies the
 * socket, so the C side has no relay to start), and fixture_start() replays
 * the invented chats THROUGH sync_apply, i.e. into the live store, before
 * the page exists. A transport swap alone leaves those rows in place, and
 * because the store is capped at UI_CHAT_MAX they keep the first slots and
 * the list stays fixture-first no matter how many real chats arrive. So:
 * stop the old transport, drop the invented rows, then come up on the relay
 * with journalling on (a live device's store is durable; the fixture turned
 * it off because its chats are invented). */
EMSCRIPTEN_KEEPALIVE
int web_relay_configure(const char *url, const char *token)
{
    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = url ? url : "";
    cfg.api_key = token ? token : "";
    cfg.poll_ms = 2000;
    tr_stop();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    store_set_journaling(true);
    tr_set_ops(&tr_relay_ops);
    tr_start(&cfg);
    return 0;
}
