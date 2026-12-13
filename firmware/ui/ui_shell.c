/*
 * ui_shell.c — barebones UI shell for the dumb phone (Tier-1 desktop simulator).
 *
 * Layout contract (the "stable-frame rule"): one persistent root screen holds
 *   - status bar pinned top    : signal / 4G ... battery % / time
 *   - soft-key action bar bottom: CALLS / OPEN / OPTIONS
 *   - a content container in between that swaps between screens.
 * The frame never moves; only the content area changes.
 *
 * Style (concept art gen-08 / gen-09): dark charcoal, flat fills only — no
 * gradients, no shadows — green selection with bright green border, cyan
 * accents, retro pixel fonts (Silkscreen for chrome, VT323 for text,
 * Font Awesome solid for icons).
 *
 * All LVGL work happens on the UI thread. Input crosses the HAL queue;
 * nothing here is called from any other thread. No dynamic allocation in
 * the hot path (draw buffer, rows, and stack are all static).
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lvgl.h"

#include "hal/hal_display.h"
#include "hal/hal_input.h"
#include "hal/hal_storage.h"   /* F5c: the [!SD] badge reads SD presence   */
#include "kernel/dp_app.h"   /* the app kernel (F4): hooks + the tick      */
#include "model/dp_page_cache.h"  /* F5c: the page-cache violation callback */
#include "model/dp_mem_render_window.h"  /* the render window (the gate) */
#include "model/contacts.h"   /* a shortcut that calls reads the book (#23)    */
#include "model/call_log.h"    /* the call history (#46)                             */
#include "model/clock.h"      /* the phone's time: epoch + TZ + local formatting    */
#include "model/messages.h"   /* ui_msg_set_clock: a frozen run stamps the seed */
#include "model/settings.h"   /* the ringer glyph (#24) */
#include "model/store.h"
#include "model/sync.h"
#include "model/transport.h"
#include "ui_calls.h"
#include "ui_chat_view.h"
#include "ui_dial.h"
#include "ui_field.h"
#include "ui_fieldlab.h"
#include "ui_flavourtext.h"
#include "font_pixelify.h"
#include "font_baked.h"
#include "ui_keymap.h"
#include "ui_menu.h"
#include "ui_pages.h"
#include "ui_port.h"
#include "ui_home.h"
#include "model/chat_model.h"
#include "ui_messaging.h"
#include "ui_input.h"
#include "ui_typing.h"
#include "ui_mainmenu.h"
#include "ui_leaf.h"
#include "ui_options.h"
#include "ui_quick.h"
#include "ui_wallpaper.h"
#include "ui_wallpaper_select.h"
#include "ui_sidebar.h"
#include "ui_settings.h"
#include "ui_storage.h"
#include "ui_wifi.h"
#include "ui_messaging_settings.h"
#include "ui_messaging_about.h"
#include "ui_messaging_groups.h"
#include "ui_messaging_calls.h"
#include "ui_shortcuts.h"
#include "ui_shell.h"
#include "ui_status_bar.h"
#include "ui_text.h"
#include "ui_compose.h"
#include "ui_theme.h"
#include "ui_icons.h"

/* ------------------------------------------------------------------ */
/* Geometry — every value is a design token (ui_theme.h, the ONE place  */
/* to change any shared measurement); these aliases carry no numbers.  */
/* ------------------------------------------------------------------ */

#define PANEL_W      UI_PANEL_W
#define PANEL_H      UI_PANEL_H
#define STATUS_H     UI_STATUS_H
#define SOFTKEYS_H   UI_SOFTKEY_H
#define CONTENT_Y    UI_CONTENT_Y
#define CONTENT_H    UI_CONTENT_H

/* ------------------------------------------------------------------ */
/* Palette — resolved through the theme layer (ui-architecture.md §5).   */
/* The values live in ui_theme.c; these aliases keep call sites readable. */

#define C_GROUND      ui_color(UI_ROLE_GROUND)
#define C_SURFACE     ui_color(UI_ROLE_SURFACE)
#define C_BORDER      ui_color(UI_ROLE_BORDER)
#define C_TEXT        ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)
#define C_ACCENT      ui_color(UI_ROLE_ACCENT)
#define C_HIGHLIGHT   ui_color(UI_ROLE_HIGHLIGHT)
#define C_ACCENT_ALT  ui_color(UI_ROLE_ACCENT_ALT)
#define C_ON_HL       ui_color(UI_ROLE_ON_HIGHLIGHT)

/* Font Awesome 6 solid glyphs live in ui_icons.h (shared by every module). */

/* ------------------------------------------------------------------ */
/* Static state (no dynamic allocation in the hot path)                */
/* ------------------------------------------------------------------ */

static lv_font_t *f_chrome;    /* Silkscreen — status bar, soft keys     */
static lv_font_t *f_chrome_s;  /* Silkscreen small — tabs                */
static lv_font_t *f_title;     /* HEADER role  — titles                  */
static lv_font_t *f_body_l;    /* TEXT role    — primary list text       */
static lv_font_t *f_body_m;    /* SUBTEXT role — preview / secondary     */
/* Mutable shallow copy of the const baked descriptor (font_pixelify.h):
 * only `fallback` is written on it; bitmap/dsc tables stay shared. */
static lv_font_t body_m_copy;
static lv_font_t *f_icon;      /* Font Awesome solid                     */
static lv_font_t *f_icon_l;    /* Font Awesome solid, large (§14.5 hi)   */
static lv_font_t *f_icon_s;    /* Font Awesome solid, small (carets)     */

/* The clock seed a frozen (harness) run shows. One definition, used by the
 * status bar and the lock screen, so golden frames can never disagree. */
#define CLOCK_SEED_TIME "20:36"
#define CLOCK_SEED_DATE "Thu 26 Nov"
#define CLOCK_SEED_DATE "Thu 26 Nov"

static bool clock_frozen = false;   /* harness: never tick (see set_clock_freeze) */
static ui_theme_id_t g_startup_theme = UI_THEME_DARK;  /* harness: --theme */
static bool g_startup_theme_set = false;

static lv_obj_t *scr_root;      /* the persistent root screen (the frame)  */
static lv_obj_t *content_area;  /* swaps screens; the frame around it is fixed */

/* Screen stack. HOME is the base: END returns here from anywhere, and a
 * second END on it locks. The deepest real path today is HOME > MENU >
 * SETTINGS > sub-page (4); push_screen() keeps the stack honest past that. */
#define SCREEN_STACK_MAX 8
static ui_screen_id_t screen_stack[SCREEN_STACK_MAX] = { UI_SCREEN_HOME };
static int stack_top = 0;

/* Lock state machine (spec §1): a first END on HOME arms the lock, a
 * second END locks. Any other key — or leaving HOME — disarms it. */
static ui_screen_id_t g_shown_screen = UI_SCREEN_HOME;  /* #14: which page is visible */
static bool end_armed = false;

static bool quit_requested = false;

/* Cross-thread request slot: producers write here, the UI thread consumes it.
 * One slot is enough for the skeleton (last request wins). The lock and the
 * thread identity are the port's (ui_port.h): this file does not know what a
 * thread is on the device. */
static bool req_has_screen = false;
static ui_screen_id_t req_screen = UI_SCREEN_HOME;
static bool req_quit = false;
static bool req_has_stub = false;
static char req_stub_title[64] = "";

/* The display, its draw buffer, the tick source and the flush -> HAL region
 * blit are the port's (ui_port.h). Nothing in this file creates a display or
 * names a clock: that is what makes the UI buildable for the chip. */

/* ------------------------------------------------------------------ */
/* Style helpers                                                       */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Status bar (modular, table-driven — see ui_status_bar.c)            */
/* ------------------------------------------------------------------ */

/* F5c's quota-violation toast: one transient bottom banner + a one-shot
 * hide timer, both built once at init. The violation handlers only RECORD
 * (a static buffer + a flag — safe inside the refusing alloc, no LVGL);
 * the iteration turns the record into the close + the toast. */
static lv_obj_t  *toast_lbl;
static char       toast_buf[72];
static lv_timer_t *toast_timer;
static char       g_quota_msg[72];      /* "<App> closed: memory limit"   */
static bool       g_quota_seen = false; /* a violation has been recorded  */
static bool       g_quota_pending = false; /* close+toast owed to the iter */
static bool       g_quota_close = false; /* the owed close targets g_quota_app */
static dp_app_id_t g_quota_app = DP_APP_SYSTEM;

/* F5c's burst coalescing: while the transport queue is deep, the redraw a
 * drain triggers is owed once, and paid at most every 250 ms (4 Hz). */
static bool     g_redraw_pending = false;
static uint32_t g_last_redraw_ms = 0;
#define DP_BURST_QUEUE_DEPTH 4    /* > this = a flood                     */
#define DP_BURST_DRAIN_MAX   8    /* events per tick while flooding       */
#define DP_BURST_REDRAW_MS   250  /* 4 Hz redraw ceiling                  */

void ui_shell_set_transport(const char *name)
{
    ui_status_bar_set_transport(name);
}

static void build_status_bar(lv_obj_t *parent)
{
    /* The bar is born with the model's answer, not a hardcoded time: on a
     * device with no epoch that is the sentinel, so nothing bogus can flash
     * before the first tick. Frozen harness runs keep the deterministic
     * seed (see ui_shell_clock_seed). */
    char seed[16], seed_date[24];
    ui_shell_clock_seed(seed, sizeof seed, seed_date, sizeof seed_date);
    ui_status_bar_build(parent, PANEL_W, STATUS_H, seed);
}

void ui_shell_clock_seed(char *time_buf, size_t time_cap,
                         char *date_buf, size_t date_cap)
{
    if (clock_frozen) {
        snprintf(time_buf, time_cap, "%s", CLOCK_SEED_TIME);
        snprintf(date_buf, date_cap, "%s", CLOCK_SEED_DATE);
        return;
    }
    model_clock_local_string(time_buf, time_cap);
    model_clock_date_string(date_buf, date_cap);
}

static void clock_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (clock_frozen) {
        return;   /* harness run: the seeded time stands still */
    }
    /* MSG-7: bounded PENDING lifetime — a send stuck PENDING past the
     * timeout flips to FAILED here, on the shell's own 1 s tick. No-op
     * until the transport has taken the store (sync_pending_sweep). */
    sync_pending_sweep();
    /* The clock is the model's (model/clock.h): the epoch it holds — SNTP on
     * the device, the wall clock in the simulator, a persisted seed at boot —
     * formatted in the chosen timezone. Before the first-ever sync it renders
     * the sentinel, never a bogus date. The device's clock task drives the
     * model's persist tick (model_clock_tick) once a second; the TZ row's
     * debounced write rides the page's own idle timer. */
    char buf[16];
    model_clock_local_string(buf, sizeof buf);
    ui_status_bar_set_clock(buf);
    /* The lock screen and HOME share the live date (ui_leaf.c / ui_home.c
     * own their labels). */
    char dbuf[24];
    model_clock_date_string(dbuf, sizeof dbuf);
    ui_leaf_set_lock_time(buf, dbuf);
    ui_home_set_date(dbuf);
}

/* ------------------------------------------------------------------ */
/* Wallpaper animation (#31)                                            */
/*                                                                     */
/* The wallpaper canvas redraws on a slow tick, but only while HOME is  */
/* on top and nobody is covering it — a locked or paged-over screen    */
/* gets a static still and no timer at all (battery). The animation    */
/* toggle stops the loop outright; the still is re-drawn on demand.    */
/* ------------------------------------------------------------------ */

static lv_timer_t *g_wp_timer = NULL;

static void wp_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (clock_frozen) {
        return;   /* harness run: the seeded still stands still */
    }
    ui_wallpaper_tick(lv_tick_get(), 0, NULL, NULL);
}

static void wp_timer_sync(void)
{
    bool on = model_settings()->wallpaper_animate
              && model_settings()->wallpaper != MODEL_WALLPAPER_NONE
              && screen_stack[stack_top] == UI_SCREEN_HOME
              && !ui_sidebar_is_open()
              && !ui_quick_is_open();
    if (on && !g_wp_timer) {
        g_wp_timer = lv_timer_create(wp_tick_cb, 1000, NULL);
    } else if (!on && g_wp_timer) {
        lv_timer_del(g_wp_timer);
        g_wp_timer = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Contextual keymaps (ui-architecture.md §1, §2, §4)                  */
/*                                                                     */
/* Controls map to ACTIONS, per page. Shoulders and d-pad arrows are    */
/* different controls: SHOULDER-L = options, SHOULDER-R = back,         */
/* D-PAD L/R = navigation, UP/DOWN = move selection, CENTER = activate, */
/* END = home from anywhere. Unbound slots are ACT_NOOP.                */
/* ------------------------------------------------------------------ */

/* The current page's contextual keys — one lookup in the page registry
 * (spec §16.3), not a switch over screens. A screen id that is not a page
 * (only possible for callers outside the harness) falls back to HOME's keys,
 * as the old default case did. */
static const keymap_t *page_keymap(void)
{
    const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
    return pg ? pg->keymap() : ui_home_keymap();
}

static void go_home(void)
{
    end_armed = false;   /* leaving the END-on-HOME state */
    stack_top = 0;
    screen_stack[0] = UI_SCREEN_HOME;
    ui_shell_show_screen(UI_SCREEN_HOME);
    ui_sidebar_close();
    wp_timer_sync();
}

static void go_back(void)
{
    end_armed = false;
    if (stack_top > 0) {
        stack_top--;
        ui_shell_show_screen(screen_stack[stack_top]);
        ui_sidebar_close();
    wp_timer_sync();
        return;
    }
    /* The bottom of the stack: there is nothing to go back to (#42, Eli
     * 10:09). The back key IS the right shoulder, so on HOME — the one screen
     * that is the root — back opens the quick-actions sheet instead of doing
     * nothing. Every other screen keeps Back. */
    if (screen_stack[stack_top] == UI_SCREEN_HOME) {
        ui_quick_open();
    wp_timer_sync();
    }
}

/* Push a page onto the stack and show it.
 *
 * Invariant: the screen on display is always screen_stack[stack_top]. Key
 * routing reads the top of the stack, so the two must never disagree.
 *   - A page that is already on the stack is popped back to instead of
 *     stacked twice ("Settings" from a settings sub-page returns to the
 *     settings tree).
 *   - A full stack replaces its top entry and says so, rather than showing a
 *     screen the stack does not record. */
static void push_screen(ui_screen_id_t id)
{
    end_armed = false;
    int found = -1;
    for (int i = 0; i <= stack_top; i++) {
        if (screen_stack[i] == id) {
            found = i;
            break;
        }
    }
    if (found >= 0) {
        stack_top = found;
    } else if (stack_top < SCREEN_STACK_MAX - 1) {
        screen_stack[++stack_top] = id;
    } else {
        printf("ui_shell: screen stack full (%d), replacing its top\n",
               SCREEN_STACK_MAX);
        screen_stack[stack_top] = id;
    }
    ui_shell_show_screen(id);
    ui_sidebar_close();
    wp_timer_sync();
}

/* Lock the phone (spec §1): replace the whole stack with the LOCKED page.
 * Unlocking lands on HOME — per spec, not back to whatever was open. */
static void do_lock(void)
{
    end_armed = false;
    ui_sidebar_close();
    wp_timer_sync();
    ui_quick_close();   /* #24: nothing of the sheet survives a lock */
    wp_timer_sync();
    stack_top = 0;
    screen_stack[0] = UI_SCREEN_LOCK;
    ui_shell_show_screen(UI_SCREEN_LOCK);
    /* F5b flush discipline: the screen lock is the immediate-flush
     * trigger — whatever is staged in RAM goes to durable storage on
     * the next worker pass (never on this thread). */
    msg_store_flush_request();
}

static void unlock_home(void)
{
    end_armed = false;
    stack_top = 0;
    screen_stack[0] = UI_SCREEN_HOME;
    ui_shell_show_screen(UI_SCREEN_HOME);
}

static bool is_locked(void)
{
    return screen_stack[stack_top] == UI_SCREEN_LOCK;
}

/* ---- app kernel hooks (F4) ------------------------------------------
 *
 * What the kernel asks of its environment. The panel-handover half is the
 * shell's: get_screen() reports where the stack really is, and
 * restore_screen() puts a screen back the same way a direct screen request
 * does (HOME as the base, the target on top) so the stack and the display
 * never disagree after an exclusive-mode exit. display_drain stays NULL:
 * the kernel's default (hal_display_flush_wait) is the same thing. */
static int kernel_get_screen(void)
{
    return (int)screen_stack[stack_top];
}

static void kernel_restore_screen(int screen)
{
    ui_screen_id_t want = (ui_screen_id_t)screen;
    if (want == UI_SCREEN_HOME) {
        stack_top = 0;
        screen_stack[0] = UI_SCREEN_HOME;
    } else {
        screen_stack[0] = UI_SCREEN_HOME;
        screen_stack[1] = want;
        stack_top = 1;
    }
    ui_shell_show_screen(want);
}

/* ------------------------------------------------------------------ */
/* F5c: quota-overrun honesty.                                          */
/*                                                                     */
/* Two refusal paths name an app that overran its memory limit: the      */
/* kernel's arena/SRAM quotas (the quota_violation hook) and the page    */
/* cache's per-app cap (the violation callback). Both run INSIDE the     */
/* refusing alloc, so the handlers only RECORD — a static buffer and a   */
/* flag, no LVGL, no allocation. The iteration then turns the record     */
/* into the visible outcome it owes the user: close the app (kernel      */
/* path) and toast "<App> closed: memory limit".                        */
/* ------------------------------------------------------------------ */

static void note_quota_violation(const char *name)
{
    snprintf(g_quota_msg, sizeof g_quota_msg, "%s closed: memory limit",
             name && name[0] ? name : "App");
    g_quota_seen = true;
    g_quota_pending = true;
}

/* The kernel's arena/SRAM refusal hook: the app that overran is closed. */
static void on_quota_violation(dp_app_id_t id)
{
    note_quota_violation(dp_app_name(id));
    g_quota_app = id;
    g_quota_close = true;
}

/* S6/M29(b): the page cache's cap refusal. The refusing "app" here is a
 * MODEL-layer store (DP_MSG_STORE_APP), not a kernel app with a manifest:
 * dp_kernel_close() on it would free nothing, and the store would
 * immediately re-acquire and re-violate — so closing is meaningless and
 * g_quota_close stays false. The honest outcome is the degraded read: the
 * refused fetch reports LOADING and the conversation shows its skeleton.
 * The recorded message must say THAT — never the kernel path's "<App>
 * closed: memory limit" while nothing closes (claim and behaviour must
 * agree). */
static void on_page_violation(uint8_t app, const char *name)
{
    (void)app;
    snprintf(g_quota_msg, sizeof g_quota_msg,
             "%s: memory limit — some history unavailable",
             name && name[0] ? name : "App");
    g_quota_seen = true;
    g_quota_pending = true;
    g_quota_close = false;
}

/* The toast: one transient bottom banner. Static text + a flag flip — no
 * allocation, safe at any point after init. The one-shot timer hides it. */
static void toast_hide_cb(lv_timer_t *t)
{
    if (toast_lbl) {
        lv_obj_add_flag(toast_lbl, LV_OBJ_FLAG_HIDDEN);
    }
    /* S6/M29(a): one-shot — pause after hiding so the dead timer cannot
     * re-fire; the next ui_shell_toast() re-arms it (reset + resume). */
    lv_timer_pause(t);
}

void ui_shell_toast(const char *msg)
{
    if (!toast_lbl || !msg) {
        return;
    }
    snprintf(toast_buf, sizeof toast_buf, "%s", msg);
    lv_label_set_text_static(toast_lbl, toast_buf);
    lv_obj_clear_flag(toast_lbl, LV_OBJ_FLAG_HIDDEN);
    if (toast_timer) {
        lv_timer_reset(toast_timer);
        /* S6/M29(a): reset alone does NOT re-arm a one-shot — the timer
         * is created PAUSED and the hide callback pauses it again, so
         * without the resume a second toast would never hide. */
        lv_timer_resume(toast_timer);
    }
}

static const dp_kernel_hooks_t g_kernel_hooks = {
    .display_drain  = NULL,
    .get_screen     = kernel_get_screen,
    .restore_screen = kernel_restore_screen,
    .quota_violation = on_quota_violation,
};

/* One slot per screen id: the built root object. The boot self-check
 * keeps the table and the screen set in lockstep. */
static lv_obj_t    *page_roots[UI_PAGE_COUNT];

/* page_roots is indexed by the screen id — the one identity. */
_Static_assert(UI_SCREEN_WIFI_PASS + 1 == UI_SCREEN_COUNT, "one registry row per screen");

/* Forward decls: the input entry point (the soft-key bar re-enters it) and
 * the leaf-page openers, all defined further down. */
static void on_key(hal_key_t key);
static void update_softkeys(const keymap_t *km);
static void show_stub_title(const char *title);
static void open_stub(const char *title);
static void open_call_stub(int contact);
static bool fire_shortcut(hal_key_t key);
static bool fire_shortcut_check(hal_key_t key);
static void open_page(ui_screen_id_t id);
static void relayout_all(void);
static void fit_frame_to(const ui_page_t *pg);

static void activate(void);

/* Touch on a row = select + activate (spec §1: touch is the universal
 * fallback for every key action; issue #13). The renderer does not know what
 * activation means — it hands back the page and the tapped index, and the
 * shell runs the SAME page-dependent activation CENTER would. The tap has
 * already selected the row (on_row_tap -> ui_list_select), so activate()
 * (which reads each page's sel) acts on exactly the tapped row. */
void ui_shell_row_tap(list_page_t *p, int idx)
{
    (void)idx;
    if (ui_sidebar_is_open()) {
        return;   /* the sidebar owns the pad while open: its rows have
                     their own tap path, page rows select only */
    }
    if (!lv_obj_is_visible(ui_list_root(p))) {
        return;   /* a hidden page's rows cannot be tapped */
    }
    activate();
}

/* CENTER: page-dependent meaning — the current row's activate callback
 * (spec §16.3). Called by CENTER, by the sidebar's execute, and by a row tap
 * (list_activate_cb); each callback reads its own page's selection, so all
 * three callers act on the same row. */
static void activate(void)
{
    const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
    if (pg && pg->activate) {
        pg->activate();
    }
}

static void move_selection(int step)
{
    const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
    list_page_t *p = (pg && pg->list) ? pg->list() : NULL;
    if (p) {
        ui_list_move_sel(p, step);
    }
}

/* `key` is the physical key that produced the action (kept for callers that
 * care); the shortcut dispatch that used to live here moved to
 * fire_shortcut(), because a digit HOLD is a shortcut (#23). */
static void do_action(action_t a, hal_key_t key)
{
    switch (a) {
    case ACT_GOTO_HOME:      go_home();            break;
    case ACT_GO_BACK:        go_back();            break;
    case ACT_MOVE_SEL_UP:    move_selection(-1);   break;
    case ACT_MOVE_SEL_DOWN:  move_selection(1);    break;
    case ACT_ACTIVATE:       activate();           break;
    case ACT_OPEN_OPTIONS:
        /* SHOULDER-L: the context-sensitive sidebar for THIS page. */
        ui_sidebar_open_for(screen_stack[stack_top]);
    wp_timer_sync();
        update_softkeys(ui_sidebar_keymap());   /* legend follows the overlay */
        break;
    case ACT_CYCLE_CAT_PREV:
    case ACT_CYCLE_CAT_NEXT: {
        const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
        if (pg && pg->cycle) {
            pg->cycle(a == ACT_CYCLE_CAT_NEXT ? 1 : -1);
        }
        break;
    }
    case ACT_CALL_APP:
        /* CALL from HOME goes straight to the Calls page (spec §2): the
         * call-history list. The CALLS category stays reachable via the
         * main menu. */
        if (screen_stack[stack_top] == UI_SCREEN_HOME) {
            push_screen(UI_SCREEN_CALLHIST);
        }
        break;
    case ACT_CALL:
        /* The dial page's call action (#22): the same activate path OK and
         * a row tap use, so there is one "place the call" behaviour. Only
         * the dial page binds this action. */
        activate();
        break;
    case ACT_APPLY:
        /* A page with a candidate to commit (stage 3: the wallpaper
         * selector's OK). Its activate callback owns the write and the exit. */
        activate();
        break;
    case ACT_NOOP:
    default:                                                  break;
    }
}

static bool strip_takeover(void);

/* ONE entry point for a key that ends at the shell: the quick-actions
 * sheet and an open sidebar own the pad first, then a page that owns a live
 * text field sees the raw key (P1b, #34) — through the page's own key hook,
 * so an edit of a dial line / compose draft re-derives the rows, the call
 * target and the field box behind it exactly the way a physical release
 * does. Only after that does the shell fall through to its own keymap. */
static void funnel_key_tap(hal_key_t key, uint32_t held_ms)
{
    if (ui_quick_is_open()) {
        ui_quick_key(key, held_ms, lv_tick_get());
        wp_timer_sync();
        return;
    }
    if (!ui_sidebar_is_open()) {
        const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
        if (pg && pg->key && pg->key(key, held_ms, lv_tick_get())) {
            return;
        }
    }
    on_key(key);
}

/* The softkey bar is a TOUCH EQUIVALENT of three physical keys (spec §1:
 * every element is tappable, and every tap has a key equivalent). Each cap
 * carries its hal_key_t in user_data and re-enters that same funnel as a
 * physical press, so its effect is whatever that key does in the current
 * context. Nothing here is decorative. */
static void on_softkey_tap(lv_event_t *e)
{
    if (ui_input_drag_moved() || lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;   /* it was a drag, not a tap (same rule as list rows) */
    }
    hal_key_t key = (hal_key_t)(intptr_t)lv_event_get_user_data(e);
    /* Takeover: the page owns the centre cap (its send/voice-note gestures) —
     * the generic funnel must not double-fire it, unless an overlay owns the
     * strip right now. */
    if (strip_takeover() && key == HAL_KEY_OK &&
        !ui_sidebar_is_open() && !ui_quick_is_open()) {
        return;
    }
    funnel_key_tap(key, 0);
}

/* Contextual softkey legend (spec §12.2): three caps, one per mirrored
 * physical key — left under SHOULDER-L, centre under OK, right under
 * SHOULDER-R. Each cap shows the word for whatever its key does in the
 * CURRENT context (the page's keymap, or the sidebar's while it is open);
 * a cap whose action is unbound is hidden entirely — absent, not a blank
 * tappable ghost. Labels come from ui_keymap_label() as static strings and
 * are set with lv_label_set_text_static, so updates never allocate. */
static lv_obj_t *sk_cap[3];
static lv_obj_t *sk_lbl[3];
static lv_obj_t *sk_bar;

/* The typing half-boxes (#43), defined next to the caps: the strip's other
 * face. Hidden until a focused field claims it. */
static lv_obj_t *sk_t_box[2];
static lv_obj_t *sk_t_lbl[2];

/* The focused text field the strip shows (NULL = caps). */
static ui_field_t *g_typing_field;

/* The typing bar (#43) — the strip's other face. */
static void toggle_keyboard_lang(void);
static void on_typing_mode_tap(lv_event_t *e);
static void on_typing_lang_tap(lv_event_t *e);
static void shell_lang_cb(void *user);
static void show_typing_bar(void);
static void sync_strip(void);

static void update_softkeys(const keymap_t *km)
{
    /* The typing strip's two halves hide with the caps — the caps own the bar. */
    for (int i = 0; i < 2; i++) {
        lv_obj_add_flag(sk_t_box[i], LV_OBJ_FLAG_HIDDEN);
    }
    const action_t slots[3] = { km->shoulder_l, km->center, km->shoulder_r };
    for (int i = 0; i < 3; i++) {
        const char *txt = ui_keymap_label(slots[i]);
        if (txt) {
            lv_obj_clear_flag(sk_cap[i], LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text_static(sk_lbl[i], txt);
        } else {
            /* absent, not blank-but-tappable: hidden caps take no events */
            lv_obj_add_flag(sk_cap[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ── The takeover strip (#45) ─────────────────────────────────────────
 *
 * A page whose keymap binds DELETE/GO_BACK owns the strip: it keeps the
 * standard caps (DELETE / BACK) and puts the page's own centre control in
 * the middle cap — the conversation page's send/voice-note control. The
 * keyboard mode and language are the top bar's readout; mode changes come
 * from the # key, not from the strip.
 */
static const keymap_t *strip_page_keymap(void)
{
    /* The page's keymap, with the same home fallback page_keymap uses —
     * a page with no keymap hook is never takeover-shaped, so the fallback
     * cannot accidentally bind DELETE/GO_BACK. */
    const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
    return (pg && pg->keymap) ? pg->keymap() : ui_home_keymap();
}

/* The takeover condition: the page's keymap binds shoulder_l = ACT_DELETE
 * and shoulder_r = ACT_GO_BACK. Every other page keeps #43's typing halves
 * exactly as they are today.
 *
 * Leg 1 (chat D-pad nav): the conversation page owns the compose row in
 * BOTH focus modes. TYPE keys the field (SHOULDER-L = DELETE); NAV walks
 * the selection (SHOULDER-L = OPTIONS) — but the strip itself, and above
 * all its centre send/voice cap (#45), belongs to the page, not to the
 * mode: a voice note must stay one tap away while the user browses. */
static bool strip_takeover(void)
{
    const keymap_t *km = strip_page_keymap();
    if (!km) {
        return false;
    }
    return (km->shoulder_l == ACT_DELETE && km->shoulder_r == ACT_GO_BACK)
        || km == ui_chatview_keymap();
}

/* HEADERS face at the cap's own size (defined with the font accessors). */
static lv_font_t *softkey_face(void);

/* ── The typing bar (#43) — the strip's other face ──────────────────
 *
 * While a text field is FOCUSED the strip shows two half-boxes instead of
 * the three caps: left = the input mode (ABC / T9 / 123), right = the
 * language (En / עברית). The caps come back the moment the field is no
 * longer focused (or the field itself is gone). The labels are the FIELD's
 * state, read live on every sync — taps on the boxes re-enter the same
 * key paths as the physical keys, exactly like the caps do.
 */
static void toggle_keyboard_lang(void)
{
    /* Flush the in-flight composition first: the field's `word` is being
     * built under the OLD language, so it must be committed (not left
     * standing under the new label, where the next key would mis-encode
     * it). The commit appends the word and clears the composing state;
     * afterwards the field view is refreshed so the committed text — not
     * the stale in-flight composition — is what shows. */
    if (g_typing_field) {
        ui_field_commit_pending(g_typing_field);
        ui_field_refresh(g_typing_field);
    }
    uint8_t next = (model_settings()->keyboard_lang == MODEL_KB_HEBREW)
                       ? MODEL_KB_LATIN
                       : MODEL_KB_HEBREW;
    model_settings_set_keyboard_lang(next);
    ui_typing_apply_language();
}

static void on_typing_mode_tap(lv_event_t *e)
{
    if (ui_input_drag_moved() || lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;   /* it was a drag, not a tap */
    }
    if (!g_typing_field) {
        return;
    }
    ui_field_cycle_mode(g_typing_field);
    ui_field_refresh(g_typing_field);
    sync_strip();
}

static void on_typing_lang_tap(lv_event_t *e)
{
    if (ui_input_drag_moved() || lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;
    }
    toggle_keyboard_lang();
    sync_strip();
}

static void shell_lang_cb(void *user)
{
    (void)user;
    toggle_keyboard_lang();
    sync_strip();
}

/* The typing bar's labels: same family, same size as the caps (sized from
 * the panel width); the right label is pushed through ui_text_set so a
 * Hebrew language pick is RTL inside the otherwise-Latin strip. */
static void show_typing_bar(void)
{
    ui_field_t *f = g_typing_field;
    if (!f) {
        return;
    }

    /* The caps stay hidden — the #43 typing halves own the bar. */
    for (int i = 0; i < 3; i++) {
        lv_obj_add_flag(sk_cap[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int i = 0; i < 2; i++) {
        lv_obj_remove_flag(sk_t_box[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* The mode is the phone's state: the strip tells the model the field's
     * live mode (T9/ABC/123; NUM is reserved to the dial and never saved).
     * The setter no-ops when unchanged, so a steady-state strip repaint
     * never hits storage. */
    ui_field_mode_t m = ui_field_mode(f);
    if (m == UI_FIELD_MODE_ABC || m == UI_FIELD_MODE_T9 || m == UI_FIELD_MODE_123) {
        model_settings_set_keyboard_mode(m == UI_FIELD_MODE_ABC ? MODEL_KBM_ABC
                                         : m == UI_FIELD_MODE_123 ? MODEL_KBM_123
                                         : MODEL_KBM_T9);
    }

    /* Left: the input mode. Right: the language. The Hebrew abbreviation
     * is "עב" (Eli, 2026-12-02): "עברית/T9" does not fit the strip. */
    const char *mode_txt = ui_field_mode_label(f);
    const char *lang_txt = (model_settings()->keyboard_lang == MODEL_KB_HEBREW)
                              ? "עב"
                              : "En";
    lv_font_t *face = softkey_face();
    lv_label_set_text_static(sk_t_lbl[0], mode_txt ? mode_txt : "T9");
    ui_text_set(sk_t_lbl[1], lang_txt);
    lv_obj_set_style_text_font(sk_t_lbl[0], face, 0);
    lv_obj_set_style_text_font(sk_t_lbl[1], face, 0);
    lv_obj_set_style_text_color(sk_t_lbl[0], C_ACCENT, 0);
    lv_obj_set_style_text_color(sk_t_lbl[1], C_TEXT, 0);
    lv_obj_center(sk_t_lbl[0]);
    lv_obj_center(sk_t_lbl[1]);
}

/* The strip's takeover face (#45): the page's own caps, DELETE / BACK, in
 * the standard three-cap layout — the centre cap is LEFT VISIBLE for the
 * page's own centre control (the conversation page's send/voice-note
 * control), whose label the page sets on its own. The keyboard mode and
 * language are the status bar's readout; mode changes come from the # key. */
static void show_chat_strip(void)
{
    /* #43's typing halves stay hidden — the caps own the bar. */
    for (int i = 0; i < 2; i++) {
        lv_obj_add_flag(sk_t_box[i], LV_OBJ_FLAG_HIDDEN);
    }
    const keymap_t *km = strip_page_keymap();
    const char *left_txt  = km ? ui_keymap_label(km->shoulder_l) : NULL;
    const char *right_txt = km ? ui_keymap_label(km->shoulder_r) : NULL;
    if (left_txt) {
        lv_obj_clear_flag(sk_cap[0], LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_static(sk_lbl[0], left_txt);
    } else {
        lv_obj_add_flag(sk_cap[0], LV_OBJ_FLAG_HIDDEN);
    }
    /* The centre cap is the page's control (unlabelled here — the page sets
     * its own text); its look is the standard cap, exactly like the menu. */
    lv_obj_clear_flag(sk_cap[1], LV_OBJ_FLAG_HIDDEN);
    if (right_txt) {
        lv_obj_clear_flag(sk_cap[2], LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text_static(sk_lbl[2], right_txt);
    } else {
        lv_obj_add_flag(sk_cap[2], LV_OBJ_FLAG_HIDDEN);
    }

    /* The field's live mode is the phone's mode: persist it, the same call
     * #43's strip makes (the setter no-ops when unchanged). Leg 1: in NAV
     * no field is focused, but the conversation page still owns the compose
     * row — its field's mode is the phone's mode there too, or the sticky
     * mode (#44) would go unrecorded for as long as the user browses. */
    ui_field_t *mode_src = g_typing_field;
    if (!mode_src && strip_page_keymap() == ui_chatview_keymap()) {
        mode_src = ui_compose_field();
    }
    if (mode_src) {
        ui_field_mode_t m = ui_field_mode(mode_src);
        if (m == UI_FIELD_MODE_ABC || m == UI_FIELD_MODE_T9 || m == UI_FIELD_MODE_123) {
            model_settings_set_keyboard_mode(m == UI_FIELD_MODE_ABC ? MODEL_KBM_ABC
                                             : m == UI_FIELD_MODE_123 ? MODEL_KBM_123
                                             : MODEL_KBM_T9);
        }
    }
}

/* The strip's whole content, as one call: the typing bar if a field is
 * focused, else the caps. All callers go through here so the two faces can
 * never disagree. */
static void sync_strip(void)
{
    /* The takeover (#45): a page whose keymap binds DELETE/GO_BACK owns the
     * strip's caps and puts its own centre control in the middle cap — never
     * the #43 typing halves, even with a focused field. Every other page
     * keeps #43 untouched. */
    if (strip_takeover()) {
        show_chat_strip();
        return;
    }
    if (g_typing_field) {
        show_typing_bar();
    } else {
        update_softkeys(strip_page_keymap());
    }
}

static void build_softkey_bar(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_obj_create(parent);
    sk_bar = bar;
    lv_obj_set_size(bar, PANEL_W, SOFTKEYS_H);
    lv_obj_set_pos(bar, 0, PANEL_H - SOFTKEYS_H);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(bar, C_GROUND, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);

    /* One cap per physical key it mirrors (the key is the cap's user_data). */
    static const hal_key_t cap_keys[3] = {
        HAL_KEY_SHOULDER_L, HAL_KEY_OK, HAL_KEY_SHOULDER_R,
    };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *box = lv_obj_create(bar);
        lv_obj_set_size(box, UI_SK_CAP_W, SOFTKEYS_H - 2 * UI_SK_CAP_TOP);
        lv_obj_set_pos(box, UI_SK_CAP_INSET + i * UI_SK_CAP_PITCH,
                       UI_SK_CAP_TOP);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(box, C_GROUND, 0);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(box, C_BORDER, 0);
        lv_obj_set_style_border_width(box, 2, 0);
        lv_obj_set_style_radius(box, 0, 0);
        lv_obj_add_event_cb(box, on_softkey_tap, LV_EVENT_RELEASED,
                            (void *)(intptr_t)cap_keys[i]);
        sk_cap[i] = box;

        /* "OPTIONS" is the longest cap label: seeding it means every later
         * static-text swap fits the label's first layout. */
        sk_lbl[i] = lv_label_create(box);
        lv_label_set_text_static(sk_lbl[i], "OPTIONS");
        /* The caps take the HEADERS *face* (Eli, 27/11): pick Jersey for the
         * headers and the bar follows. The size stays the bar's own — a 32 px
         * header face cannot fit a 36 px bar without moving every frame, and
         * the bar is a fixed-height strip by design. */
        lv_obj_set_style_text_font(sk_lbl[i], softkey_face(), 0);
        lv_obj_set_style_text_color(sk_lbl[i], C_TEXT, 0);
        lv_obj_center(sk_lbl[i]);
    }

    /* The typing half-boxes (#43): left = mode, right = language, hidden
     * until a focused field claims the strip. Same family and size as the
     * caps, same height, same strip — the strip just reads as two halves. */
    for (int i = 0; i < 2; i++) {
        int x = i == 0 ? UI_SK_CAP_INSET : PANEL_W / 2 + 2;
        int w = PANEL_W / 2 - UI_SK_CAP_INSET - 2;
        lv_obj_t *box = lv_obj_create(bar);
        lv_obj_set_size(box, w, SOFTKEYS_H - 2 * UI_SK_CAP_TOP);
        lv_obj_set_pos(box, x, UI_SK_CAP_TOP);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(box, C_GROUND, 0);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(box, C_BORDER, 0);
        lv_obj_set_style_border_width(box, 2, 0);
        lv_obj_set_style_radius(box, 0, 0);
        lv_obj_add_event_cb(box, i == 0 ? on_typing_mode_tap : on_typing_lang_tap,
                            LV_EVENT_RELEASED, NULL);
        sk_t_box[i] = box;
        sk_t_lbl[i] = lv_label_create(box);
        lv_obj_set_style_text_font(sk_t_lbl[i], softkey_face(), 0);
        lv_obj_center(sk_t_lbl[i]);
        lv_obj_add_flag(box, LV_OBJ_FLAG_HIDDEN);
    }

}


/* ------------------------------------------------------------------ */
/* The page registry (ui-architecture.md §16.3)                       */
/*                                                                    */
/* One row per page: the harness --screen name, both id enums, and the */
/* callbacks the shell needs to show / keymap / activate / move /      */
/* swipe / option a page. Every dispatch in this file is a loop over   */
/* the table — adding a page is writing its module and adding one row */
/* (spec §10). The renderer's list pool is sized from the table's     */
/* length, so a page not in the table cannot be reached and the pool */
/* cannot be under-counted.                                           */
/*                                                                    */
/* The table order matters: CHATLIST builds first, because the menu's  */
/* unread badge reads the chat list.                                  */
/* ------------------------------------------------------------------ */

void ui_shell_go_back(void)
{
    go_back();
}

void ui_shell_push_screen(ui_screen_id_t id)
{
    push_screen(id);
}

void ui_shell_open_page(ui_screen_id_t id)
{
    open_page(id);
}

lv_obj_t *ui_shell_content_area(void)
{
    return content_area;
}

void ui_shell_wallpaper_timer_sync(void)
{
    wp_timer_sync();
}

/* The stub page's content lives in ui_leaf.c; the push is navigation, so it
 * stays here. Push first so lazy construction builds the stub label before
 * its title is written. */
static void show_stub_title(const char *title)
{
    push_screen(UI_SCREEN_STUB);
    ui_leaf_set_stub_title(title);
}

void ui_shell_show_stub_title(const char *title)
{
    show_stub_title(title);
}

static void open_stub(const char *title)
{
    show_stub_title(title);
}

/* A shortcut's call screen: the stub titled with the contact name (#23).
 * The real call flow arrives with the modem — the charter's bar is that the
 * wiring works. */
static void open_call_stub(int contact)
{
    show_stub_title(model_contact_name(contact));
}

/* Does `key` carry a shortcut assignment (#23)? Read-only — used by the
 * repeat gate, which must not run the assignment. */
static bool fire_shortcut_check(hal_key_t key)
{
    return ui_shortcut_page_for(key) != UI_SCREEN_NONE ||
           ui_shortcut_contact_for(key) >= 0;
}

/* Fire whatever `key` is assigned (#23). Returns true when the assignment
 * ran. A page assignment opens that page; a contact assignment dials it. */
static bool fire_shortcut(hal_key_t key)
{
    const char *stub_title = ui_shortcut_stub_title(key);
    if (stub_title) {
        show_stub_title(stub_title);
        return true;
    }
    ui_screen_id_t pg = ui_shortcut_page_for(key);
    if (pg != UI_SCREEN_NONE) {
        open_page(pg);
        return true;
    }
    int contact = ui_shortcut_contact_for(key);
    if (contact >= 0) {
        open_call_stub(contact);
        return true;
    }
    return false;
}

bool ui_shell_fire_shortcut(hal_key_t key)
{
    return fire_shortcut(key);
}

bool ui_shell_fire_shortcut_check(hal_key_t key)
{
    return fire_shortcut_check(key);
}

/* ── The registry table ────────────────────────────────────────────── */
/* One row per screen, in the order the screens are built (chatlist first —
 * the menu's unread badge reads it). Every row is a pointer to the page's
 * own struct, defined by the page's module. */

const ui_page_t *ui_pages[UI_PAGE_COUNT] = {
    [UI_SCREEN_CHATLIST]      = &ui_page_chatlist,
    [UI_SCREEN_HOME]          = &ui_page_home,
    [UI_SCREEN_MENU]          = &ui_page_menu,
    [UI_SCREEN_DISPLAY]       = &ui_page_display,
    [UI_SCREEN_THEME]         = &ui_page_theme,
    [UI_SCREEN_FONT]          = &ui_page_font,
    [UI_SCREEN_FONT_DETAIL]   = &ui_page_fontdetail,
    [UI_SCREEN_SHORTCUTS]     = &ui_page_shortcuts,
    [UI_SCREEN_SHORTCUT_PICK] = &ui_page_shortcutpick,
    [UI_SCREEN_CALLHIST]      = &ui_page_callhist,
    [UI_SCREEN_CONTACTS]      = &ui_page_contacts,
    [UI_SCREEN_STUB]          = &ui_page_stub,
    [UI_SCREEN_LOCK]          = &ui_page_lock,
    /* The conversation page (#25/#45): the compose row sits above the
     * standard softkey strip (DELETE/BACK caps + the page's own centre
     * control), its own key hooks, and the backspace shoulder is the one
     * repeatable key on it. */
    [UI_SCREEN_CONV]          = &ui_page_conv,
    [UI_SCREEN_FIELD]         = &ui_page_field,
    /* The dial screen (#22): the shared editor in NUM mode as the number
     * line, the key hook owning digits / BACK / END, the rest the list's. */
    [UI_SCREEN_DIAL]          = &ui_page_dial,
    [UI_SCREEN_STORAGE]       = &ui_page_storage,
    [UI_SCREEN_MESSAGING_SETTINGS] = &ui_page_messaging_settings,
    [UI_SCREEN_MESSAGING_ABOUT]     = &ui_page_messaging_about,
    [UI_SCREEN_MESSAGING_GROUPS]    = &ui_page_messaging_groups,
    [UI_SCREEN_MESSAGING_CALLS]     = &ui_page_messaging_calls,
    /* Settings > Display > Wallpaper (stage 3): the selector. LEFT/RIGHT and
     * the two arrow chips reach `cycle`; OK commits through `activate`. */
    [UI_SCREEN_WALLPAPER]     = &ui_page_wallpaper,
    /* Settings > Display > Flavour text (stage 2): the draft editor. */
    [UI_SCREEN_FLAVOUR_TEXT]  = &ui_page_flavour,
    /* Settings > Wi-Fi: the scan list, and the password entry for the
     * network its row selected. */
    [UI_SCREEN_WIFI]          = &ui_page_wifi,
    [UI_SCREEN_WIFI_PASS]     = &ui_page_wifipass,
};

/* The table's length is the screen set: one row per screen, nothing else. */
const int ui_page_count = UI_PAGE_COUNT;

_Static_assert(UI_PAGE_COUNT == UI_SCREEN_COUNT,
               "UI_PAGE_COUNT must match the screen set");

/* Lookups — the ways a caller names a page. */
const ui_page_t *ui_page_for_screen(ui_screen_id_t screen)
{
    if (screen < 0 || screen >= UI_PAGE_COUNT) {
        return NULL;
    }
    return ui_pages[screen];
}

const ui_page_t *ui_page_by_name(const char *name)
{
    if (!name) {
        return NULL;
    }
    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        const ui_page_t *pg = ui_pages[i];
        if (pg && !strcmp(pg->name, name)) {
            return pg;
        }
    }
    return NULL;
}

/* Construct a page on demand and cache its root (item 3). Touching a row
 * binds one shared tap callback; the build is the only place the page
 * obtains its pool slot. */
static lv_obj_t *build_page(const ui_page_t *pg)
{
    if (!pg || !pg->build) {
        return NULL;
    }
    lv_obj_t *root = pg->build();
    if (!root) {
        printf("ui_shell: page '%s' failed to build\n", pg->name ? pg->name : "(null)");
        return NULL;
    }
    page_roots[pg->screen] = root;
    /* Touch on a row = select + activate (spec §1, issue #13): one shared
     * callback for every list page; the shell decides what activation
     * means. */
    if (pg->list) {
        list_page_t *p = pg->list();
        if (p) {
            ui_list_set_activate_cb(p, ui_shell_row_tap);
        }
    }
    return root;
}

/* Boot-time validation of the table's invariants (spec §16.3): every screen
 * is exactly one page, names and targets are unique, and no row is missing
 * a required callback. A broken table would make a page unreachable — fail
 * loudly at boot instead of on first show. */
static bool pages_selfcheck(void)
{
    for (int s = 0; s < UI_PAGE_COUNT; s++) {
        const ui_page_t *a = ui_pages[s];
        if (!a) {
            printf("ui_shell: screen %d has no page row\n", s);
            return false;
        }
        if (!a->name || !a->build || !a->keymap || !a->options) {
            printf("ui_shell: page '%s' is missing a required field\n", a->name ? a->name : "(null)");
            return false;
        }
        if (a->screen != (ui_screen_id_t)s) {
            printf("ui_shell: page '%s' is not the row for its own screen\n", a->name);
            return false;
        }
        if (a->kind == UI_PAGE_KIND_LIST && (!a->menu || !a->list)) {
            printf("ui_shell: LIST page '%s' is missing its menu or list\n", a->name);
            return false;
        }
        for (int j = 0; j < s; j++) {
            if (ui_pages[j] && !strcmp(ui_pages[j]->name, a->name)) {
                printf("ui_shell: page name '%s' used twice\n", a->name);
                return false;
            }
        }
    }
    return true;
}

void ui_shell_show_stub(const char *title)
{
    open_stub(title);
}

/* Open the page a target names: the registry row whose id matches (spec
 * §16.3); a target with no row is stub territory. Which settings row to land
 * on is the caller's business (see the activate callbacks), not a side effect
 * of whatever the main menu happens to have selected. */
static void open_page(ui_screen_id_t id)
{
    if (id == UI_SCREEN_NONE) {
        return;
    }
    const ui_page_t *pg = ui_page_for_screen(id);
    if (pg) {
        push_screen(pg->screen);
    }
}

/* ------------------------------------------------------------------ */
/* Options sidebar — the shell's half (spec §1: SHOULDER-L = options) */
/*                                                                    */
/* The panel, its row pool and its styling live in ui_sidebar.c; this  */
/* file owns what the panel cannot: executing the selected option's    */
/* ACTION (navigation, so it lives here) and the sidebar's key routing.*/
/* ------------------------------------------------------------------ */

/* Swipe intent: hand it to the visible page's own gesture callback (each
 * list page decides what a sideways swipe means — the chat list and the main
 * menu both cycle their category strip). */
static void page_swipe(int dir)
{
    if (ui_sidebar_is_open()) {
        return;
    }
    const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
    list_page_t *p = (pg && pg->list) ? pg->list() : NULL;
    if (!p || !lv_obj_is_visible(ui_list_root(p))) {
        return;
    }
    ui_list_gesture_cb cb = ui_list_page_gesture_cb(p);
    if (cb) {
        cb(p, dir);
    }
}

/* Vertical swipes (#24). A downward drag that STARTED on the status bar
 * pulls the quick-actions sheet down over whatever is on screen; an upward
 * drag while it is open puts it back. While locked nothing happens: a swipe
 * must not show system controls over the lock screen.
 *
 * The opening zone is the status bar's own strip, not "the top 40 px": the
 * content area begins at ui_status_h(), so a drag that starts on a list's
 * FIRST ROW is an ordinary scroll and must never pop a system panel over it
 * (a 50 px pull-down is how one scrolls back to the top of every list).
 *
 * HOME is the exception (#42 item 2): it has nothing that scrolls, so a
 * pull-down anywhere on it is unambiguously the sheet and its whole surface
 * is the strip. That is also what makes the gesture work where a thumb
 * actually lands — the status bar is 28 px of a 480 px panel. */
static bool in_pull_zone(int y0)
{
    return y0 < ui_status_h() || screen_stack[stack_top] == UI_SCREEN_HOME;
}
static void page_vswipe(int dir, int y0)
{
    if (is_locked()) {
        return;
    }
    if (ui_quick_is_open()) {
        if (dir < 0) {
            ui_quick_close();
    wp_timer_sync();
        }
        return;
    }
    if (dir > 0 && in_pull_zone(y0) && !ui_sidebar_is_open()) {
        ui_quick_open();
    wp_timer_sync();
    }
}

/* Execute option `idx`, then close. Navigation options push a screen, and
 * push_screen() closes the sidebar itself; in-place actions (the view
 * toggle) close it here. */
static void sidebar_execute(int idx)
{
    if (idx < 0 || idx >= ui_sidebar_count()) {
        return;
    }
    const opt_entry_t *o = ui_sidebar_opt(idx);
    if (!o) {
        return;
    }
    switch (o->action) {
    case OPT_ACTION_PAGE:
        if (o->stub_title) {
            show_stub_title(o->stub_title);   /* push_screen() closes */
            return;
        }
        open_page(o->target);      /* push_screen() closes the sidebar */
        return;                    /* navigation already closed it     */
    case OPT_ACTION_MAIN_MENU:
        push_screen(UI_SCREEN_MENU);   /* closes the sidebar */
        return;
    case OPT_ACTION_SETTINGS_CAT:      /* spec §14.13: settings live in the
                                         * menu's SETTINGS category — there
                                         * is no settings page to push */
        if (screen_stack[stack_top] != UI_SCREEN_MENU) {
            push_screen(UI_SCREEN_MENU);   /* closes the sidebar */
        } else {
            ui_sidebar_close();
    wp_timer_sync();
        }
        ui_mainmenu_select_cat(MAINMENU_CAT_SETTINGS);
        sync_strip();
        return;
    case OPT_ACTION_CMD:                /* Leg 3: an in-place command — the
                                         * page's own callback (the chat
                                         * view's reply/forward/expand) */
        if (o->fn) {
            o->fn();
        }
        break;                          /* the tail closes the sidebar */
    }
    ui_sidebar_close();   /* in-place action (view toggle): close after */
    wp_timer_sync();
    sync_strip();
}

/* The sidebar's own key routing while it is open (km_sidebar), plus the two
 * shell keys the pad keymap cannot express: BACK closes the overlay without
 * popping the page under it, MENU executes the selected option — the same
 * meanings ACT_GO_BACK / ACT_ACTIVATE carry everywhere else (#57 / F13). */
static void sidebar_on_key(hal_key_t key)
{
    action_t a = ui_keymap_action(ui_sidebar_keymap(), key);
    if (key == HAL_KEY_BACK) {
        a = ACT_GO_BACK;
    } else if (key == HAL_KEY_MENU) {
        a = ACT_ACTIVATE;
    }
    switch (a) {
    case ACT_MOVE_SEL_UP:   ui_sidebar_move(-1);  break;
    case ACT_MOVE_SEL_DOWN: ui_sidebar_move(1);   break;
    case ACT_ACTIVATE:      sidebar_execute(ui_sidebar_sel()); break;
    case ACT_OPEN_OPTIONS:  /* re-press closes */
    case ACT_GO_BACK:       /* back closes (does not pop the page) */
        ui_sidebar_close();
    wp_timer_sync();
        sync_strip();   /* the strip returns to the page's own */
        break;
    case ACT_GOTO_HOME:     go_home();   /* go_home() closes the sidebar */
        break;
    default:                break;
    }
}

/* ------------------------------------------------------------------ */
/* Screen manager (minimal stack)                                     */
/* ------------------------------------------------------------------ */

/* The content area is shared by every page, but a full-height page owns the
 * strip's height (no page is full-height since #45 — the conversation page
 * is a strip-sharing editor: the compose row sits ABOVE the standard
 * DELETE/BACK/mode caps). Both the screen switch and the settings relayout
 * pass come through here, so the two can never disagree about whether the
 * bar is drawn. */
static void fit_frame_to(const ui_page_t *pg)
{
    bool full = pg && pg->full_height;
    lv_obj_set_size(content_area, PANEL_W, full ? UI_CONTENT_FULL_H : CONTENT_H);
    if (!sk_bar) {
        return;
    }
    if (ui_softkey_h() > 0 && !full) {
        lv_obj_set_size(sk_bar, PANEL_W, ui_softkey_h());
        lv_obj_set_pos(sk_bar, 0, PANEL_H - ui_softkey_h());
        lv_obj_remove_flag(sk_bar, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(sk_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

#ifdef ESP_PLATFORM
static bool g_chatlist_dirty = false;
#endif

void ui_shell_show_screen(ui_screen_id_t id)
{
    /* Screens are not fields: the typing strip belongs to a page's own
     * on_show, so the pointer is cleared here. */
    g_typing_field = NULL;

    /* #14: the page that leaves the screen tears its own per-page state down
     * (a CONV draft and its capture timer must not outlive their page). */
    const ui_page_t *prev = ui_page_for_screen(g_shown_screen);
    if (prev && prev->on_hide && g_shown_screen != id) {
        prev->on_hide();
    }
    g_shown_screen = id;

    const ui_page_t *pg = ui_page_for_screen(id);
    const int backdrop = (pg && pg->kind == UI_PAGE_KIND_PREVIEW)
                            ? pg->backdrop : UI_SCREEN_NONE;

    /* Lazy page build (item 3): a page is constructed the first time it is
     * shown and cached; any preview backdrop builds first so it stays beneath
     * the preview in content_area's child order. */
    if (backdrop != UI_SCREEN_NONE && !page_roots[backdrop]) {
        build_page(ui_page_for_screen((ui_screen_id_t)backdrop));
    }
    if (pg && !page_roots[pg->screen]) {
        build_page(pg);
    }
#ifdef ESP_PLATFORM
    if (id == UI_SCREEN_CHATLIST && g_chatlist_dirty) {
        g_chatlist_dirty = false;
        ui_messaging_refresh();
    }
#endif

    /* Hide every page root, show the one for `id` — a loop over the page
     * registry (spec §16.3), not a switch. A screen with no row shows
     * nothing (only possible for ids outside the harness). */
    for (int s = 0; s < UI_PAGE_COUNT; s++) {
        if (page_roots[s] && s != backdrop) {
            lv_obj_add_flag(page_roots[s], LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (pg && page_roots[pg->screen]) {
        lv_obj_remove_flag(page_roots[pg->screen], LV_OBJ_FLAG_HIDDEN);
    }
    fit_frame_to(pg);
    if (pg && pg->relayout) {
        pg->relayout();   /* a full-height page sizes itself to the frame */
    }
    if (pg && pg->on_show) {
        pg->on_show();
    }

    /* The strip follows the page (spec §12.2): caps now; the page may
     * claim the field and replace them in on_show. */
    sync_strip();
    wp_timer_sync();
}

void ui_shell_typing_sync(ui_field_t *field)
{
    /* A focused field claims the strip; anything else hands it back. */
    g_typing_field = (field && ui_field_focused(field)) ? field : NULL;
    if (g_typing_field) {
        ui_field_set_lang_cb(g_typing_field, shell_lang_cb, NULL);
    }
    sync_strip();
}

/* What a completed key press means (ui_input.c measures it and hands the
 * duration here — spec §2: held presses = custom actions). A digit with a
 * shortcut assignment fires it on a HOLD (#23); an unassigned hold behaves
 * exactly as before.
 *
 * KEY_UP intent, in order: the lock gate first (spec §1: while LOCKED only
 * the keypad unlocks — every other key and every long press is inert), then
 * the shortcut hold, then the ordinary short press.
 *
 * §14.8: may this key start repeating right now? UP/DOWN only, never while
 * locked (the lock gate owns that state), and never for an arrow ASSIGNED a
 * shortcut on HOME — there the assignment takes over that arrow (#23:
 * navigation is what an arrow does, so a binding replaces it). */
static bool can_repeat_key(hal_key_t key)
{
    if (is_locked()) {
        return false;
    }
    /* The quick-actions sheet is modal (#24): while it is open it decides,
     * and only its sliders repeat. */
    if (ui_quick_is_open()) {
        return ui_quick_repeatable(key);
    }
    /* A page may declare its own repeatable keys (#25: the backspace
     * shoulder). It wins over the scroll default and keeps working while an
     * explicit shortcut assignment exists — the page asked for the hold. */
    const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
    if (pg && pg->repeatable && pg->repeatable(key)) {
        return true;
    }
    if (key != HAL_KEY_UP && key != HAL_KEY_DOWN) {
        return false;
    }
    /* On HOME an assigned arrow fires instead of navigating (#23); on every
     * other page the arrows keep their meaning, so they still repeat there. */
    if (screen_stack[stack_top] == UI_SCREEN_HOME && fire_shortcut_check(key)) {
        return false;
    }
    return true;
}

/* §14.8: the repeat step — exactly what a short press of the key would do:
 * the shell's normal dispatch (the sidebar while it is open, this page's
 * keymap otherwise). A key the page declared repeatable goes back through
 * its own raw-key hook, so a page keeps ONE key handler. */
static void on_key_step(hal_key_t key)
{
    if (ui_quick_is_open()) {   /* #24: a slider's gentle acceleration */
        ui_quick_key(key, UI_KEY_REPEAT_START_MS, lv_tick_get());
        return;
    }
    const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
    if (!ui_sidebar_is_open() && pg && pg->key &&
        pg->key(key, UI_KEY_REPEAT_START_MS, lv_tick_get())) {
        return;
    }
    on_key(key);
}

/* A key went DOWN. Only pages that own a press-sensitive control see this
 * (#25: hold to record, double-press to lock); everything else starts its
 * work on the release, as before. The lock gate and the sidebar keep the
 * whole pad, so they are checked first. */
static void on_key_down(hal_key_t key)
{
    if (is_locked() || ui_sidebar_is_open() || ui_quick_is_open()) {
        return;
    }
    const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
    if (pg && pg->key_down) {
        pg->key_down(key, lv_tick_get());
    }
}

static void on_key_released(hal_key_t key, uint32_t held_ms)
{
    if (is_locked()) {
        if (ui_keymap_action(ui_leaf_lock_keymap(), key) == ACT_UNLOCK) {
            unlock_home();
        }
        return;
    }
    if (ui_input_fired_on_down(key)) {
        return;   /* §14.8: its step already ran on the press */
    }
    /* The quick-actions sheet, when open, is modal (#24): it owns every key. */
    if (ui_quick_is_open()) {
        ui_quick_key(key, held_ms, lv_tick_get());
        /* #57 / F13: this key may have just dismissed the sheet and handed the
         * pad back to HOME — re-arm the wallpaper loop the sheet's presence
         * stopped, or it stays frozen until HOME is re-entered. */
        wp_timer_sync();
        return;
    }
    /* A page that owns a live text field sees raw keys first (P1b, #34):
     * digits, 0, 1, *, #, OK, arrows and BACK-as-backspace. Held time goes
     * with it so hold-# can mean "spell this word". The sidebar, when open,
     * keeps the pad (its own rows are the target then). */
    if (!ui_sidebar_is_open()) {
        const ui_page_t *pg = ui_page_for_screen(screen_stack[stack_top]);
        if (pg && pg->key && pg->key(key, held_ms, lv_tick_get())) {
            return;
        }
    }
    /* A held shortcut never fires through an open sidebar (#57 / F13): its own
     * rows are the target then, so a hold must not navigate away from under
     * it (the two checks around this one already guard it). */
    if (!ui_sidebar_is_open() && held_ms >= UI_LONG_PRESS_MS &&
        fire_shortcut(key)) {
        /* configured long press (#23): the custom action already ran */
    } else if (key == HAL_KEY_DIGIT_0 && !ui_sidebar_is_open()) {
        /* #24 / #42: `0` opens the quick-actions sheet wherever it is not a
         * space — on every screen EXCEPT HOME (#46: `0` is a dial digit there,
         * consumed by page_home_key above), tap or hold. A configured
         * shortcut still wins (it went first), and a page whose pad types a
         * character (a focused field, the dial) consumed the key above — there
         * `0` stays a space. A field that exists but is not focused does not
         * count as typing: ui_messaging hands the unfocused `0` back for
         * exactly this branch. */
        ui_quick_open();
    wp_timer_sync();
    } else {
        on_key(key);     /* short press, or unconfigured key         */
    }
}

static void on_key(hal_key_t key)
{
    /* The open sidebar owns BACK and MENU before the shell's own keys get
     * them (#57 / F13): BACK closes the overlay instead of popping the page
     * beneath it — and on HOME instead of opening Quick Actions on top of
     * the still-open sidebar — and MENU executes the overlay's selection
     * instead of activating the page it covers. */
    if (ui_sidebar_is_open() &&
        (key == HAL_KEY_BACK || key == HAL_KEY_MENU)) {
        sidebar_on_key(key);
        return;
    }

    /* BACK on an editor page is owned by the page's own key hook (the
     * funnel above): the shell must not mutate its field — a mutation
     * here would bypass the page's after_edit() and leave the rows, call
     * target and box stale (audit M4-R3). Reaching this switch means the
     * page declined the key: empty editor, so BACK pops the page. */

    /* Keys that exist only on the desktop (no such control on the T9 body):
     * they act directly instead of going through a page keymap. */
    switch (key) {
    case HAL_KEY_HOME: do_action(ACT_GOTO_HOME, key); return;
    case HAL_KEY_BACK: do_action(ACT_GO_BACK, key);   return;
    case HAL_KEY_MENU: do_action(ACT_ACTIVATE, key);  return;
    case HAL_KEY_POWER:
    case HAL_KEY_VOLUME_UP:
    case HAL_KEY_VOLUME_DOWN:
        /* Reserved: power menu / sleep, volume. */
        return;
    default:
        break;
    }

    /* Lock state machine (spec §1): a first END on HOME arms; a second
     * END locks. Any other key disarms, so locking needs two ENDs in a
     * row on HOME. (While LOCKED the input path never reaches here —
     * see run_iteration's KEY_UP gate.) */
    if (key == HAL_KEY_END && !ui_sidebar_is_open() &&
        screen_stack[stack_top] == UI_SCREEN_HOME) {
        if (end_armed) {
            do_lock();
            return;
        }
        end_armed = true;   /* first END on HOME: already home — arm only */
        return;
    }
    end_armed = false;

    /* The options sidebar intercepts every pad key while open: its own
     * contextual keymap decides (re-press/back close, END closes + home,
     * CENTER executes, UP/DOWN move). Everything else is a contextual pad
     * key: ask this page's keymap. */
    if (ui_sidebar_is_open()) {
        sidebar_on_key(key);
    } else {
        do_action(ui_keymap_action(page_keymap(), key), key);
    }

    /* An END that lands us on HOME arms the lock: spec §1's "END ×2 =
     * lock" must hold from any page, not only when already standing on
     * HOME (the first press is the one that brought us here). */
    if (key == HAL_KEY_END && screen_stack[stack_top] == UI_SCREEN_HOME)
        end_armed = true;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/* The tick source and the face source are the port's (ui_port.h): a monotonic
 * clock and a filesystem path are simulator things, not UI things. */

/* Primary face loader: a missing TTF falls back to the built-in Montserrat
 * face so the simulator still starts on a tree without the assets. */
/* Host-test seam (audit B2): force every ui_port_font() call to fail,
 * exercising the missing-asset fallback path. Never set on the device. */
static bool g_test_font_fail = false;

/* Mutable shallow copies of const baked descriptors (font_baked.h):
 * chain_fallbacks() writes `fallback` on the returned lv_font_t, so we never
 * mutate flash rodata and never allocate on the heap. */
#define BAKED_COPY_MAX 16
static struct {
    const lv_font_t *src;
    lv_font_t        copy;
} g_baked_copies[BAKED_COPY_MAX];
static int g_baked_copy_n = 0;

static lv_font_t *baked_copy_for(const char *name, int px)
{
    const lv_font_t *src = ui_baked_font_find(name, px);
    if (!src) return NULL;
    for (int i = 0; i < g_baked_copy_n; i++) {
        if (g_baked_copies[i].src == src) {
            return &g_baked_copies[i].copy;
        }
    }
    if (g_baked_copy_n >= BAKED_COPY_MAX) return NULL;
    int i = g_baked_copy_n++;
    g_baked_copies[i].src  = src;
    g_baked_copies[i].copy = *src;
    return &g_baked_copies[i].copy;
}

static bool is_baked_copy(const lv_font_t *f)
{
    for (int i = 0; i < g_baked_copy_n; i++) {
        if (&g_baked_copies[i].copy == f) return true;
    }
    return false;
}

static lv_font_t *load_font(const char *name, int px, const lv_font_t *fallback)
{
    if (g_test_font_fail) {
        printf("ui_shell: font %s (%d px) missing, using built-in fallback\n",
               name, px);
        return (lv_font_t *)fallback;
    }
    lv_font_t *baked = baked_copy_for(name, px);
    if (baked) {
        return baked;
    }
    lv_font_t *f = ui_port_font(name, px);
    if (!f) {
        printf("ui_shell: font %s (%d px) missing, using built-in fallback\n",
               name, px);
        return (lv_font_t *)fallback;
    }
    return f;
}

/* Data-script fallback chain (ui-architecture.md §5): one Hebrew and one
 * emoji face per TEXT SIZE. LVGL resolves a glyph at the face's own size, so
 * a single 24 px Hebrew face cannot serve a 13 px label; this table loads
 * each size once and shares it between the faces of that size. Only code
 * points the primary face reports missing ever reach these. */
#define FB_MAX 8
static struct {
    int        px;
    lv_font_t *hebrew;
    lv_font_t *emoji;
} g_fb[FB_MAX];
static int g_fb_n = 0;

static lv_font_t *fallback_face(int px, bool emoji)
{
    for (int i = 0; i < g_fb_n; i++) {
        if (g_fb[i].px == px) {
            return emoji ? g_fb[i].emoji : g_fb[i].hebrew;
        }
    }
    if (g_fb_n >= FB_MAX) {
        return NULL;
    }
    int i = g_fb_n++;
    g_fb[i].px = px;
    g_fb[i].hebrew = baked_copy_for(UI_FONT_HEBREW_FILE, px);
    if (!g_fb[i].hebrew) {
        g_fb[i].hebrew = ui_port_font(UI_FONT_HEBREW_FILE, px);
    }
    g_fb[i].emoji  = ui_port_font(UI_FONT_EMOJI_FILE, px);
    if (!g_fb[i].hebrew && !g_fb[i].emoji) {
        printf("ui_shell: no fallback faces at %d px\n", px);
    }
    return emoji ? g_fb[i].emoji : g_fb[i].hebrew;
}

/* Hebrew/emoji data-script fallback faces: up to FB_MAX entries x 2 scripts,
 * never evicted. Counted in ui_shell_font_cache_live() so the Phase 0 gate
 * sees the full live tiny_ttf count (audit B2 / M6). */
static int font_fallback_live(void)
{
    int n = 0;
    for (int i = 0; i < g_fb_n; i++) {
        if (g_fb[i].hebrew && !is_baked_copy(g_fb[i].hebrew)) n++;
        if (g_fb[i].emoji  && !is_baked_copy(g_fb[i].emoji))  n++;
    }
    return n;
}

/* Attach the chain to a primary face. `builtin` is the Montserrat pointer
 * load_font() may have returned; it lives in rodata and must never be
 * written to, so a missing TTF simply leaves that face unchained. */
static void chain_fallbacks(lv_font_t *base, const lv_font_t *builtin, int px)
{
    if (!base || base == builtin) {
        return;
    }
    lv_font_t *hebrew = fallback_face(px, false);
    lv_font_t *emoji  = fallback_face(px, true);
    if (hebrew && emoji) {
        hebrew->fallback = emoji;   /* outer fallback: emoji anywhere */
    }
    lv_font_t *outer = hebrew ? hebrew : emoji;
    if (outer) {
        ((lv_font_t *)base)->fallback = outer;
    }
}

/* ------------------------------------------------------------------ */
/* Appearance pass: fonts by role, then restyle every built object     */
/* ------------------------------------------------------------------ */

/* One font object per (face, size) actually asked for. tiny_ttf holds a
 * glyph cache per object, so re-creating on every press would churn; the
 * cache makes cycling back free. The pref ladders have 6 entries per role,
 * three roles, five faces — a long test session converges well inside this
 * bound, and the S3 build ships the default faces only until Settings moves
 * them. */
/* 8-slot LRU (roadmap §4 item 5 / issue #16): 5 faces x 6 sizes x 3 roles
 * is ~90 combinations, but at any instant only a handful are live. Faces
 * currently bound to the three role globals or the current soft-key face
 * are never evicted. The baked Pixelify 16 face is a static descriptor,
 * never cached. */
#define FONT_CACHE_MAX 8
static struct {
    lv_font_t *font;
    uint8_t    face;
    uint8_t    px;
    uint8_t    heap;   /* 1 = allocated by ui_port_font: evictable via tiny_ttf */
    uint32_t   last_used_seq;
} g_font_cache[FONT_CACHE_MAX];
static int g_font_cache_n = 0;
static uint32_t g_font_cache_seq = 0;

/* The bound soft-key face, recorded by softkey_face() itself — compared here
 * rather than resolving it, because resolving re-enters role_face() -> the
 * cache -> font_cache_evict() (a recursion if the cache is full). */
static lv_font_t *g_bound_softkey;

/* How many faces font_cache_evict() has actually destroyed (a cache slot
 * has been recycled). The host test asserts the eviction cycle ran — a
 * vacuous no-op evict would otherwise pass silently. */
static uint32_t g_font_evict_count = 0;

/* A face is "bound" when it backs the three role faces, the baked subtext
 * descriptor, or the soft-key face right now — none of those is evictable. */
static bool font_is_bound(const lv_font_t *f)
{
    if (f == (const lv_font_t *)f_title) return true;
    if (f == (const lv_font_t *)f_body_l) return true;
    if (f == (const lv_font_t *)f_body_m) return true;
    if (f == (const lv_font_t *)&body_m_copy) return true;
    if (f == (const lv_font_t *)g_bound_softkey) return true;
    return false;
}

static void font_cache_evict(void)
{
    int victim = -1;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < g_font_cache_n; i++) {
        if (font_is_bound(g_font_cache[i].font)) continue;
        uint32_t seq = g_font_cache[i].last_used_seq;
        if (seq < oldest) { oldest = seq; victim = i; }
    }
    if (victim < 0) return;      /* everything is bound: leave the slot in place */
    g_font_evict_count++;
    lv_font_t *dead = g_font_cache[victim].font;
    /* Audit B2: eviction must only ever see heap TTF faces. Builtins are
     * never inserted (role_face), so reaching this line with a static
     * descriptor is a hard bug, not a recoverable state. */
    if (!g_font_cache[victim].heap || dead == &body_m_copy) {
        fprintf(stderr, "ui_shell: font cache evict: static face %p reached "
                "eviction — bug\n", (const void *)dead);
        abort();
    }
    g_font_cache[victim] = g_font_cache[--g_font_cache_n];
    /* The dead face is a tiny_ttf allocation: free it. (The baked
     * Pixelify descriptor is never in the cache.) */
    lv_tiny_ttf_destroy(dead);
}

/* Live font faces, for the host test (test_mem_budget_and_font_lru): the
 * 8-slot LRU plus the Hebrew/emoji fallback table (audit B2 / M6). */
int ui_shell_font_cache_live(void)
{
    return g_font_cache_n + font_fallback_live();
}

/* How many faces font_cache_evict() destroyed so far (host-test seam). */
uint32_t ui_shell_font_evict_count(void)
{
    return g_font_evict_count;
}

/* How many pages have been constructed so far (the Phase 1 lazy-build
 * accessor): the boot path owns CHATLIST + HOME; everything else builds on
 * first show. */
int ui_shell_built_page_count(void)
{
    int n = 0;
    for (int s = 0; s < UI_PAGE_COUNT; s++) {
        if (page_roots[s]) {
            n++;
        }
    }
    return n;
}

static const lv_font_t *role_builtin(ui_font_role_t role)
{
    switch (role) {
    case UI_FONT_HEADER:  return &lv_font_montserrat_20;
    case UI_FONT_TEXT:    return &lv_font_montserrat_18;
    case UI_FONT_SUBTEXT: return &lv_font_montserrat_14;
    default:              return &lv_font_montserrat_14;
    }
}

/* Resolve (face, px) to a chained, cached face. The baked Pixelify 16 is
 * the shipped subtext face and must stay pixel-exact, so that one size uses
 * the descriptor; every other size loads the static TTF. */
static lv_font_t *role_face(ui_font_role_t role, uint8_t face, uint8_t px)
{
    for (int i = 0; i < g_font_cache_n; i++) {
        if (g_font_cache[i].face == face && g_font_cache[i].px == px) {
            g_font_cache[i].last_used_seq = ++g_font_cache_seq;
            return g_font_cache[i].font;
        }
    }

    lv_font_t *f = NULL;
    if (face == UI_FACE_PIXELIFY && px == UI_FONT_BODY_M_PX) {
        f = &body_m_copy;   /* baked 8bpp descriptor, shared bitmaps */
    } else {
        const char *file = ui_face_file((ui_face_t)face);
        if (file) {
            f = load_font(file, px, role_builtin(role));
        }
    }
    if (!f) {
        return NULL;
    }

    /* Only heap-loaded TTF faces may enter the LRU cache. Anything else —
     * baked bitmap descriptors (shared .rodata bitmaps) or the Montserrat
     * fallback load_font() returns when the TTF is missing — lives in static
     * memory and must never reach font_cache_evict(), which calls
     * lv_tiny_ttf_destroy() on it (audit B2). */
    bool heap_face = (f != &body_m_copy && !is_baked_copy(f) &&
                      f != (const lv_font_t *)role_builtin(role));
    if (is_baked_copy(f)) {
        chain_fallbacks(f, role_builtin(role), px);
    }
    if (!heap_face) {
        return f;
    }
    chain_fallbacks(f, role_builtin(role), px);

    if (g_font_cache_n >= FONT_CACHE_MAX) {
        font_cache_evict();
        if (g_font_cache_n >= FONT_CACHE_MAX) {
            /* Everything in the cache is bound — nothing is evictable. */
            printf("ui_shell: font cache full (%d) — face %s %d px not cached\n",
                   FONT_CACHE_MAX, ui_face_short((ui_face_t)face), px);
            return f;
        }
    }
    g_font_cache[g_font_cache_n].font = f;
    g_font_cache[g_font_cache_n].face = face;
    g_font_cache[g_font_cache_n].px   = px;
    g_font_cache[g_font_cache_n].heap = 1;
    g_font_cache[g_font_cache_n].last_used_seq = ++g_font_cache_seq;
    g_font_cache_n++;
    return f;
}

/* Point the three role faces at the current preferences. Cheap when nothing
 * changed: the cache answers immediately. */
static void sync_role_fonts(void)
{
    static uint8_t have_face[UI_FONT_ROLE_COUNT] = { 0xFF, 0xFF, 0xFF };
    static uint8_t have_px[UI_FONT_ROLE_COUNT] = { 0, 0, 0 };

    for (int r = 0; r < UI_FONT_ROLE_COUNT; r++) {
        ui_font_pref_t p = ui_font_pref((ui_font_role_t)r);
        if (have_face[r] == p.face && have_px[r] == p.px) {
            continue;   /* already resolved */
        }
        lv_font_t *f = role_face((ui_font_role_t)r, p.face, p.px);
        if (!f) {
            printf("ui_shell: face %s %d px unavailable — keeping the old "
                   "face for role %s\n", ui_face_short((ui_face_t)p.face),
                   p.px, ui_font_role_name((ui_font_role_t)r));
            continue;
        }
        have_face[r] = p.face;
        have_px[r]   = p.px;
    }
    f_title  = role_face(UI_FONT_HEADER,  ui_font_pref(UI_FONT_HEADER).face,
                         ui_font_pref(UI_FONT_HEADER).px);
    f_body_l = role_face(UI_FONT_TEXT,    ui_font_pref(UI_FONT_TEXT).face,
                         ui_font_pref(UI_FONT_TEXT).px);
    f_body_m = role_face(UI_FONT_SUBTEXT, ui_font_pref(UI_FONT_SUBTEXT).face,
                         ui_font_pref(UI_FONT_SUBTEXT).px);
    if (!f_title)  { f_title  = (lv_font_t *)role_builtin(UI_FONT_HEADER); }
    if (!f_body_l) { f_body_l = (lv_font_t *)role_builtin(UI_FONT_TEXT); }
    if (!f_body_m) { f_body_m = (lv_font_t *)role_builtin(UI_FONT_SUBTEXT); }
}

/* THE apply pass (ui_theme.h): resolve the role faces, then make every built
 * object wear the current palette + faces. Called by ui_theme_set() and
 * ui_font_pref_next(), so a theme change and a font change take the same
 * road. Everything here is UI-thread only, like every style call. */
static void appearance_apply(void);

/* Appearance API (declared in ui_theme.h): the shell owns the font objects. */
lv_font_t *ui_font_chrome(void)   { return f_chrome; }
lv_font_t *ui_font_chrome_s(void) { return f_chrome_s; }
lv_font_t *ui_font_title(void)    { return f_title; }
lv_font_t *ui_font_body_l(void)   { return f_body_l; }
lv_font_t *ui_font_body_m(void)   { return f_body_m; }

/* Role -> face, for renderers that preview a level (the Font page rows). */
lv_font_t *ui_font_of(ui_font_role_t role)
{
    switch (role) {
    case UI_FONT_HEADER:  return f_title;
    case UI_FONT_SUBTEXT: return f_body_m;
    case UI_FONT_TEXT:
    default:              return f_body_l;
    }
}
/* The HEADERS face at the cap's own size: the bar follows the chosen family
 * without needing to grow. The size is the bar's, but a narrow panel's caps
 * are narrower than the word OPTIONS — so the size steps down just enough
 * to keep every cap label inside its box (issue #14). Falls back to the
 * chrome face if the face cannot be loaded at that size. */
static lv_font_t *softkey_face(void)
{
    ui_font_pref_t p = ui_font_pref(UI_FONT_HEADER);
    int px = UI_FONT_CHROME_PX;
    int fit = (UI_SK_CAP_W - 10) / 4;   /* "OPTIONS": 7 glyphs + inset */
    if (fit < px) {
        px = fit > 8 ? fit : 8;
    }
    lv_font_t *f = role_face(UI_FONT_HEADER, p.face, px);
    g_bound_softkey = f ? f : f_chrome;
    return g_bound_softkey;
}

lv_font_t *ui_font_icon(void)     { return f_icon; }
lv_font_t *ui_font_icon_l(void)   { return f_icon_l; }
lv_font_t *ui_font_icon_s(void)   { return f_icon_s; }

/* The one refresh window per frame: LVGL's own display refresh timer,
 * re-pointed here (see ui_shell_init). The timer fires per its original
 * period (and self-pauses like the stock callback); the window opens and
 * closes around exactly the draw. Input and timer dispatch never enter it. */
static void ui_shell_refr_cb(lv_timer_t *t)
{
    dp_mem_enter_render();
    lv_display_refr_timer(t);
    dp_mem_exit_render();
}

int ui_shell_init(void)
{
    /* The port owns lv_init, the tick source, the display and its draw buffer
     * (ui_port.h); this file owns the frame. */
    if (ui_port_init() != 0) {
        return -1;
    }

    hal_display_info_t info;
    hal_display_info(&info);
    if (info.width != PANEL_W || info.height != PANEL_H) {
        printf("ui_shell: panel %ux%u, expected %dx%d\n", info.width, info.height,
               PANEL_W, PANEL_H);
    }

    /* Re-point the display's own refresh timer at the bracketed driver:
     * the timer's period and self-pause/resume rhythm are untouched, only
     * the callback running the actual draw is wrapped in the render window.
     * Everything else in the frame loop — indev read timer, app periodic
     * timers, touch/input callbacks — still dispatches unbracketed and
     * counts as app. */
    lv_timer_set_cb(lv_display_get_refr_timer(ui_port_display()),
                    ui_shell_refr_cb);

    ui_input_attach_indev();
    /* ui_input.c owns the event queue and the gesture state; this file owns
     * what each intent means (lock gate, long press, page swipe). */
    ui_input_set_cbs(on_key_released, page_swipe);
    /* Vertical drags are their own intent (#24: the quick-actions sheet). */
    ui_input_set_vswipe_cb(page_vswipe);
    /* Press-sensitive pages (#25): the DOWN half of the same key path. */
    ui_input_set_down_cb(on_key_down);
    /* §14.8: held-down UP/DOWN accelerates through long lists. */
    ui_input_set_repeat_cbs(can_repeat_key, on_key_step);
    /* Snappier touch sampling than the 16 ms default: drags register in
     * fewer frames (and the harness's --swipe stays deterministic). */

    /* Palette from the theme layer; fonts loaded here on the UI thread (the
     * tiny_ttf glyph cache must be created in this LVGL context). The SIZES
     * are design tokens in ui_theme.h: changing one there resizes that face
     * everywhere ("make all fonts bigger" = one edit). */
    ui_theme_init();
    if (g_startup_theme_set) {
        ui_theme_set(g_startup_theme);
    }

    /* Chrome + icons are FIXED faces (furniture, not text): they are not in
     * the three adjustable roles. */
    f_chrome   = load_font("Silkscreen-Regular.ttf", UI_FONT_CHROME_PX, &lv_font_montserrat_14);
    /* Chain Hebrew/emoji fallbacks onto f_chrome so the status-bar mode
     * readout ("עב/T9") renders Hebrew glyphs cleanly on glass. Shares the
     * existing UI_FONT_CHROME_PX fallback entry already loaded by softkey_face(). */
    chain_fallbacks(f_chrome, &lv_font_montserrat_14, UI_FONT_CHROME_PX);
    f_chrome_s = load_font("Silkscreen-Regular.ttf", UI_FONT_CHROME_S_PX, &lv_font_montserrat_12);
    f_icon     = load_font("FA-Solid.ttf", UI_FONT_ICON_PX, &lv_font_montserrat_16);
    f_icon_l   = load_font("FA-Solid.ttf", UI_FONT_ICON_L_PX, &lv_font_montserrat_20);
    f_icon_s   = load_font("FA-Solid.ttf", UI_FONT_ICON_S_PX, &lv_font_montserrat_12);

    /* The three adjustable roles (HEADER / TEXT / SUBTEXT) come from the
     * font preferences. Their shipped defaults — Silkscreen 24, VT323 24,
     * baked Pixelify 16 — are the faces every golden frame was shot with.
     * The baked Pixelify descriptor is const rodata, so chain_fallbacks()
     * gets a mutable shallow copy: only `fallback` is ever written, the
     * bitmaps stay shared. */
    body_m_copy = lv_font_pixelify_m;
    /* The baked descriptor gets its data-script chain once here; role_face()
     * hands the same copy back for "Pixelify 16" and never re-chains it. */
    chain_fallbacks(&body_m_copy, &lv_font_montserrat_14, UI_FONT_BODY_M_PX);
    sync_role_fonts();

    /* Hebrew/emoji fall behind every TEXT face. ui_text_set() picks each data
     * string's base direction; the chain decides which face supplies a glyph
     * the primary pixel face does not have. (The three role faces got their
     * chain inside role_face().)
     *
     * The furniture faces are deliberately NOT chained (#40 item 3): an icon
     * label only ever carries a Font Awesome codepoint and a chrome label only
     * ever ASCII plus the middle dot, so no glyph can ever miss and reach a
     * fallback. Chaining them cost four tiny_ttf instances that existed only
     * for the icon sizes (22 and 26 px, never a text size) and three 128-entry
     * LRU caches each — allocated at create, never filled. Dropping the chain
     * also stops fa-solid label lookups from walking into the Hebrew face.
     * If a chrome string ever needs a non-Silkscreen character, add it to
     * Silkscreen (a build-time subset) rather than resurrecting the chain. */

    /* Every colour/font change from here on goes through this one pass. */
    ui_appearance_on_apply(appearance_apply);

    /* The stable frame: pinned chrome + a content area that swaps screens. */
    lv_obj_t *root = lv_scr_act();
    scr_root = root;
    lv_obj_set_size(root, PANEL_W, PANEL_H);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(root, C_GROUND, 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(root, 0, 0);

    build_status_bar(root);

    content_area = lv_obj_create(root);
    lv_obj_set_size(content_area, PANEL_W, CONTENT_H);
    lv_obj_set_pos(content_area, 0, CONTENT_Y);
    lv_obj_remove_flag(content_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(content_area, C_GROUND, 0);
    lv_obj_set_style_bg_opa(content_area, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(content_area, 0, 0);

    /* Lazy page build (item 3): only the boot path is eager — the chat
     * list feeds HOME's unread badge, so it goes first; everything else
     * builds on first show, inside ui_shell_show_screen(). A page that
     * fails to build is reported at build time (here or on first show),
     * not discovered by a crash. */
    if (!pages_selfcheck()) {
        return -1;
    }
    {
        const ui_page_t *boot = ui_pages[UI_SCREEN_CHATLIST];
        if (boot) {
            page_roots[UI_SCREEN_CHATLIST] = build_page(boot);
        }
        boot = ui_pages[UI_SCREEN_HOME];
        if (boot) {
            page_roots[UI_SCREEN_HOME] = build_page(boot);
        }
        if (!page_roots[UI_SCREEN_CHATLIST] || !page_roots[UI_SCREEN_HOME]) {
            printf("ui_shell: boot page failed to build\n");
            return -1;
        }
    }

    /* The sidebar is created last so it draws above the content screens. */
    ui_sidebar_build(scr_root);
    ui_sidebar_set_activate_cb(sidebar_execute);

    build_softkey_bar(root);

    /* The quick-actions sheet (#24) is the LAST child: it covers the whole
     * panel, both bars included, and nothing draws over it. */
    ui_quick_build(root);

    /* F5c's quota toast: built above even the quick sheet — a memory-limit
     * close must be seen wherever the user is. One styled label, hidden;
     * the one-shot timer hides it 2.5 s after the last toast. */
    toast_lbl = lv_label_create(root);
    lv_obj_set_style_bg_color(toast_lbl, C_SURFACE, 0);
    lv_obj_set_style_bg_opa(toast_lbl, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(toast_lbl, 6, 0);
    lv_obj_set_style_border_width(toast_lbl, 1, 0);
    lv_obj_set_style_border_color(toast_lbl, C_BORDER, 0);
    lv_obj_set_style_pad_all(toast_lbl, 8, 0);
    lv_obj_set_style_text_font(toast_lbl, f_body_m, 0);
    lv_obj_set_style_text_color(toast_lbl, C_TEXT, 0);
    lv_label_set_long_mode(toast_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(toast_lbl, PANEL_W - 40);
    lv_obj_set_style_text_align(toast_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(toast_lbl, LV_ALIGN_BOTTOM_MID, 0, -12);
    lv_label_set_text_static(toast_lbl, "");
    lv_obj_add_flag(toast_lbl, LV_OBJ_FLAG_HIDDEN);
    toast_timer = lv_timer_create(toast_hide_cb, 2500, NULL);
    lv_timer_pause(toast_timer);

    lv_timer_create(clock_tick_cb, 1000, NULL);

    /* The app kernel (F4): up before the first frame, so the first tick can
     * deliver I/O completions and an exclusive-mode launch is never late.
     * Idempotent; the hooks let the kernel hand a screen back on exit. */
    if (dp_kernel_init() != 0) {
        printf("ui_shell: app kernel failed to init\n");
        return -1;
    }
    dp_kernel_set_hooks(&g_kernel_hooks);
    /* F5c: the page cache's cap refusals name their app through the same
     * record-and-defer path as the kernel's arena/SRAM quotas. */
    dp_page_cache_set_violation_cb(on_page_violation);

    ui_shell_show_screen(UI_SCREEN_HOME);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Appearance + layout passes (the shell owns both)                    */
/* ------------------------------------------------------------------ */

/* The frame around the content: root, status bar, soft-key bar. */
static void restyle_frame(void)
{
    lv_obj_set_style_bg_color(scr_root, C_GROUND, 0);
    lv_obj_set_style_bg_color(content_area, C_GROUND, 0);
    ui_status_bar_restyle();
    if (sk_bar) {
        lv_obj_set_style_bg_color(sk_bar, C_GROUND, 0);
        for (int i = 0; i < 3; i++) {
            if (!sk_cap[i]) {
                continue;
            }
            lv_obj_set_style_bg_color(sk_cap[i], C_GROUND, 0);
            lv_obj_set_style_border_color(sk_cap[i], C_BORDER, 0);
            lv_obj_set_style_text_color(sk_lbl[i], C_TEXT, 0);
            lv_obj_set_style_text_font(sk_lbl[i], softkey_face(), 0);
        }
        /* The typing bar's two halves wear the same family + palette. */
        for (int i = 0; i < 2; i++) {
            if (!sk_t_box[i]) {
                continue;
            }
            lv_obj_set_style_bg_color(sk_t_box[i], C_GROUND, 0);
            lv_obj_set_style_border_color(sk_t_box[i], C_BORDER, 0);
            lv_obj_set_style_text_color(sk_t_lbl[i],
                                        i == 0 ? C_ACCENT : C_TEXT, 0);
            lv_obj_set_style_text_font(sk_t_lbl[i], softkey_face(), 0);
        }
    }
}

/* ui_theme.h: the ONE apply pass. Resolve the role faces first (a font
 * change needs the new pointers before anything draws), then re-wear the
 * palette + faces: frame, every built list page, the sidebar, HOME and both
 * leaf screens. No page tree is rebuilt and the nav stack is untouched. */
static void appearance_apply(void)
{
    sync_role_fonts();

    restyle_frame();
    ui_menu_restyle();      /* the shared list renderer */
    ui_sidebar_restyle();   /* the options panel         */
    ui_quick_restyle();     /* the quick-actions sheet    */
    ui_chatview_restyle();  /* no-op until CONV is built; restyles compose */
    ui_compose_restyle();   /* covers standalone compose builds in tests   */
    ui_dial_restyle();      /* no-op until DIAL is built                   */
    for (int s = 0; s < UI_PAGE_COUNT; s++) {
        const ui_page_t *pg = ui_pages[s];
        /* Lazy build: only built pages restyle; an unbuilt page wears the
         * live theme at first show. */
        if (pg && pg->restyle && page_roots[s]) {
            pg->restyle();
        }
    }
}

/* Soft-key bar shown/hidden (spec §14.9): the content area takes the bar's
 * height, then every screen is resized for the new height. A full-height
 * page on top keeps the strip's space and its own frame. */
static void relayout_all(void)
{
    fit_frame_to(ui_page_for_screen(screen_stack[stack_top]));
    ui_menu_relayout();     /* the shared list renderer */
    ui_sidebar_relayout();  /* the options panel        */
    for (int s = 0; s < UI_PAGE_COUNT; s++) {
        const ui_page_t *pg = ui_pages[s];
        if (pg && pg->relayout && page_roots[s]) {
            pg->relayout();
        }
    }
}

void ui_shell_relayout(void)
{
    relayout_all();
}

void ui_shell_set_startup_theme(int theme_id)
{
    /* Recorded now, applied in ui_shell_init() right after ui_theme_init(),
     * i.e. before any page is built: a startup theme needs no restyle pass
     * and cannot race the UI thread. */
    if (theme_id >= 0 && theme_id < UI_THEME_COUNT) {
        g_startup_theme = (ui_theme_id_t)theme_id;
        g_startup_theme_set = true;
    }
}

/* The seeded moment a frozen run uses, as a unix stamp: today at
 * CLOCK_SEED_TIME. Same value the status bar shows, so a message sent in a
 * scene is stamped with the time on the panel. */
static uint32_t seed_now(void)
{
    time_t now = time(NULL);
    struct tm t;
    if (!localtime_r(&now, &t)) {
        return (uint32_t)now;
    }
    int hh = 0, mm = 0;
    sscanf(CLOCK_SEED_TIME, "%d:%d", &hh, &mm);
    t.tm_hour = hh;
    t.tm_min  = mm;
    t.tm_sec  = 0;
    t.tm_isdst = -1;
    time_t r = mktime(&t);
    return (r < 0) ? (uint32_t)now : (uint32_t)r;
}

void ui_shell_set_clock_freeze(bool frozen)
{
    /* The clock is the one piece of live state on the panel. Long harness
     * runs (swipes, key sequences, holds) take over a second, so a real
     * clock would land in the golden frame and change every minute. Shot
     * mode freezes it — and pins the stamp a NEW message gets (#25), or a
     * sent bubble would carry the wall clock into the frame. Call before
     * the UI thread starts. */
    clock_frozen = frozen;
    ui_msg_set_clock(frozen ? seed_now : NULL);
}

bool ui_shell_clock_frozen(void)
{
    return clock_frozen;
}

void ui_shell_request_screen(ui_screen_id_t id)
{
    ui_port_lock();
    req_screen = id;
    req_has_screen = true;
    ui_port_unlock();
}

void ui_shell_request_quit(void)
{
    ui_port_lock();
    req_quit = true;
    ui_port_unlock();
}

void ui_shell_request_stub(const char *title)
{
    ui_port_lock();
    req_has_stub = true;
    snprintf(req_stub_title, sizeof req_stub_title, "%s", title ? title : "");
    ui_port_unlock();
}

#ifdef ESP_PLATFORM
extern uint64_t dp_perf_us(void);
extern void dp_perf_report(uint32_t in_us, uint32_t drain_us, uint32_t refr_us,
                           uint32_t lvgl_us, int screen_id);
#endif

void ui_shell_run_iteration(void)
{
    /* Architectural guardrail: LVGL is not thread-safe. If anything but the
     * UI thread reaches this function, say so loudly in development. The port
     * knows which thread that is; this file only asks. */
    if (!ui_port_self_is_ui_thread()) {
        fprintf(stderr, "ui_shell: run_iteration() off the UI thread!\n");
        return;
    }

    /* Apply cross-thread requests first. */
    ui_port_lock();
    bool have_screen = req_has_screen;
    ui_screen_id_t want = req_screen;
    bool want_quit = req_quit;
    bool have_stub = req_has_stub;
    char stub_title[64];
    snprintf(stub_title, sizeof stub_title, "%s", req_stub_title);
    req_has_screen = false;
    req_has_stub = false;
    ui_port_unlock();

    if (want_quit) {
        quit_requested = true;
    }
    if (have_stub) {
        open_stub(stub_title);
    }
    if (have_screen) {
        /* Keep the stack honest: the harness may request a screen directly,
         * but a later key press must still see where it really is. HOME is
         * always the base of the stack. */
        if (want == UI_SCREEN_HOME) {
            stack_top = 0;
            screen_stack[0] = UI_SCREEN_HOME;
        } else {
            screen_stack[0] = UI_SCREEN_HOME;
            screen_stack[1] = want;
            stack_top = 1;
        }
        ui_shell_show_screen(want);
        end_armed = false;   /* a direct screen request resets the state */
    }

    /* Input routing (F4): in exclusive mode the kernel owns hal_input_poll()
     * — keys go straight to the app and HAL_KEY_END is trapped there to force
     * the exit — so the chrome's key path stands down. Chrome mode keeps the
     * normal drain. Either way the kernel tick runs: it delivers I/O
     * completions and never allocates, so the 92 zero-ceiling scenes stay at
     * zero app allocations. */
#ifdef ESP_PLATFORM
    uint64_t perf_t0 = dp_perf_us();
#endif
    if (!dp_kernel_exclusive_active()) {
        ui_input_poll();
    }
    dp_kernel_tick();

    /* Status bar: dynamic change-only poll (mode, Wi-Fi, SD, unread, ringer,
     * battery) — zero steady-state allocations. */
    ui_status_bar_poll();
#ifdef ESP_PLATFORM
    uint64_t perf_t1 = dp_perf_us();
#endif

    /* F5c: a recorded memory-limit violation becomes its visible outcome
     * here — outside the refusing alloc, on the UI thread. Close the app
     * (the kernel arena/SRAM path) and toast "<App> closed: memory
     * limit". The page-cache path toasts without a close. */
    if (g_quota_pending) {
        g_quota_pending = false;
        if (g_quota_close) {
            dp_kernel_close(g_quota_app);
        }
        ui_shell_toast(g_quota_msg);
    }

    /* Drain the transport seam (spec §9): events land in a queue the
     * implementation owns; this tight loop is the pump. sync_apply is the
     * only writer of the live store, and it never blocks — a dead backend
     * simply stops producing.
     *
     * F5c burst handling: a queue deeper than DP_BURST_QUEUE_DEPTH means a
     * flood. This tick's pump then takes at most DP_BURST_DRAIN_MAX events
     * (< 100 µs target — it cannot monopolise the UI thread), and the
     * redraw the drain owes is coalesced to 4 Hz. The queue's remainder
     * drains on following ticks; a coalesced refresh always reads the
     * store's CURRENT state, so nothing is lost but the per-event rebuild.
     * Not a flood ⇒ the pump drains everything and refreshes at once,
     * exactly as before. */
    bool burst = tr_queue_depth() > DP_BURST_QUEUE_DEPTH;
    tr_event_t ev;
    int drained = 0;
    for (;;) {
        /* The cap is checked BEFORE the dequeue: a flood leaves its
         * remainder in the queue for the next tick. Polling first and
         * breaking after would drop the event just dequeued — a flood
         * must throttle the drain rate, never lose a message. */
        if (burst && drained >= DP_BURST_DRAIN_MAX) {
            break;
        }
        if (tr_poll(&ev, 1) <= 0) {
            break;   /* queue empty */
        }
        /* S6/M29(c): the transport's poll pulls the waiting SOCKET
         * frames into the queue before dequeuing one (r_host_poll ->
         * tr_relay_feed), so a session's depth can cross the flood gate
         * only AFTER the first poll — a burst checked before polling
         * would drain its first tick uncapped. Re-evaluate after every
         * poll, but STICKY: once a flood is seen the cap holds for the
         * whole tick (recomputing from the shrinking depth would flip
         * burst back off mid-drain and release the cap). */
        if (tr_queue_depth() > DP_BURST_QUEUE_DEPTH) {
            burst = true;
        }
        sync_apply(&ev);
        drained++;
#ifdef ESP_PLATFORM
        /* Real SPI flash/SD I/O can take 50+ ms per event: stop draining after
         * 12 ms so a sync burst never freezes the UI loop for a full second. */
        if ((dp_perf_us() - perf_t1) >= 12000) {
            break;
        }
#endif
    }
#ifdef ESP_PLATFORM
    uint64_t perf_t1b = dp_perf_us();
#endif
    if (sync_take_dirty()) {
        g_redraw_pending = true;
    }
#ifdef ESP_PLATFORM
    /* On real hardware, ui_messaging_refresh() for 100+ chats takes ~270 ms.
     * Coalesce steady sync redraws to 750 ms, and never rebuild the hidden
     * chat list while another screen (Home, Menu, Conv) is on top — mark it
     * dirty and refresh once when entering UI_SCREEN_CHATLIST. */
    bool redraw_due = (g_last_redraw_ms == 0) ||
                      ((lv_tick_get() - g_last_redraw_ms) >= 750);
#else
    bool redraw_due = !burst ||
                      ((lv_tick_get() - g_last_redraw_ms) >= DP_BURST_REDRAW_MS);
#endif
    if (g_redraw_pending && redraw_due) {
        g_redraw_pending = false;
        g_last_redraw_ms = lv_tick_get();
        /* The store changed under the running UI: refresh the pages that
         * render it. The conversation page only re-reads while it is the
         * screen on top — opening a chat loads it anyway, and rebuilding a
         * hidden page on every event would churn the heap for nothing. */
#ifdef ESP_PLATFORM
        if (screen_stack[stack_top] == UI_SCREEN_CHATLIST) {
            g_chatlist_dirty = false;
            ui_messaging_refresh();
        } else {
            g_chatlist_dirty = true;
        }
#else
        ui_messaging_refresh();
#endif
        if (screen_stack[stack_top] == UI_SCREEN_CONV) {
            ui_chatview_refresh();
        }
    }

    /* All dispatch — the indev read timer, app periodic timers and every
     * touch/input callback — runs OUTSIDE the render window: LVGL v9
     * dispatches both indev pointer callbacks and every lv_timer_create()
     * callback inside lv_timer_handler(), so bracketing it wholesale would
     * book all app-side churn as render. The draw itself is bracketed by
     * ui_shell_refr_cb (the display's refr timer), so each frame contains
     * exactly one bracketed render window — no more, no less. */
#ifdef ESP_PLATFORM
    uint64_t perf_t2 = dp_perf_us();
#endif
    lv_timer_handler();
#ifdef ESP_PLATFORM
    uint64_t perf_t3 = dp_perf_us();
    dp_perf_report((uint32_t)(perf_t1 - perf_t0),
                   (uint32_t)(perf_t1b - perf_t1),
                   (uint32_t)(perf_t2 - perf_t1b),
                   (uint32_t)(perf_t3 - perf_t2),
                   (int)screen_stack[stack_top]);
#endif
}

int ui_shell_battery_pct(void)
{
    /* The simulator has no battery HAL: one honest value, two readers —
     * the status bar and HOME's widget row. */
    return 76;
}

bool ui_shell_quit_requested(void)
{
    return quit_requested;
}

/* ------------------------------------------------------------------ */
/* Host-test seams (#57 / F13)                                        */
/*                                                                     */
/* The key dispatch, the HOME pull-down and the wallpaper loop sit      */
/* behind statics test/test_host.c cannot reach (it links the real      */
/* ui_shell.c object, so it cannot include this file either). These    */
/* entries call exactly the production paths — the same functions      */
/* ui_input's callbacks and page_vswipe are — and read two pieces of   */
/* state the tests must assert on. They add no behaviour.              */
/* ------------------------------------------------------------------ */

/* The page on top: the stack's truth, which ui_shell_show_screen() keeps
 * equal to the page on display. */
ui_screen_id_t ui_shell_screen(void)
{
    return screen_stack[stack_top];
}

/* True while the HOME wallpaper tick timer exists: wp_timer_sync()'s own
 * decision, not a copy of it. */
bool ui_shell_wallpaper_timer_armed(void)
{
    return g_wp_timer != NULL;
}

/* One completed key press, as ui_input hands it over on KEY_UP. */
void ui_shell_test_key(hal_key_t key, uint32_t held_ms)
{
    on_key_released(key, held_ms);
}

/* One softkey-bar tap, as the LVGL cap callback reports it on RELEASED:
 * the shell's ONE funnel. No drag check (synthetic tap) and no hold time
 * (a tap is a press-release, never a hold). */
void ui_shell_test_softkey_tap(hal_key_t key)
{
    funnel_key_tap(key, 0);
}

/* The HOME pull-down (page_vswipe's downward half): opens the quick-actions
 * sheet over HOME and re-syncs the wallpaper loop exactly as the gesture. */
void ui_shell_test_pull_down(void)
{
    page_vswipe(1, 0);
}

/* Force every font load to fail (audit B2): the load_font() fallback path.
 * Never called on the device. */
void ui_shell_test_font_fail(bool fail)
{
    g_test_font_fail = fail;
}

/* #45 — the mode readout's current text, as the status-bar label holds it. */
const char *ui_shell_test_mode_readout(void)
{
    return ui_status_bar_test_mode_readout();
}

/* The centre cap of the takeover strip (NULL before the bar is built):
 * the conversation page wires its send/voice-note gestures here. */
lv_obj_t *ui_shell_centre_cap(void)
{
    return sk_cap[1];
}

/* The centre cap's label, which the conversation page drives. */
lv_obj_t *ui_shell_centre_cap_label(void)
{
    return sk_lbl[1];
}

/* Test-only — the centre cap's current text (NULL when hidden). */
const char *ui_shell_test_centre_cap(void)
{
    if (!sk_lbl[1] || lv_obj_has_flag(sk_cap[1], LV_OBJ_FLAG_HIDDEN)) {
        return NULL;
    }
    return lv_label_get_text(sk_lbl[1]);
}

/* ---- F5c test seams — observation only, no mutation of the model ---- */

/* The last recorded quota violation: copies "<App> closed: memory limit"
 * into buf and returns whether any violation has been recorded since the
 * last clear. The refusal already named the app; this is the shell's
 * record of turning that refusal into the visible outcome. */
bool ui_shell_test_quota_violation(char *buf, size_t n)
{
    if (buf && n) {
        snprintf(buf, n, "%s", g_quota_msg);
    }
    return g_quota_seen;
}

void ui_shell_test_clear_quota_violation(void)
{
    g_quota_msg[0] = '\0';
    g_quota_seen = false;
    g_quota_pending = false;
    g_quota_close = false;
    g_quota_app = DP_APP_SYSTEM;
}

/* The toast's current text, or NULL when it is hidden. Lets a test assert
 * the exact "<App> closed: memory limit" banner after a violation is
 * processed by an iteration. */
const char *ui_shell_test_toast(void)
{
    if (!toast_lbl || lv_obj_has_flag(toast_lbl, LV_OBJ_FLAG_HIDDEN)) {
        return NULL;
    }
    return lv_label_get_text(toast_lbl);
}

/* Whether the [!SD] badge is on screen (SD absent + an iteration ran). */
bool ui_shell_test_sd_badge_shown(void)
{
    return ui_status_bar_test_sd_badge_shown();
}

/* Re-install the shell's kernel + page-cache hooks. dp_kernel_init() clears
 * the hook table, and the test runner re-inits the kernel between suites; a
 * test that drives a quota violation after that point needs the shell's
 * recorder back in place. Production never calls this (ui_shell_init does the
 * same two lines once, at boot). */
void ui_shell_test_install_hooks(void)
{
    dp_kernel_set_hooks(&g_kernel_hooks);
    dp_page_cache_set_violation_cb(on_page_violation);
}
