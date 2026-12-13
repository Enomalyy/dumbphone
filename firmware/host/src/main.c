/*
 * main.c — Tier-1 (Linux desktop) entry point for the dumb-phone shell.
 *
 * Mirrors the on-device split:
 *   - main thread  = "Core 0": SDL video + the single SDL event pump, which
 *                    translates input into HAL events and pushes them onto
 *                    the HAL queue. It never touches LVGL.
 *   - UI thread    = "Core 1": owns LVGL exclusively and drains the queue.
 *
 * Desktop keys:  H = home, B/Backspace = back, M = menu, P/Esc = power (quit),
 *                +/- or mouse wheel = volume, left click = touch or key cap,
 *                right click = back. The bezel keys in the window fire the
 *                same named events as those keys.
 *
 * Browser viewport: a small HTTP/WebSocket server serves the composed window
 * as JPEG frames and accepts taps/named keys back (see frame_server.c).
 * Default bind is 127.0.0.1 (override: DUMBPHONE_SERVER_BIND or
 * --server-bind); --no-server disables it.
 *
 * Harness mode (no window, deterministic frame dumps; the clock is frozen
 * at 20:36 so a frame is reproducible regardless of when it was taken):
 *   dumbphone-desktop --shot out.ppm        panel only (device pixels)
 *   dumbphone-desktop --shot-win out.ppm    composed mock-up (bezel + panel)
 *   options: --screen <name>     one of the page registry's names (ui_pages.h):
 *            home chat menu display font shortcuts shortcutpick
 *            callhist contacts stub lock
 *            --press <button-id>
 *            --cycle left|right N  --key <name> [N]  --activate N
 *            --swipe up|down|left|right [dist] [y0]  --tap x y  --hold <ms>
 *            --menu-style carousel|grid  --scale N  --frames N
 *
 * Panel geometry (spec §15 / issue #1): the panel size is a RUNTIME value,
 * one source of truth in ui/ui_geometry.c. Pick it with:
 *   dumbphone-desktop --geom WxH            e.g. --geom 480x800, --geom 240x320
 * Presets: 320x480 (default), 240x320, 240x400, 320x240, 480x800, 480x640,
 * 1280x720 — plus any free-form WxH. Everything (LVGL buffers, bars, rows,
 * bezel, viewport, shots) derives from it; the default is pixel-identical to
 * the pre-geometry build.
 */

#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>


#include "bezel.h"
#ifndef __EMSCRIPTEN__
#include "frame_server.h"
#endif
#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "hal/hal_storage.h"
#include "model/chat_dir.h"
#include "model/chat_groups.h"
#include "model/clock.h"
#include "model/dp_mem_budget.h"
#include "model/chat_model.h"
#include "model/msg_store.h"
#include "model/settings.h"
#include "model/store.h"
#include "model/t9_dict.h"
#include "model/transport.h"
#include "ui/ui_field.h"
#include "ui/ui_typing.h"
#include "ui/ui_geometry.h"
#include "ui/ui_pages.h"
#include "ui/ui_settings.h"
#include "ui/ui_wallpaper.h"
#include "ui/ui_shell.h"
#include "ui/ui_theme.h"

#include "hal_sdl_host.h"
#include "dp_diag.h"
#include "dp_sim_clock.h"
#include "host/include/transport_ops.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

/* ---- Steady-state frame-alloc monitor (Phase 1 gate, item 3) -------
 *
 * Any ui_shell_run_iteration() tick that does not build a first-visit lazy
 * page is a steady-state tick and must allocate zero on the app side
 * (dp_mem_frame_allocs_app() flat across the tick). Allocation inside the
 * bracketed render window (the display refresh in ui_shell.c, wrapped in
 * dp_mem_enter_render/exit_render) is LVGL's own draw allocation —
 * measured, reported, and judged against the per-scene ceiling; it is NOT
 * exempt from measurement.
 * A lazy build is visible as a rise in ui_shell_built_page_count() across
 * the tick; only that tick is excluded — the tick after a build is measured,
 * never grace-exempted. Everything else allocating on the app side is a
 * steady-state leak and fails the gate.
 *
 * The monitor is armed by the shot path right before the first injected
 * key (after the one-time boot settle), so it observes every tick of the
 * scene: screen pushes, cycle/key/swipe/tap injection ticks and idle ticks
 * alike. Boot ticks (the one-time render of the boot pages) are excluded by
 * the arm point, which is the one-time-init boundary rather than a per-scene
 * judgment. The ordinary
 * frame loop arms it report-only at boot for shutdown telemetry.
 *
 * The lazy-build tick itself is excluded (that is the page's own init);
 * the tick immediately after a lazy build is measured, never grace-exempted.
 * Everything else allocating on the app side is a steady-state leak and
 * fails the gate.
 */
static bool steady_armed;
static uint64_t g_sim_clock_over_budget_frames = 0;
/* The --screen name of this render (set in main, read by the self-test seam). */
static const char *g_shot_screen;
static uint32_t g_steady_allocs;        /* allocs in steady ticks */
static uint32_t g_steady_alloc_ticks;   /* steady ticks that allocated */
static uint32_t g_steady_ticks;         /* steady ticks seen */
static uint32_t g_first_visit_ticks;    /* ticks that built a lazy page */
static uint32_t g_steady_app_allocs;    /* app allocs in steady ticks */
static uint32_t g_steady_render_allocs; /* LVGL draw allocs in steady ticks */
static void steady_arm(void)
{
    steady_armed = true;
    g_steady_allocs = 0;
    g_steady_alloc_ticks = 0;
    g_steady_ticks = 0;
    g_first_visit_ticks = 0;
    g_steady_app_allocs = 0;
    g_steady_render_allocs = 0;
    /* DP_APP_ALLOC_TRACE=1: name every steady-state app-side allocation. */
    dp_mem_app_trace_arm(1);
}

/* One frame tick of the monitor (called from the UI thread only). */
extern uint32_t dp_mem_trace_tick;
static void steady_monitor_tick(void)
{
    /* Always run the frame tick — the monitor only observes it when armed. */
    bool armed = steady_armed;
    uint32_t before = 0;
    uint32_t before_app = 0;
    uint32_t before_render = 0;
    int pages_before = 0;
    if (armed) {
        before = dp_mem_frame_allocs();
        before_app = dp_mem_frame_allocs_app();
        before_render = dp_mem_frame_allocs_render();
        pages_before = ui_shell_built_page_count();
    }
    dp_mem_trace_tick = (uint32_t)g_steady_ticks;
    ui_shell_run_iteration();
    if (!armed) {
        return;
    }
    uint32_t delta = dp_mem_frame_allocs() - before;
    uint32_t delta_app = dp_mem_frame_allocs_app() - before_app;
    uint32_t delta_render = dp_mem_frame_allocs_render() - before_render;
    int pages_after = ui_shell_built_page_count();
    if (pages_after > pages_before) {
        /* The tick that builds a first-visit lazy page is one-time init,
         * not steady state and is excluded. Nothing else is: the tick
         * immediately after a build is measured, not grace-exempted. */
        g_first_visit_ticks++;
        g_steady_ticks++;
        return;
    }
    if (delta_app && getenv("DP_TICK_TRACE")) {
        fprintf(stderr, "[tick] n=%u app=%u render=%u pages=%d->%d\n",
                (unsigned)g_steady_ticks, delta_app, delta_render,
                pages_before, pages_after);
    }
    g_steady_allocs += delta;
    g_steady_app_allocs += delta_app;
    g_steady_render_allocs += delta_render;
    if (delta > 0) {
        g_steady_alloc_ticks++;
    }
    g_steady_ticks++;
}

static void steady_report(void)
{
    /* Gate self-test seam (leg 31): DP_TEST_SUPPRESS_MARKER=<screen name>
     * suppresses the marker line for that scene so the mandatory-marker
     * check in golden.sh can be proven to fire. Never set in a normal run. */
    const char *sup = getenv("DP_TEST_SUPPRESS_MARKER");
    if (sup && g_shot_screen && strcmp(sup, g_shot_screen) == 0) {
        fprintf(stderr, "alloc report suppressed by DP_TEST_SUPPRESS_MARKER\n");
        return;
    }
    /* stderr: golden.sh captures it per scene and gates on it. The marker
     * line is mandatory — its absence is a gate failure, not a pass. */
    fprintf(stderr, "[frame-allocs] steady-state allocs=%u (steady ticks=%u, "
            "alloc ticks=%u, first-visit lazy ticks=%u) app_allocs=%u render_allocs=%u\n",
            (unsigned)g_steady_allocs, (unsigned)g_steady_ticks,
            (unsigned)g_steady_alloc_ticks, (unsigned)g_first_visit_ticks,
            (unsigned)g_steady_app_allocs,
            (unsigned)g_steady_render_allocs);
    /* sim-clock telemetry: report-only, visible to golden.sh. A frame
     * over the UI budget increments the counter; nothing is failed here. */
    fprintf(stderr, "[sim-clock] peak_ui_stall_us=%llu budget_us=%llu violations=%llu over_budget_frames=%llu frame_count=%llu\n",
            (unsigned long long)dp_sim_clock_peak_ui_stall_us(),
            (unsigned long long)DP_SIM_CLOCK_UI_BUDGET_US,
            (unsigned long long)dp_sim_clock_ui_stall_violations(),
            (unsigned long long)g_sim_clock_over_budget_frames,
            (unsigned long long)dp_sim_clock_frame_count());
}

static void sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void *ui_thread(void *arg)
{
    (void)arg;
    printf("[ui] thread up, initializing shell\n");
    if (ui_shell_init() != 0) {
        fprintf(stderr, "[ui] ui_shell_init failed\n");
        return NULL;
    }
    printf("[ui] shell ready\n");
    fflush(stdout);

    dp_sim_clock_set_ui_thread(true);
    while (!ui_shell_quit_requested()) {
        dp_sim_clock_begin_frame();   /* previous frame settles here */
        steady_monitor_tick();   /* drain HAL input queue + lv_timer_handler */
        dp_diag_sample();   /* developer telemetry snapshot for the HUD */
        /* Report-only: the clock counts, it never fails the run. The
         * counter is visible in the [sim-clock] line at the end. */
        if (dp_sim_clock_assert_frame_budget() != 0) {
            g_sim_clock_over_budget_frames++;
        }
        sleep_ms(5);
    }
    dp_sim_clock_set_ui_thread(false);
    return NULL;
}

/* Write the pure panel framebuffer (RGB565) as a binary PPM (RGB888). */
static int write_ppm(const char *path)
{
    const uint16_t *fb = hal_display_framebuffer();
    if (!fb) {
        return -1;
    }
    hal_display_info_t info;
    hal_display_info(&info);
    FILE *f = fopen(path, "wb");
    if (!f) {
        return -1;
    }
    fprintf(f, "P6\n%d %d\n255\n", info.width, info.height);
    for (int i = 0; i < info.width * info.height; i++) {
        uint16_t p = fb[i];
        unsigned char rgb[3] = {
            (unsigned char)(((p >> 11) & 0x1F) * 255 / 31),
            (unsigned char)(((p >> 5) & 0x3F) * 255 / 63),
            (unsigned char)((p & 0x1F) * 255 / 31),
        };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    return 0;
}

/* Synthesize a click on a physical key, at its centre in window pixels.
 * Goes through the real path: SDL event -> hit test -> HAL key -> UI. */
static bool press_key_by_id(const char *id)
{
    for (size_t i = 0; i < bezel_button_count(); i++) {
        const bezel_button_t *b = bezel_button(i);
        if (strcmp(b->id, id) != 0) {
            continue;
        }
        SDL_Event ev;
        memset(&ev, 0, sizeof ev);
        ev.type = SDL_MOUSEBUTTONDOWN;
        ev.button.button = SDL_BUTTON_LEFT;
        ev.button.x = (int)lroundf(((float)b->x + b->w / 2.0f) * bezel_scale());
        ev.button.y = (int)lroundf(((float)b->y + b->h / 2.0f) * bezel_scale());
        SDL_PushEvent(&ev);
        return true;
    }
    return false;
}

/* Map a named HAL key (the bezel's button-id vocabulary) to its hal_key_t.
 * Returns 0 on success. */
static int key_from_name(const char *name, hal_key_t *out)
{
    static const struct {
        const char *n;
        hal_key_t k;
    } names[] = {
        { "up", HAL_KEY_UP },         { "down", HAL_KEY_DOWN },
        { "left", HAL_KEY_LEFT },     { "right", HAL_KEY_RIGHT },
        { "ok", HAL_KEY_OK },         { "call", HAL_KEY_CALL },
        { "end", HAL_KEY_END },       { "shoulder-l", HAL_KEY_SHOULDER_L },
        { "shoulder-r", HAL_KEY_SHOULDER_R },
        { "digit-0", HAL_KEY_DIGIT_0 }, { "digit-1", HAL_KEY_DIGIT_1 },
        { "digit-2", HAL_KEY_DIGIT_2 }, { "digit-3", HAL_KEY_DIGIT_3 },
        { "digit-4", HAL_KEY_DIGIT_4 }, { "digit-5", HAL_KEY_DIGIT_5 },
        { "digit-6", HAL_KEY_DIGIT_6 }, { "digit-7", HAL_KEY_DIGIT_7 },
        { "digit-8", HAL_KEY_DIGIT_8 }, { "digit-9", HAL_KEY_DIGIT_9 },
        { "star", HAL_KEY_STAR },     { "hash", HAL_KEY_HASH },
        /* BACK is the field's backspace when a page owns a text field
         * (#34 P1b) and the page-pop key everywhere else. */
        { "back", HAL_KEY_BACK },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (strcmp(name, names[i].n) == 0) {
            *out = names[i].k;
            return 0;
        }
    }
    return -1;
}

static void settle(int frames)
{
    for (int i = 0; i < frames; i++) {
        hal_display_pump();
        sleep_ms(10);
    }
}

/* Named keys to inject in shot mode: repeated --key builds a small sequence
 * so one run can land on states two keys produce (e.g. SHOULDER-L opens the
 * options sidebar, then OK executes its selected option). */
typedef struct {
    const char *name;
    int         n;   /* full presses of this key */
} key_seq_t;

/* Named-key steps per scene. 8 covered every list-page scene (open a page,
 * move, activate twice); a typed sentence in the T9 field (#34 P1b) needs
 * more, so the cap is 16 and an overflow is now an ERROR, never a silent
 * drop — a scene that lands one key short is a lie in the golden frame.
 * The #48 growth scenes need a longer typed message, hence 64: four times
 * the old cap, still a hard error rather than a silent drop. */
#define KEY_SEQ_MAX 160
static key_seq_t g_key_seq[KEY_SEQ_MAX];
static int       g_key_seq_n = 0;

/* Swipes to inject in shot mode: repeated --swipe builds a sequence so one
 * run can land on states drags produce (a scrolled list, a cycled category).
 * Each swipe goes through the real HAL touch path (DOWN, MOVE*, UP). */
typedef struct {
    const char *dir;    /* "up" | "down" | "left" | "right" */
    int         dist;   /* drag distance in panel px (default 120) */
    int         y0;     /* start row, or -1 for the scene area's default */
} swipe_seq_t;

static swipe_seq_t g_swipe_seq[4];
static int         g_swipe_seq_n = 0;

/* Taps to inject in shot mode: repeated --tap x y builds a sequence of
 * point touches (DOWN, brief hold, UP at the same panel pixel). */
typedef struct {
    int x, y;   /* panel pixels */
} tap_seq_t;

static tap_seq_t g_tap_seq[4];
static int       g_tap_seq_n = 0;

/* One deterministic swipe through the HAL touch path: DOWN, N slow MOVE
 * steps, UP. Steps are spaced far enough apart that LVGL's scroll-throw
 * velocity history decays to zero before release (no fling), so the frame
 * is reproducible. The drag ends inside the row area of every screen. */
static void inject_swipe(const char *dir, int dist, int y_start)
{
    int x0 = 160, y0 = 350, x1 = 160, y1 = 150;
    /* A caller may pin the drag's start row: the quick-actions sheet (#24)
     * only opens from a downward drag that begins at the top edge, so its
     * scene passes y_start=4. */
    if (y_start >= 0) {
        y0 = y_start;
    }
    if (!strcmp(dir, "up")) {
        y1 = y0 - dist;
    } else if (!strcmp(dir, "down")) {
        y0 = y_start >= 0 ? y_start : 150;
        y1 = y0 + dist;
    } else if (!strcmp(dir, "left")) {
        x0 = 250;
        x1 = x0 - dist;
        y0 = y1 = 250;
    } else {   /* right */
        x0 = 70;
        x1 = x0 + dist;
        y0 = y1 = 250;
    }

    hal_input_inject_touch((uint16_t)x0, (uint16_t)y0, true);
    settle(15);
    const int steps = 8;
    for (int i = 1; i <= steps; i++) {
        int x = x0 + (x1 - x0) * i / steps;
        int y = y0 + (y1 - y0) * i / steps;
        hal_input_inject_touch((uint16_t)x, (uint16_t)y, true);
        settle(15);
    }
    hal_input_inject_touch((uint16_t)x1, (uint16_t)y1, false);
    settle(30);
}

/* One deterministic tap through the HAL touch path: DOWN, a short hold,
 * UP at the same panel pixel. No movement, so LVGL's press_moved stays
 * clear and the row under the point is selected/executed on release. */
static void inject_tap(int x, int y)
{
    hal_input_inject_touch((uint16_t)x, (uint16_t)y, true);
    settle(8);
    hal_input_inject_touch((uint16_t)x, (uint16_t)y, false);
    settle(20);
}

static uint64_t parse_size(const char *s)
{
    /* Accepts plain bytes or a K/M/G suffix, e.g. 512K, 16M, 32G. */
    char *end = NULL;
    double v = strtod(s, &end);
    uint64_t mult = 1;
    if (end && *end) {
        if (*end == 'K' || *end == 'k') mult = 1024ULL;
        else if (*end == 'M' || *end == 'm') mult = 1024ULL * 1024;
        else if (*end == 'G' || *end == 'g') mult = 1024ULL * 1024 * 1024;
    }
    return (uint64_t)(v * (double)mult);
}

/* --groups <file>: install a chat-group store (the exact format
 * model_groups_save() writes) into the user partition before the model loads
 * it, so the run starts from the file THROUGH the real persistence path. The
 * golden scenes pin the strip's groups with it the way --data pins the chats;
 * the device itself gets its groups from that same store. */
static void install_groups_store(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[main] --groups: cannot read %s\n", path);
        return;
    }
    static char buf[4096];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    if (n == 0 || n >= sizeof buf) {
        fprintf(stderr, "[main] --groups: %s is empty or too big\n", path);
        return;
    }
    if (hal_storage_write_file(HAL_STORAGE_USER, MODEL_GROUPS_STORE_FILE, buf, n) != 0) {
        fprintf(stderr, "[main] --groups: cannot install %s\n", path);
    }
}

int main(int argc, char **argv)
{
    /* Line-buffer stdout so diagnostic lines appear in real time even when
     * piped (block buffering would hold them until exit). */
    setvbuf(stdout, NULL, _IOLBF, 0);

    const char *shot_path = NULL;
    const char *shot_win_path = NULL;
    const char *screen = NULL;
    const char *press = NULL;
    const char *cycle_dir = NULL;   /* "left" | "right"           */
    int cycle_n = 0;                /* how many presses to inject  */
    const char *key_name = NULL;     /* a named HAL key (bezel ids) */
    int activate_n = 0;             /* full CENTER presses to inject */
    int per_key_settle = 12;        /* frames after each injected key  */
    const char *swipe_dir = NULL;    /* "up" | "down" | "left" | "right" */
    int tap_x = 0, tap_y = 0;        /* a point touch (panel px)          */
    int hold_ms = 0;                /* how long --key presses stay down */
    const char *menu_style = NULL;   /* "carousel" | "grid"         */
    const char *theme_name = NULL;    /* dark|light|amber|slate|mono  */
    const char *wallpaper_name = NULL;    /* none|arabian-nights|city|ember|cinders|servershed|battlestation (#54) */
    const char *wallpaper_seed = NULL;    /* golden pin: numeric seed       */
    const char *font_prefs = NULL;    /* "role:face[:px][,role:face[:px]]" */
    const char *flavour_text = NULL;   /* the HOME key-affordance line      */
    const char *groups_path = NULL;    /* a chat-group store to install (4a) */
    const char *data_path = NULL;
    uint64_t flash_size = 0;
    uint64_t sd_size = 0;
    int sd_present = 1;
    uint32_t sd_latency_ms = 2;
    const char *storage_dir = NULL;     /* explicit chat source file   */
    bool force_caret_off = false;
    const char *transport_name = "fixture";  /* "fixture" | "relay" | "none" | "waha" (deprecated alias) */
    const char *relay_url = NULL;   /* --url: the relay's ws:// URL (fallback: RELAY_URL) */
    const char *relay_token = NULL; /* --token: the device token (fallback: RELAY_TOKEN) */
    const char *send_test_chat = NULL;  /* --send-test <chat_id> <text> */
    const char *send_test_text = NULL;
    const char *geom = NULL;          /* "WxH" panel geometry          */
    /* Loopback by default: the viewport is a dev tool and should not be
     * reachable from other machines unless asked. To drive it from a phone
     * on your LAN/tailnet, set DUMBPHONE_SERVER_BIND or pass --server-bind
     * (an address on this machine, or 0.0.0.0 for all interfaces). */
    const char *bind_ip = getenv("DUMBPHONE_SERVER_BIND");
    if (!bind_ip || !bind_ip[0]) {
        bind_ip = "127.0.0.1";
    }
    float scale = 0.0f;          /* 0 = auto-fit */
    int frames = 40;
    int server_port = 8099;
    int server_fps = 18;
    bool server_enabled = true;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--shot") && i + 1 < argc) {
            shot_path = argv[++i];
        } else if (!strcmp(argv[i], "--shot-win") && i + 1 < argc) {
            shot_win_path = argv[++i];
        } else if (!strcmp(argv[i], "--screen") && i + 1 < argc) {
            screen = argv[++i];
        } else if (!strcmp(argv[i], "--press") && i + 1 < argc) {
            press = argv[++i];
        } else if (!strcmp(argv[i], "--cycle") && i + 2 < argc) {
            cycle_dir = argv[++i];
            cycle_n = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--key") && i + 1 < argc) {
            key_name = argv[++i];
            int n = 1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                n = atoi(argv[++i]);
            }
            if (g_key_seq_n >= KEY_SEQ_MAX) {
                fprintf(stderr, "[main] too many --key steps (max %d)\n",
                        KEY_SEQ_MAX);
                return 2;
            }
            g_key_seq[g_key_seq_n].name = key_name;
            g_key_seq[g_key_seq_n].n = n;
            g_key_seq_n++;
        } else if (!strcmp(argv[i], "--activate") && i + 1 < argc) {
            activate_n = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--settle") && i + 1 < argc) {
            /* Frames to pump after each injected key/cycle. The default
             * (12) predates animation: scenes that must land past a
             * moving-carousel slide pass --settle 30, and the mid-slide
             * scene passes --settle 8 to freeze inside the settle window. */
            per_key_settle = atoi(argv[++i]);
            if (per_key_settle < 1) {
                per_key_settle = 1;
            }
        } else if (!strcmp(argv[i], "--swipe") && i + 1 < argc) {
            swipe_dir = argv[++i];
            int dist = 120;
            int y_start = -1;
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                dist = atoi(argv[++i]);
            }
            /* Optional third argument: the drag's start row (panel px). */
            if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') {
                y_start = atoi(argv[++i]);
            }
            if (g_swipe_seq_n < (int)(sizeof g_swipe_seq / sizeof g_swipe_seq[0])) {
                g_swipe_seq[g_swipe_seq_n].dir = swipe_dir;
                g_swipe_seq[g_swipe_seq_n].dist = dist;
                g_swipe_seq[g_swipe_seq_n].y0 = y_start;
                g_swipe_seq_n++;
            }
        } else if (!strcmp(argv[i], "--tap") && i + 2 < argc) {
            tap_x = atoi(argv[++i]);
            tap_y = atoi(argv[++i]);
            if (g_tap_seq_n < (int)(sizeof g_tap_seq / sizeof g_tap_seq[0])) {
                g_tap_seq[g_tap_seq_n].x = tap_x;
                g_tap_seq[g_tap_seq_n].y = tap_y;
                g_tap_seq_n++;
            }
        } else if (!strcmp(argv[i], "--hold") && i + 1 < argc) {
            hold_ms = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--menu-style") && i + 1 < argc) {
            menu_style = argv[++i];
        } else if (!strcmp(argv[i], "--theme") && i + 1 < argc) {
            theme_name = argv[++i];
        } else if (!strcmp(argv[i], "--wallpaper") && i + 1 < argc) {
            wallpaper_name = argv[++i];
        } else if (!strcmp(argv[i], "--wallpaper-seed") && i + 1 < argc) {
            wallpaper_seed = argv[++i];
        } else if (!strcmp(argv[i], "--font") && i + 1 < argc) {
            font_prefs = argv[++i];
        } else if (!strcmp(argv[i], "--flavour") && i + 1 < argc) {
            flavour_text = argv[++i];
        } else if (!strcmp(argv[i], "--groups") && i + 1 < argc) {
            groups_path = argv[++i];
        } else if (!strcmp(argv[i], "--data") && i + 1 < argc) {
            data_path = argv[++i];
        } else if (!strcmp(argv[i], "--flash-size") && i + 1 < argc) {
            flash_size = parse_size(argv[++i]);
        } else if (!strcmp(argv[i], "--sd-size") && i + 1 < argc) {
            sd_size = parse_size(argv[++i]);
        } else if (!strcmp(argv[i], "--sd-present") && i + 1 < argc) {
            sd_present = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--sd-latency-ms") && i + 1 < argc) {
            sd_latency_ms = (uint32_t)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--storage-dir") && i + 1 < argc) {
            storage_dir = argv[++i];
        } else if (!strcmp(argv[i], "--transport") && i + 1 < argc) {
            transport_name = argv[++i];
        } else if (!strcmp(argv[i], "--url") && i + 1 < argc) {
            relay_url = argv[++i];
        } else if (!strcmp(argv[i], "--token") && i + 1 < argc) {
            relay_token = argv[++i];
        } else if (!strcmp(argv[i], "--send-test") && i + 2 < argc) {
            send_test_chat = argv[++i];
            send_test_text = argv[++i];   /* one word (no spaces) */
        } else if ((!strcmp(argv[i], "--geom") || !strcmp(argv[i], "--geometry"))
                   && i + 1 < argc) {
            geom = argv[++i];
        } else if (!strcmp(argv[i], "--scale") && i + 1 < argc) {
            scale = (float)atof(argv[++i]);
        } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            frames = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--caret-off")) {
            /* #53: force the caret hidden (deterministic goldens) */
            force_caret_off = true;
        } else if (!strcmp(argv[i], "--no-server")) {
            server_enabled = false;
        } else if (!strcmp(argv[i], "--server-bind") && i + 1 < argc) {
            bind_ip = argv[++i];
        } else if (!strcmp(argv[i], "--server-port") && i + 1 < argc) {
            server_port = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--server-fps") && i + 1 < argc) {
            server_fps = atoi(argv[++i]);
        } else {
            fprintf(stderr,
                    "usage: %s [--shot out.ppm] [--shot-win out.ppm] "
                    "[--screen <page name from the page registry>] "
                    "[--press <button-id>] [--cycle left|right N] "
                    "[--key <name> [N] ...] [--activate N] "
                    "[--swipe up|down|left|right [dist] [y0] ...] [--tap x y ...] "
                    "[--hold <ms>] [--settle N] "
                    "[--menu-style carousel|grid] [--wallpaper none|arabian-nights|city|ember|cinders|servershed|battlestation] "
            "[--wallpaper-seed N] [--flavour <text>] "
                    "[--groups <chat_groups file>] "
                    "[--data <chats.json>] [--transport fixture|relay|none|waha] "
                    "[--url ws://host:port/path] [--token <device-token>] "
                    "[--send-test <chat_id> <text>] "
                    "[--geom WxH] [--scale N] [--frames N] "
                    "[--no-server] [--server-bind IP] [--server-port N] "
                    "[--server-fps N]\n", argv[0]);
            return 2;
        }
    }

    printf("[main] dumbphone desktop simulator (Tier 1, LVGL + SDL2)\n");

    /* Panel geometry — the single runtime source of truth. Must be set
     * before hal_display_init() (buffers, bezel and window size from it). */
    if (geom) {
        int gw = 0, gh = 0;
        if (sscanf(geom, "%dx%d", &gw, &gh) != 2 || gw <= 0 || gh <= 0) {
            fprintf(stderr, "[main] bad --geom '%s' (want WxH, e.g. 480x800)\n",
                    geom);
            return 2;
        }
        ui_geometry_set(gw, gh);
    }
    printf("[main] panel geometry: %dx%d\n", ui_geom_w(), ui_geom_h());

    if ((shot_path || shot_win_path) && !getenv("SDL_VIDEODRIVER")) {
        /* Headless: software surfaces still work, no window appears. */
        setenv("SDL_VIDEODRIVER", "dummy", 1);
    }

#ifdef __EMSCRIPTEN__
    /* The web page scales the canvas with CSS; keep the logical window at
     * its native size so input mapping and the page's fit math are
     * deterministic (408x789 at scale 1.0). */
    scale = 1.0f;
#endif
    hal_display_set_scale(scale);

    /* Developer telemetry HUD: on in the live simulator, off in shot mode
     * (the goldens render the panel + bezel exactly as they always have —
     * the strip is never part of a golden frame). */
    bezel_set_hud(!(shot_path || shot_win_path));
    if (shot_path || shot_win_path) {
        dp_diag_set_scene(screen);
    }

    if (hal_display_init() != 0) {
        fprintf(stderr, "[main] hal_display_init failed\n");
        return 1;
    }
    if (hal_input_init() != 0) {
        fprintf(stderr, "[main] hal_input_init failed\n");
        return 1;
    }

    extern int hal_storage_init(void);
#ifndef __EMSCRIPTEN__
    extern void storage_device_set_config(uint64_t, uint64_t, int, uint32_t, const char *);
    storage_device_set_config(flash_size, sd_size, sd_present, sd_latency_ms, storage_dir);
#endif
    hal_storage_init();

    /* Restore user settings from storage (spec §16.4): factory defaults
     * stand when there is no saved state. Must run before the deterministic
     * shot overrides below, so --theme/--font/--menu-style win for shots. */
    model_settings_load();
    /* The clock: persisted TZ + seeded epoch load before the first render
     * (the simulator trusts its own wall clock when nothing is persisted). */
    model_clock_init();
    /* The chat strip's groups (stage 4a): the same load-once rule as the
     * settings. An empty store is an empty table, not an error. --groups
     * installs a file as this store first, so a golden scene exercises the
     * real persistence path (write, then load) instead of a private one. */
    if (groups_path) {
        install_groups_store(groups_path);
    }
    model_groups_load();

    /* The offline store (issue #38): replay the journal into the live model
     * BEFORE anything can render, so a device with no network boots to the
     * chats it last saw instead of a blank list. The fixture/WAHA events that
     * follow dedup against the replayed message ids, so nothing doubles. */
    {
        /* F5a: the chat directory loads BEFORE the journal replay — the
         * directory is the identity + row state of all 576 chats, the
         * journal is the message log. A missing/torn chats.idx degrades to
         * an empty directory (nothing wiped); the journal then rebuilds
         * what it can, and the next flush rewrites the file. */
        if (chat_dir_load() != 0) {
            printf("[main] chat dir: no readable chats.idx — starting empty\n");
        }
        int restored = store_init();
        size_t used = 0;
        store_log_size(&used);
        /* Records whose chat id only the fixture transport can produce are the
         * invented demo chats of an earlier build; replay skips them and
         * compacts them out, so say so once instead of showing them as real. */
        uint32_t foreign = store_foreign_records();
        if (foreign > 0) {
            printf("[main] journal: dropped %u fixture-era record(s) "
                   "(invented demo data, not real chats)\n", (unsigned)foreign);
        }
        if (restored > 0) {
            printf("[main] store: %d cached chat(s) restored (%u B)\n",
                   restored, (unsigned)used);
        }
    }

    /* The saved lamp duty, applied after the panel is up — the same call the
     * device image makes (issue #21). On the desktop the backend only stores
     * the number; the demo's dim overlay reads it back. */
    hal_display_set_backlight(model_settings()->brightness);

    /* The T9 base dictionary (#34 P1b). Host, WASM and device all reach it
     * through hal_flash_map_ro() (the partition mapper — the simulator has
     * no partition table, so the backing is the build's dictionary image,
     * with a per-language sample-blob fallback on the native host when the
     * real blob is absent). No boot-time binding of a single blob: the
     * field re-resolves ui_typing_dict() on every query, so a language
     * toggle never strands it on the boot language's dictionary. This
     * block just prints the state once at boot. */
    {
        static t9_dict_t t9_dict_primary;
        const char *partition = ui_typing_partition_label();
        if (t9_dict_open_partition(&t9_dict_primary, partition) == T9_DICT_OK) {
            printf("[main] t9: %s loaded from the mapper, %lu words\n",
                   partition, (unsigned long)t9_dict_primary.word_count);
        } else {
            printf("[main] t9: %s absent; the field runs overlay-only\n",
                   partition);
        }
    }

    /* Deterministic menu view for shots: set before the UI thread starts so
     * build_main_menu() reads it. (pthread_create is the happens-before.) */
    if (menu_style) {
        /* One of carousel | grid | moving (spec §14.3's three styles). */
        uint8_t st = MENU_STYLE_CAROUSEL;
        if (!strcmp(menu_style, "grid")) {
            st = MENU_STYLE_GRID;
        } else if (!strcmp(menu_style, "moving")) {
            st = MENU_STYLE_MOVING;
        }
        ui_settings_set_menu_style(st);
    }

    /* Deterministic appearance for shots: the theme is applied inside
     * ui_shell_init() (before pages are built), and the font ladder is
     * advanced here — also before the UI exists, so no restyle is needed. */
    if (theme_name) {
        static const struct { const char *name; int id; } themes[] = {
            { "dark",  UI_THEME_DARK },  { "light",  UI_THEME_LIGHT },
            { "amber", UI_THEME_AMBER }, { "slate",  UI_THEME_SLATE },
            { "mono",  UI_THEME_MONO },
        };
        int t = -1;
        for (size_t i = 0; i < sizeof themes / sizeof themes[0]; i++) {
            if (!strcmp(theme_name, themes[i].name)) { t = themes[i].id; break; }
        }
        if (t < 0) {
            fprintf(stderr, "[main] bad --theme '%s'\n", theme_name);
            return 2;
        }
        ui_shell_set_startup_theme(t);
    }
    if (wallpaper_name) {
        static const struct { const char *name; int id; } walls[] = {
            { "none",     0 },
            { "arabian-nights", 6 }, { "city", 7 }, { "ember", 8 }, { "cinders", 9 }, { "servershed", 10 }, { "battlestation", 11 },
        };
        int w = -1;
        for (size_t i = 0; i < sizeof walls / sizeof walls[0]; i++) {
            if (!strcmp(wallpaper_name, walls[i].name)) { w = walls[i].id; break; }
        }
        if (w < 0) {
            fprintf(stderr, "[main] bad --wallpaper '%s'\n", wallpaper_name);
            return 2;
        }
        model_settings_set_wallpaper((uint8_t)w);
        ui_wallpaper_set(w);
    }
    if (wallpaper_seed) {
        uint32_t ws = (uint32_t)strtoul(wallpaper_seed, NULL, 10);
        if (ws == 0u) {
            fprintf(stderr, "[main] bad --wallpaper-seed '%s'\n", wallpaper_seed);
            return 2;
        }
        ui_wallpaper_set_seed(ws);
    }
    if (font_prefs) {
        /* "role:face[:px][,role:face[:px]]..." — face and size are set
         * independently (issue #16). A spec without px keeps the role's
         * current size. */
        char buf[128];
        snprintf(buf, sizeof buf, "%s", font_prefs);
        for (char *spec = strtok(buf, ","); spec; spec = strtok(NULL, ",")) {
            char role_s[16] = { 0 }, face_s[16] = { 0 };
            int px = 0;
            if (sscanf(spec, "%15[^:]:%15[^:]:%d", role_s, face_s, &px) < 2) {
                fprintf(stderr, "[main] bad --font '%s'\n", spec);
                return 2;
            }
            ui_font_role_t role = !strcmp(role_s, "header")  ? UI_FONT_HEADER
                                : !strcmp(role_s, "text")    ? UI_FONT_TEXT
                                : !strcmp(role_s, "subtext") ? UI_FONT_SUBTEXT
                                : (ui_font_role_t)-1;
            if ((int)role < 0) {
                fprintf(stderr, "[main] --font role wants "
                                "header|text|subtext (got '%s')\n", role_s);
                return 2;
            }
            int face = ui_face_lookup(face_s);
            if (face < 0) {
                fprintf(stderr, "[main] --font face '%s' unknown "
                                "(vt323|silk|pixel|jersey|goth)\n", face_s);
                return 2;
            }
            if (px == 0) {
                px = ui_font_pref(role).px;
            } else if (px < 8 || px > 64) {
                fprintf(stderr, "[main] --font px %d outside 8..64\n", px);
                return 2;
            }
            model_settings_set_font((int)role, (uint8_t)face, (uint8_t)px);
        }
    }

    /* The HOME key-affordance line: set before the UI thread starts so the
     * home screen wears it at build (no restyle needed). Persisted through
     * the same setter as the UI-driven path — the golden run is one process. */
    if (flavour_text) {
        model_settings_set_flavour_text(flavour_text);
    }

    /* Shot mode freezes the clock at its seed value: any run that injects
     * input (swipes, holds, several keys) takes more than a second, and a
     * live clock would put the wall time into the golden frame and change
     * it every minute. Golden frames must be reproducible. */
    if (shot_path || shot_win_path) {
        ui_shell_set_clock_freeze(true);
    }
    if (force_caret_off) {
        ui_field_force_caret_off(true);
    }

    /* Deterministic chat data for shots: an explicit file wins over the
     * real-data/sample chain, so golden scenes render the same on every
     * machine. Set before the UI thread starts (pthread_create is the
     * happens-before). */
    if (data_path) {
        ui_chat_source_set_path(data_path);
    }

    /* Messaging transport (spec §9 / issue #20): select the implementation
     * and bring it up BEFORE the UI thread starts pumping tr_poll(). The
     * fixture is the default everywhere; the relay is the real backend.
     * "waha" is retired (Phase 3) and aliases to the relay. Started on the
     * main thread — pthread_create (desktop) or the page's first pump (web)
     * is the happens-before edge. */
    {
        const char *api_key = getenv("WAHA_API_KEY");
        /* --url/--token win; the environment (RELAY_URL/RELAY_TOKEN) is the
         * documented fallback. --transport relay without either is refused
         * below rather than handed an http:// URL to the WS parser. */
        if (!relay_url) {
            relay_url = getenv("RELAY_URL");
        }
        if (!relay_token) {
            relay_token = getenv("RELAY_TOKEN");
        }
        tr_config_t tcfg;
        memset(&tcfg, 0, sizeof tcfg);
        tcfg.url       = "";
        tcfg.api_key   = api_key;
        tcfg.data_path = data_path;
        tcfg.poll_ms   = 2000;

#ifdef __EMSCRIPTEN__
        /* The web build may only use the fixture (no sockets there), and the
         * relay ops are not even declared here — naming them in a ternary is
         * what broke this build (issue #37: it has its own source list). */
        printf("[main] fixture transport: invented chats are not cached\n");
        tr_set_ops(&tr_fixture_ops);
#else
        /* "none" is the offline device the store exists for (#38): no
         * transport at all, so the chat list can only come from the
         * replayed journal. It is also the acceptance test's switch.
         * "relay" is the unified relay transport (model/transport_relay.c)
         * driven over a real hal_ws POSIX socket (host/src/hal_ws_posix.c).
         * "waha" is the retired HTTP/WS-to-WAHA switch: it maps to the
         * relay with the same --url/--token (or RELAY_URL/RELAY_TOKEN)
         * requirements. */
        const int use_waha = strcmp(transport_name, "waha") == 0;
        const int use_none = strcmp(transport_name, "none") == 0;
        const int use_relay = strcmp(transport_name, "relay") == 0 || use_waha;
        if (use_waha) {
            fprintf(stderr,
                    "warning: --transport waha is retired; using the relay "
                    "transport (Phase 3)\n");
        }
        if (use_relay) {
            if (!relay_url || strncmp(relay_url, "ws://", 5) != 0) {
                fprintf(stderr,
                        "[main] --transport %s requires a ws:// relay URL "
                        "(pass --url ws://host:port/path or set RELAY_URL); "
                        "refusing (got '%s')\n",
                        transport_name,
                        relay_url ? relay_url : "(unset)");
                return 2;
            }
            if (!relay_token || relay_token[0] == '\0') {
                fprintf(stderr,
                        "[main] --transport %s requires a device token "
                        "(pass --token <t> or set RELAY_TOKEN); refusing\n",
                        transport_name);
                return 2;
            }
            tcfg.url = relay_url;
            tcfg.api_key = relay_token;
        }
        tr_set_ops(use_none ? NULL
                  : (use_relay ? &tr_relay_host_ops : &tr_fixture_ops));
        if (!use_none && !use_relay) {
            /* The fixture is the demo/golden path: invented chats must never
             * reach the user journal (store_set_journaling(false) in
             * fixture_start). Said out loud at boot so a fixture run can
             * never be mistaken for a live one. */
            printf("[main] fixture transport: invented chats are not cached\n");
        }
#endif
        tr_start(&tcfg);
        printf("[main] transport: %s\n", tr_status());

        /* The status bar draws nothing for the relay or the fixture — the
         * golden frames are untouched. */
        ui_shell_set_transport("");

        /* --send-test <chat_id> <text>: prove the send path end-to-end —
         * tr_send() into the transport, then watch the event stream for
         * the message coming back under its real id (the relay SENT_ID
         * event's server id). Prints what it saw and continues into the UI. */
        if (send_test_chat) {
            char pending[TR_MSG_ID_LEN];
            int rc = tr_send(send_test_chat, send_test_text,
                             pending, sizeof pending);
            printf("[main] send-test: tr_send -> %d (pending id %s)\n",
                   rc, rc == 0 ? pending : "-");
            if (rc == 0) {
                struct timespec t0;
                clock_gettime(CLOCK_MONOTONIC, &t0);
                int seen = 0;
                for (;;) {
                    struct timespec tn;
                    clock_gettime(CLOCK_MONOTONIC, &tn);
                    if ((tn.tv_sec - t0.tv_sec) * 1000L +
                        (tn.tv_nsec - t0.tv_nsec) / 1000000L > 10000) {
                        break;
                    }
                    tr_event_t ev;
                    if (tr_poll(&ev, 1) > 0 && ev.kind == TR_EV_MESSAGE &&
                        ev.mine &&
                        strncmp(ev.body, send_test_text, UI_MSG_BODY_LEN) == 0) {
                        printf("[main] send-test: round trip OK — message "
                               "back under id %s\n", ev.msg_id);
                        seen = 1;
                        break;
                    }
                    usleep(50 * 1000);
                }
                if (!seen) {
                    printf("[main] send-test: no round-trip event within "
                           "10 s\n");
                }
            }
        }
    }

#ifdef __EMSCRIPTEN__
    /* WebAssembly build (web/build.sh): GitHub Pages cannot set COOP/COEP
     * headers, so SharedArrayBuffer is unavailable and -pthread is off the
     * table. main() therefore only initialises the shell here (desktop does
     * it on the UI thread); the page's own requestAnimationFrame loop
     * (web/index.html) then drives one web_frame_pump() per frame
     * (web_hooks.c), which drains SDL's DOM events (mouse/keyboard ->
     * hal_input_sdl_event, the same path as the desktop pump) and runs the
     * SAME ui_shell_run_iteration() the desktop UI thread does. ui/ is
     * untouched; only this entry point changes shape.
     *
     * (Emscripten 7's built-in rAF wrappers — emscripten_set_main_loop /
     * emscripten_request_animation_frame_loop — registered their C callback
     * from here but never fired it in our verification environment, while a
     * plain page-side rAF + ccall runs at a steady 60fps.) */
    if (ui_shell_init() != 0) {
        fprintf(stderr, "[ui] ui_shell_init failed\n");
        return 1;
    }
    return 0;
#endif

    pthread_t ui;
    if (pthread_create(&ui, NULL, ui_thread, NULL) != 0) {
        fprintf(stderr, "[main] could not start UI thread\n");
        return 1;
    }

    if (shot_path || shot_win_path) {
        /* Boot settle: the render of the boot pages (HOME + CHATLIST,
         * built in ui_shell_init) is one-time init, not steady state.
         * The monitor arms right before the first injected key — every
         * tick from there on counts, including input-injection ticks. */
        settle(frames);
        /* B3 made the store's bus-quiet gate REAL milliseconds, so the
         * tail mirror lands on the worker's first flush, 500 ms of real
         * quiet in. A shot frame that reads the volume — the STORAGE
         * page's Internal/SD rows — must see the SETTLED store, not a
         * flush that may or may not have landed by render time (the
         * pre-B3 counter ran ~2x fast on the host, so the committed
         * frames caught the flush — that was a race, not a contract).
         * Request the forced flush and let the worker drain before any
         * page is built: the same frame on every machine. */
        msg_store_flush_request();
        settle(5);
        g_shot_screen = screen;
        steady_arm();

        if (screen) {
            /* The page registry (spec §16.3) is the single source of the
             * --screen names: one lookup, no strcmp chain. "stub" stays a
             * named special case — it pushes a representative leaf TITLED
             * "Call History", not a bare screen swap. */
            const ui_page_t *pg = ui_page_by_name(screen);
            if (!pg) {
                fprintf(stderr, "[main] unknown --screen '%s'\n", screen);
                return 2;
            }
            if (pg->screen == UI_SCREEN_STUB) {
                ui_shell_request_stub("Call History");
            } else {
                ui_shell_request_screen(pg->screen);
            }
            settle(10);
        }
        if (cycle_n > 0 && cycle_dir) {
            /* Inject N full d-pad presses (down+up pairs through the named
             * HAL path) so shots can land on any carousel category. */
            hal_key_t k = !strcmp(cycle_dir, "left") ? HAL_KEY_LEFT
                                                     : HAL_KEY_RIGHT;
            for (int i = 0; i < cycle_n; i++) {
                hal_input_inject_key(k, true);
                hal_input_inject_key(k, false);
                settle(per_key_settle);
            }
        }
        if (activate_n > 0) {
            /* Inject N full CENTER presses (down+up pairs through the named
             * HAL path) so shots can land on a toggled state. */
            for (int i = 0; i < activate_n; i++) {
                hal_input_inject_key(HAL_KEY_OK, true);
                hal_input_inject_key(HAL_KEY_OK, false);
                settle(per_key_settle);
            }
        }
        for (int ks = 0; ks < g_key_seq_n; ks++) {
            /* Inject N full presses of each named HAL key in sequence
             * (down+up pairs through the named HAL path) so shots can land
             * on states one or more keys produce (e.g. a T9 speed dial from
             * HOME, a menu category cycle after --activate landed on MENU,
             * or SHOULDER-L + OK: open the options sidebar then execute its
             * selected option). */
            hal_key_t k;
            if (key_from_name(g_key_seq[ks].name, &k) != 0) {
                fprintf(stderr, "[main] no such key: %s\n", g_key_seq[ks].name);
                return 1;
            }
            for (int i = 0; i < g_key_seq[ks].n; i++) {
                hal_input_inject_key(k, true);
                if (hold_ms > 0) {
                    sleep_ms(hold_ms);   /* a long press: held >= LONG_PRESS_MS */
                }
                hal_input_inject_key(k, false);
                settle(per_key_settle);
            }
        }
        for (int sw = 0; sw < g_swipe_seq_n; sw++) {
            /* Inject each swipe in order (through the HAL touch path) so
             * shots can land on states drags produce: a scrolled list, or a
             * category cycled by a horizontal swipe (spec §1). */
            inject_swipe(g_swipe_seq[sw].dir, g_swipe_seq[sw].dist,
                         g_swipe_seq[sw].y0);
        }
        for (int tp = 0; tp < g_tap_seq_n; tp++) {
            /* Inject each tap in order (through the HAL touch path) so
             * shots can land on states point touches produce: a row
             * selected by tapping it. */
            inject_tap(g_tap_seq[tp].x, g_tap_seq[tp].y);
        }
        if (press && press[0] && strcmp(press, "none") != 0) {
            if (!press_key_by_id(press)) {
                fprintf(stderr, "[main] no such button: %s\n", press);
                return 1;
            }
            settle(15);   /* key stays held: the dump shows it depressed */
        }

        if (shot_path) {
            if (write_ppm(shot_path) != 0) {
                fprintf(stderr, "[main] could not write %s\n", shot_path);
                return 1;
            }
            printf("[main] wrote %s (panel)\n", shot_path);
        }
        if (shot_win_path) {
            if (hal_display_write_window_ppm(shot_win_path) != 0) {
                fprintf(stderr, "[main] could not write %s\n", shot_win_path);
                return 1;
            }
            printf("[main] wrote %s (window)\n", shot_win_path);
        }

        /* HUD evidence: the developer telemetry line, printed at the end of
         * the run (shot mode has no window to show it). */
        {
            char hud_line[256];
            dp_diag_take();            /* one-shot read: close the window */
            dp_diag_format(hud_line, sizeof hud_line);
            printf("[main] hud: %s\n", hud_line);
        }

        /* Let the UI thread flush the pending render, then quit and
         * report. The verdict (per-scene ceiling from docs/constraints.json)
         * is golden.sh's job — this binary reports the counts. */
        settle(2);

        ui_shell_request_quit();
        pthread_join(ui, NULL);
        model_settings_brightness_flush();   /* host exit: land pending strokes */
        hal_display_shutdown();
        steady_report();
        return 0;
    }

#ifndef __EMSCRIPTEN__
    if (server_enabled) {
        int port = frame_server_start(bind_ip, server_port, server_fps);
        if (port > 0) {
            printf("[main] browser viewport: http://%s:%d/  (%d fps)\n",
                   bind_ip, port, server_fps);
            printf("[main]   disable with --no-server\n");
            fflush(stdout);
        } else {
            fprintf(stderr, "[main] browser viewport disabled (bind failed)\n");
        }
    }

    /* Core 0: pump SDL until the window closes or the power key quits. */
    steady_arm();   /* report-only telemetry in the ordinary loop */
    char last_transport_status[TR_STATUS_LEN];
    snprintf(last_transport_status, sizeof last_transport_status, "%s",
             tr_status());
    while (!hal_display_quit_requested() && !ui_shell_quit_requested()) {
        hal_display_pump();
        /* Report the transport's status transitions to stdout so a live
         * run's log shows the relay going live/offline without a window. */
        const char *ts = tr_status();
        if (ts && strcmp(ts, last_transport_status) != 0) {
            printf("[main] transport: %s\n", ts);
            snprintf(last_transport_status, sizeof last_transport_status,
                     "%s", ts);
        }
        sleep_ms(8);
    }

    printf("[main] shutting down\n");
    frame_server_stop();
    ui_shell_request_quit();
    pthread_join(ui, NULL);
    model_settings_brightness_flush();   /* host exit: land pending strokes */
    hal_display_shutdown();
    steady_report();
#endif
    return 0;
}
