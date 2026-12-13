/*
 * ui_chat_view.c — the CONVERSATION page (spec §14.7, issue #5).
 *
 * The chat's messages as incoming/outgoing bubbles over a scrollable
 * column: consecutive same-side messages group together, a divider chip
 * marks gaps over UI_MSG_GAP_MIN minutes or a day change, and each group
 * carries its timestamp under its last bubble. Bubbles are this module's
 * own objects — NOT menu_t rows (see the header for why) — inside a
 * native LVGL scroll target, so the shared 10 px drag dead zone applies
 * like every other scrollable page (spec §14.4).
 *
 * Every data string goes through ui_text_set(): Hebrew/RTL bodies take
 * their per-paragraph direction from the text itself, mixed runs are
 * handled by LVGL's bidi, and emoji ride the existing Noto fallback
 * chain. There is no second text path here.
 */

#include <stdio.h>
#include <string.h>
#include <inttypes.h>   /* PRIu32 — the skeleton's seq */

#include "lvgl.h"

#include "hal/hal_mem.h"   /* DP_BIG_BSS: the loaded thread lives in PSRAM on the chip */
#include "hal/hal_storage.h" /* F5c: hal_storage_present(HAL_STORAGE_SD) — the SD chip */
#include "model/chat_model.h"
#include "model/messages.h"
#include "model/msg_store.h" /* F5c: dp_msg_window_t, dp_win_status_t */
#include "ui_chat_view.h"
#include "ui_compose.h"     /* the compose row (#25): editor, mic, STT, send */
#include "ui_messaging.h"   /* Leg 3: the chat list doubles as the forward picker */
#include "ui_pages.h"
#include "ui_options.h"
#include "ui_icons.h"
#include "ui_keymap.h"
#include "ui_shell.h"
#include "ui_text.h"
#include "ui_theme.h"

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_BG         ui_color(UI_ROLE_GROUND)
#define C_SURFACE    ui_color(UI_ROLE_SURFACE)
#define C_BORDER     ui_color(UI_ROLE_BORDER)
#define C_TEXT       ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM   ui_color(UI_ROLE_TEXT_DIM)
#define C_HIGHLIGHT  ui_color(UI_ROLE_HIGHLIGHT)
#define C_ON_HL      ui_color(UI_ROLE_ON_HIGHLIGHT)
#define C_ACCENT     ui_color(UI_ROLE_ACCENT)
/* The NAV selection edge (Pass 1): the theme's designated selection role.
 * No hex literal — check-colours owns that rule. */
#define C_SEL_EDGE   ui_color(UI_ROLE_ACCENT_ALT)

static lv_obj_t *g_root;
static lv_obj_t *g_caret;     /* back-caret glyph in the header */
static lv_obj_t *g_name;      /* chat name in the header        */
static lv_obj_t *g_hdr_line;  /* 1 px divider under the header  */
static lv_obj_t *g_scroll;    /* scroll container (native target) */
static lv_obj_t *g_flow;      /* bubble column; height = total   */

/* One pre-built pool slot per message (UI_CHATVIEW_POOL_SLOTS): every widget
 * a bubble can carry is created once in ui_chatview_build() and rebound in
 * build_chain() via lv_label_set_text_static() into the slot's own buffers —
 * no lv_obj_create()/lv_obj_delete() churn per refresh, so dp_mem_frame_allocs()
 * stays 0 on every steady-state frame. Slots beyond g_count stay HIDDEN. */
#define UI_CHATVIEW_POOL_SLOTS 24
_Static_assert(UI_CHATVIEW_POOL_SLOTS == UI_MSG_MAX_PER_CHAT,
               "bubble pool must cover the per-chat cap");

typedef struct {
    lv_obj_t *bubble;
    lv_obj_t *from;     /* sender line, incoming-group side only */
    lv_obj_t *body;
    lv_obj_t *time;     /* group timestamp, last bubble of the group */
    lv_obj_t *divider;  /* boundary chip, i > 0 only */
    lv_obj_t *tick[2];  /* delivery marks, outgoing WA chats only */
    lv_obj_t *pend;     /* rotating bar on an outgoing PENDING bubble */
    lv_obj_t *fail;     /* attention mark on a failed send (#25) */
    char from_buf[UI_MSG_FROM_LEN + 1];
    char body_buf[UI_MSG_BODY_LEN + 1];
    char time_buf[24];
    char div_buf[48];
} ui_bubble_slot_t;

static DP_BIG_BSS ui_bubble_slot_t g_slots[UI_CHATVIEW_POOL_SLOTS];

static lv_timer_t *g_pend_timer;
static int g_pend_frame = 0;
static lv_obj_t *g_empty;

/* NAV-1/NAV-2 (spec §3): the page's two key zones, as explicit states
 * (the enum lives in ui_chat_view.h). Pass 1 gives them their reader-facing
 * names — CHAT_MODE_NAV / CHAT_MODE_TYPE (ui_chatview_mode) — and the NAV
 * zone walks a message SELECTION (conv_nav_move) instead of raw pixel
 * steps; the selection's scroll-into-view lives in conv_scroll_to_selected.
 * The compose field's focus is the single truth behind both zones; the zone
 * is DERIVED from it in one place (ui_chatview_nav_zone) and every key
 * decision reads the zone, never the focus itself. Selection/reply/forward
 * beyond Pass 1 are NAV-3..7 work (Phase 5) and deliberately absent. */

/* ---- NOTIF-3 (spec §4): the "↓ N new" pin -------------------------------
 *
 * A fresh message in the OPEN chat never badges (sync.c keeps it off the
 * row); when the reader is at the bottom it simply scrolls into view. When
 * the reader has scrolled UP, the messages above the viewport are counted
 * here and pinned as a "↓ N new" chip instead of yanking the reading
 * position. Tapping the chip (or dragging to the bottom) spends the pin.
 * The chip is three pre-built widgets — container + FA arrow + count —
 * rebound in place: a steady-state frame allocates nothing. */
static int      g_pending_new = 0;   /* messages above a held viewport  */
static bool     g_refreshing = false; /* the refresh's transient bottom  */
static char     g_chip_buf[16];      /* "N new" (static label text)     */
static lv_obj_t *g_new_chip;         /* container (tap target)          */
static lv_obj_t *g_chip_arrow;       /* FA arrow-down                   */
static lv_obj_t *g_chip_text;        /* "N new"                         */

static DP_BIG_BSS ui_chat_msgs_t g_cur;
static int  g_count = 0;
static bool g_open  = false;   /* a conversation with messages is shown */

/* Pass 1: the NAV selection — the index of the message the D-pad stands on
 * (0 = oldest resident, g_count-1 = newest). Opening a chat selects the
 * newest; UP/DOWN walk it; the selected bubble wears C_SEL_EDGE. -1 =
 * nothing selected (empty thread). The mode itself is NOT stored here —
 * the compose field's focus is the single truth (ui_chatview_mode). */
static int g_sel = -1;

/* Leg 2 — inline message expansion. ONE message is expanded at a time:
 * expanding another collapses the first (the chain re-lays out; two
 * open bubbles would fight the scroll geometry). g_expanded is a chain
 * index like g_sel — a refresh that shrinks the chain clamps it away.
 * The expanded TEXT lives in s_expand_buf, loaded ONCE on the toggle
 * (never inside build_chain — no SD I/O in a layout pass) and rendered
 * by pointer: lv_label_set_text_static holds the string, so the pool's
 * 257 B body buffers stay as they are. */
/* Leg 2 + 64 KB SD-streamed reader: ONE message is expanded at a time.
 * Messages <= UI_EXPAND_PAGE_BYTES expand inline in the chat bubble; longer
 * messages (up to DP_MSG_BODY_STREAM_MAX = 64 KB) open the pre-built paged
 * full-screen Reader overlay, reusing the same single 4 KB PSRAM buffer so
 * LVGL never lays out more than one page at a time. */
#define UI_EXPAND_PAGE_BYTES 2048u
#define UI_EXPAND_PAGE_STEP  1920u
#define UI_EXPAND_MAX_PAGES  36

static int g_expanded = -1;
static DP_BIG_BSS char s_expand_buf[UI_EXPAND_PAGE_BYTES + 1];
static chat_uid_t s_expand_uid = DP_CHAT_UID_NONE;
static uint32_t s_expand_seq;

/* Pre-built paged Reader overlay (for messages > UI_EXPAND_PAGE_BYTES). */
static lv_obj_t *g_reader;
static lv_obj_t *g_reader_hdr;
static lv_obj_t *g_reader_scroll;
static lv_obj_t *g_reader_lbl;
static char      g_reader_hdr_buf[48];
static bool      g_reader_open;
static uint32_t  g_reader_total;
static uint32_t  g_reader_page_offs[UI_EXPAND_MAX_PAGES];
static int       g_reader_page;    /* 0-based active page */
static int       g_reader_pages;   /* >= 1 */

/* ---- F5c: the visible-degradation contract ---------------------------
 *
 * The thread is served by the F5b WINDOW API (model_messages_acquire_window),
 * never the blocking copy façade. Three honest states ride on its status:
 *
 *  - DP_WIN_LOADING: a page fetch is in flight. With nothing resident the
 *    page shows a one-frame skeleton ("[ ··· loading #N ··· ]") in the
 *    thread's own slot, and a 50 ms timer re-acquires until the worker's
 *    completion lands — then the skeleton is REPLACED IN PLACE (the pool
 *    slots are pre-built; nothing is created or destroyed).
 *  - DP_WIN_MEDIA_ABSENT: the SD card is gone and the window reached past
 *    the flash hot tail. The resident hot tail renders; a divider chip
 *    ("SD card unavailable — older history & media offline") marks the
 *    boundary when the reader scrolls to the top of it. Older messages
 *    are NEVER fabricated.
 *  - DP_WIN_OK: the whole window rendered, exactly as the façade did.
 *
 * The window descriptor is DP_BIG_BSS (24 x 340 B + page pins) — never on
 * the task stack. g_win lives as long as the open conversation; every
 * acquire releases the previous window's page pins first. */
static DP_BIG_BSS dp_msg_window_t g_win;
static bool     g_win_loading = false;  /* the last acquire reported LOADING */
/* N18: the reader has scrolled away from the bottom by their own hand — the
 * one thing a late cold-window resolve must never override. Reset by a new
 * open(); held by a restored reading position (the refresh). */
static bool     g_reader_held = false;
static bool     g_sd_absent   = false;  /* SD was gone at the last acquire   */
static bool     g_has_older   = false;  /* first_seq > 1: history above win  */
static uint32_t g_last_seq    = 0;      /* the window's newest msg_seq       */

static lv_obj_t *g_skeleton;      /* the loading placeholder (pre-built)     */
static char     g_skel_buf[48];   /* its static text                         */
static lv_timer_t *g_load_timer;  /* the 50 ms re-acquire loop (paused)      */

/* N18 test seams (observation only — see ui_chat_view.h): the retry loop's
 * attempt counter, a mirror of the loop's run state, and a count of every
 * window acquire the page performs. */
static int      g_load_retries   = 0;    /* consecutive LOADING re-acquires  */
static bool     g_load_loop_live = false;/* mirrors the loop's run state     */
static uint32_t g_acquire_count  = 0;    /* every conv_acquire, counted      */

static lv_obj_t *g_sd_chip;       /* the "SD unavailable" divider chip       */
static lv_obj_t *g_sd_chip_text;  /* its label                               */
static lv_obj_t *g_reply_banner;  /* Leg 3: the reply quote banner (1 line
                                   * above the compose row, hidden unless a
                                   * reply is pending)                   */
static bool     g_sd_chip_shown = false;  /* edge-trigger state              */

#define CONV_SD_CHIP_TEXT "SD card unavailable — older history & media offline"
static bool g_sms   = false;   /* non-WhatsApp chat: no WA treatment    */
static chat_uid_t g_uid = DP_CHAT_UID_NONE;   /* F5a: the open chat's STABLE uid */
static char g_chat_id[UI_CHAT_ID_LEN] = {0};   /* the open chat's stable id */
static char g_chat_name[UI_CHAT_NAME_LEN];

/* The header doubles as the page's touch back: the strip's BACK cap is
 * tappable, but the header band stays a free touch route for it. The page
 * does not navigate itself — the shell hands the callback in. */
static void (*g_back_cb)(void);
static lv_obj_t *g_hdr_tap;

/* The page's contextual keymap (spec §4). The compose row (#25) owns the
 * keys it needs through the page's raw-key hooks, so the keymap only keeps
 * the caps the strip paints. END goes home.
 *
 * Pass 1 (navigation vs. typing): the keymap is MODE-DEPENDENT. The strip
 * reads it live (strip_page_keymap on every sync), so the two faces are
 * two tables and ui_chatview_keymap() picks by the current mode:
 *   TYPE (field focused): SHOULDER-L = DELETE (the takeover strip, #45).
 *   NAV  (default):       SHOULDER-L = OPTIONS — declining the key in the
 *                         page hook lets the shell's do_action open the
 *                         chat options sidebar through the standard path. */
static const keymap_t km_conv = {
    /* #45: shoulder_l binds ACT_DELETE (the softkey strip's left cap) and
     * shoulder_r ACT_GO_BACK (the right cap) — the strip's caps are the
     * DELETE/BACK buttons that used to be buttons in the compose row.
     * The core compose vocabulary (the focus-guarded delete path, the
     * send, the two-tap Back rule) stays in ui_compose.c's key hook. */
    .shoulder_l = ACT_DELETE,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_NOOP,
    .call       = ACT_NOOP,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_NOOP,
    .down       = ACT_NOOP,
    .left       = ACT_NOOP,
    .right      = ACT_NOOP,
    .t9 = {
        ACT_NOOP, ACT_NOOP, ACT_NOOP,
        ACT_NOOP, ACT_NOOP, ACT_NOOP,
        ACT_NOOP, ACT_NOOP, ACT_NOOP,
        ACT_NOOP, ACT_NOOP, ACT_NOOP,
    },
};

/* The NAV face of the same page: SHOULDER-L is the standard OPTIONS (the
 * sidebar opens through the shell's own do_action path), everything else
 * identical. UP/DOWN stay NOOP here on purpose — the page's raw-key hook
 * owns them (selection walk) and the shell never sees them. */
static const keymap_t km_conv_nav = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_NOOP,
    .call       = ACT_NOOP,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_NOOP,
    .down       = ACT_NOOP,
    .left       = ACT_NOOP,
    .right      = ACT_NOOP,
    .t9 = {
        ACT_NOOP, ACT_NOOP, ACT_NOOP,
        ACT_NOOP, ACT_NOOP, ACT_NOOP,
        ACT_NOOP, ACT_NOOP, ACT_NOOP,
        ACT_NOOP, ACT_NOOP, ACT_NOOP,
    },
};

void ui_chatview_set_back_cb(void (*cb)(void))
{
    g_back_cb = cb;
}

/* The page shares the softkey strip (#45): the compose row sits ABOVE the
 * strip's DELETE/BACK caps and the centre send/voice-note control, on the same content
 * height every other page uses. */
static int conv_page_h(void)
{
    return UI_CONTENT_H;
}

lv_obj_t *ui_chatview_root(void)
{
    return g_root;
}

const keymap_t *ui_chatview_keymap(void)
{
    /* Pass 1: the strip's left cap follows the mode — DELETE while typing,
     * OPTIONS while navigating. The shell reads this live on every strip
     * sync, so the two tables can never disagree with the field. */
    return ui_chatview_mode() == CHAT_MODE_TYPE ? &km_conv : &km_conv_nav;
}

/* Pass 1: the page's two modes, derived from the field's focus (the single
 * truth — see the header). */
chat_mode_t ui_chatview_mode(void)
{
    return ui_compose_field_focused() ? CHAT_MODE_TYPE : CHAT_MODE_NAV;
}

int ui_chatview_selected(void)
{
    return g_sel;
}

/* Leg 2 seams: the expanded message's chain index (-1: none) and the slot
 * objects a test taps to drive the real event handler. */
int ui_chatview_expanded(void)
{
    return g_expanded;
}

bool ui_chatview_reader_open(void)
{
    return g_reader_open;
}

int ui_chatview_reader_page(void)
{
    return g_reader_open ? (g_reader_page + 1) : 0;
}

int ui_chatview_reader_pages(void)
{
    return g_reader_open ? g_reader_pages : 0;
}

uint32_t ui_chatview_reader_total_bytes(void)
{
    return g_reader_open ? g_reader_total : 0;
}

const char *ui_chatview_test_expanded_text(void)
{
    return s_expand_buf;
}

/* #1.5: the text the bubble's label ACTUALLY renders — the honest assert
 * for "the full body is displayed", not just the expansion buffer. */
const char *ui_chatview_test_body_text(int idx)
{
    if (idx < 0 || idx >= UI_CHATVIEW_POOL_SLOTS || g_slots[idx].body == NULL) {
        return "";
    }
    return lv_label_get_text(g_slots[idx].body);
}

/* Test seam: forget the open chat so the next ui_chatview_open() is a
 * FRESH open. g_uid persists across tests, and a same-uid open keeps the
 * previous test's mode (#44 sticky) — the TYPE-first default (Eli #2) can
 * only be asserted per test with this. Selection and expansion reset with
 * it; the rendered chain rebuilds on the next open(). */
static void reader_close(void);

void ui_chatview_test_forget(void)
{
    g_uid = DP_CHAT_UID_NONE;
    g_sel = -1;
    g_expanded = -1;
    reader_close();
}

lv_obj_t *ui_chatview_test_bubble(int idx)
{
    if (idx < 0 || idx >= UI_CHATVIEW_POOL_SLOTS) {
        return NULL;
    }
    return g_slots[idx].bubble;
}

/* BUG-A: the geometry half of the expansion contract — the laid-out bubble
 * height. A text assert alone passed while the box never grew. */
int ui_chatview_test_bubble_h(int idx)
{
    if (idx < 0 || idx >= UI_CHATVIEW_POOL_SLOTS ||
        g_slots[idx].bubble == NULL) {
        return -1;
    }
    return lv_obj_get_height(g_slots[idx].bubble);
}

lv_obj_t *ui_chatview_test_label(int idx)
{
    if (idx < 0 || idx >= UI_CHATVIEW_POOL_SLOTS) {
        return NULL;
    }
    return g_slots[idx].body;
}

/* Hide every pooled slot and the empty state (opening a new chat / a
 * refresh). The widgets themselves are never destroyed: they are created
 * once in ui_chatview_build() and rebound in build_chain(). */
static void clear_chain(void)
{
    for (int i = 0; i < UI_CHATVIEW_POOL_SLOTS; i++) {
        ui_bubble_slot_t *s = &g_slots[i];
        lv_obj_add_flag(s->bubble, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s->divider, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s->time, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s->from, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s->body, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s->pend, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s->fail, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s->tick[0], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s->tick[1], LV_OBJ_FLAG_HIDDEN);
    }
    if (g_pend_timer) {
        lv_timer_pause(g_pend_timer);
    }
    g_pend_frame = 0;
    if (g_empty) {
        lv_obj_add_flag(g_empty, LV_OBJ_FLAG_HIDDEN);
    }
}

static void scroll_to_bottom(void)
{
    int view_h = lv_obj_get_height(g_scroll);
    int y = lv_obj_get_height(g_flow) - view_h;
    if (y < 0) {
        y = 0;
    }
    lv_obj_scroll_to_y(g_scroll, y, LV_ANIM_OFF);
}

/* NAV-1/NAV-2: the zone the next UP/DOWN belongs to. The field's focus is
 * the truth; this is the one place it is read as a zone. */
nav_zone_t ui_chatview_nav_zone(void)
{
    return ui_compose_field_focused() ? NAV_ZONE_FIELD : NAV_ZONE_THREAD;
}

/* ---- Pass 1: the NAV selection ----------------------------------------
 *
 * The selected bubble wears the theme's selection edge (C_SEL_EDGE, a
 * role — no hex literal). The border properties are PRE-SET on every slot
 * at build time (width 0), so applying/clearing the selection is a value
 * assignment on an existing style property: no realloc, no frame alloc.
 * The border shows in NAV mode only — the selection is a navigation
 * concept; TYPE mode hides it (the caret owns the reader's attention). */
/* The selection the slots currently wear — the early-out that keeps the
 * steady-state frame-alloc contract: a consumed key in TYPE mode must never
 * churn 24 style properties per tick. -1 = unknown (chain rebuilt, slots
 * replaced): the next apply redraws unconditionally. */
static int s_drawn_nav = -1;
static int s_drawn_sel = -2;

static void conv_apply_selection(void)
{
    if (!g_root || !g_slots[0].bubble) {
        return;
    }
    bool nav = ui_chatview_mode() == CHAT_MODE_NAV;
    if (s_drawn_nav == (int)nav && s_drawn_sel == g_sel) {
        return;   /* mode and selection both unchanged: nothing to paint */
    }
    s_drawn_nav = (int)nav;
    s_drawn_sel = g_sel;
    for (int i = 0; i < UI_CHATVIEW_POOL_SLOTS; i++) {
        bool sel = nav && (i == g_sel) &&
                   !lv_obj_has_flag(g_slots[i].bubble, LV_OBJ_FLAG_HIDDEN);
        int w = sel ? 2 : 0;
        /* Only touch the bubbles whose edge actually moves — writing the
         * same value still invalidates the object in LVGL. */
        if (lv_obj_get_style_border_width(g_slots[i].bubble, 0) != w) {
            lv_obj_set_style_border_width(g_slots[i].bubble, w, 0);
        }
    }
}

/* Scroll the thread so the selected bubble is fully visible (8 px margin).
 * A selection step that is already on screen does not move the view; one
 * that is off screen lands the bubble's edge at the viewport edge. The
 * layout pass is forced first: build_chain's positions are deferred style
 * computations, and the clamps read them. */
#define CONV_SEL_MARGIN 8
static void conv_scroll_to_selected(void)
{
    if (!g_scroll || !g_flow || g_sel < 0 || g_sel >= g_count) {
        return;
    }
    lv_obj_update_layout(g_flow);
    lv_obj_t *b = g_slots[g_sel].bubble;
    int by = lv_obj_get_y(b);            /* relative to g_flow (content) */
    int bh = lv_obj_get_height(b);
    int view_h = lv_obj_get_height(g_scroll);
    int max_y = lv_obj_get_height(g_flow) - view_h;
    if (max_y < 0) {
        max_y = 0;
    }
    int y = lv_obj_get_scroll_y(g_scroll);
    if (by < y + CONV_SEL_MARGIN) {
        y = by - CONV_SEL_MARGIN;
    } else if (by + bh > y + view_h - CONV_SEL_MARGIN) {
        y = by + bh - view_h + CONV_SEL_MARGIN;
    }
    if (y < 0) {
        y = 0;
    }
    if (y > max_y) {
        y = max_y;
    }
    lv_obj_scroll_to_y(g_scroll, y, LV_ANIM_OFF);
}

/* UP/DOWN in NAV: one selection step per press — and per §14.8 repeat tick
 * (the engine routes held keys back through the same page hook, and its
 * interval halves per tick down to the floor, which IS the acceleration).
 * Clamped at both ends: the oldest resident message and the newest. */
static void conv_nav_move(int step)
{
    if (g_count == 0) {
        return;
    }
    if (g_sel < 0) {
        g_sel = g_count - 1;   /* nothing selected: land on the newest */
    } else {
        g_sel += step;
        if (g_sel < 0) {
            g_sel = 0;
        }
        if (g_sel >= g_count) {
            g_sel = g_count - 1;
        }
    }
    conv_apply_selection();
    conv_scroll_to_selected();
}

static void layout_page(void);
static void reply_banner_sync(void);

/* Enter TYPE mode without a fresh open (Eli #2/#3/#4, 10/12): the field
 * takes focus (the draft survives — focus is the mode, not the text), the
 * selection edge goes dark, and the strip's caps follow (DELETE / send).
 * The expansion state rides along: the reader's open message stays open
 * across a mode flip, like the draft does. */
static void conv_enter_type(void)
{
    if (!g_root) {
        return;
    }
    ui_compose_set_focus(true);
    conv_apply_selection();
    ui_shell_typing_sync(ui_compose_field());
}

/* #3: the bottom-most message VISIBLE at the current scroll position —
 * where a TYPE->NAV handoff lands the selection. Falls back to the newest
 * when nothing is measurable (empty thread, no scroll geometry yet). */
static int conv_bottom_visible(void)
{
    if (g_count <= 0) {
        return -1;
    }
    if (!g_scroll || !g_flow) {
        return g_count - 1;
    }
    int sy = lv_obj_get_scroll_y(g_scroll);
    int vh = (int)lv_obj_get_height(g_scroll);
    int best = -1;
    for (int i = 0; i < g_count; i++) {
        lv_obj_t *b = g_slots[i].bubble;
        if (b == NULL || lv_obj_has_flag(b, LV_OBJ_FLAG_HIDDEN)) {
            continue;
        }
        int h = (int)lv_obj_get_height(b);
        int y = lv_obj_get_y(b);
        if (y + h > sy && y < sy + vh) {
            best = i;   /* later indices win: the bottom-most visible */
        }
    }
    return best >= 0 ? best : g_count - 1;
}

static void build_chain(void);

/* Leg 2: toggle the reader's expansion of message `idx` — one message at
 * a time. Only a truncated record has more text to show; for a whole
 * message this is a no-op and the caller keeps its own behaviour (the OK
 * key's ordinary meaning). Returns true when the toggle was consumed.
 *
 * The full body is loaded ONCE, here on the key event / tap — one small
 * synchronous read, the same façade class the model's copy path already
 * uses; build_chain never touches the store (no SD I/O in a layout
 * pass). SD absent ⇒ the inline prefix comes back with `truncated` set:
 * the marker renders, never a silent cut (D4). A record that is not in
 * the store (the JSON seam, synthetic test records) keeps its own body —
 * the expansion state still toggles, honestly showing what there is. */
static void reader_close(void)
{
    g_reader_open = false;
    g_reader_page = 0;
    g_reader_pages = 0;
    g_reader_total = 0;
    if (g_reader) {
        lv_obj_delete(g_reader);
        g_reader = NULL;
        g_reader_hdr = NULL;
        g_reader_scroll = NULL;
        g_reader_lbl = NULL;
    }
}

static void reader_ensure_widgets(void)
{
    if (g_reader || !g_root) {
        return;
    }
    g_reader = lv_obj_create(g_root);
    lv_obj_set_pos(g_reader, 0, 0);
    lv_obj_set_size(g_reader, UI_PANEL_W, LV_PCT(100));
    lv_obj_set_style_bg_color(g_reader, C_BG, 0);
    lv_obj_set_style_bg_opa(g_reader, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_reader, 0, 0);
    lv_obj_set_style_pad_all(g_reader, 8, 0);
    lv_obj_set_scroll_dir(g_reader, LV_DIR_VER);
    g_reader_scroll = g_reader;

    g_reader_hdr = lv_label_create(g_reader);
    lv_obj_set_pos(g_reader_hdr, 0, 0);
    lv_obj_set_width(g_reader_hdr, UI_PANEL_W - 16);
    lv_obj_set_style_text_font(g_reader_hdr, ui_font_body_m(), 0);
    lv_obj_set_style_text_color(g_reader_hdr, C_ACCENT, 0);
    lv_label_set_text_static(g_reader_hdr, "");

    g_reader_lbl = lv_label_create(g_reader);
    lv_obj_set_pos(g_reader_lbl, 0, 26);
    lv_obj_set_width(g_reader_lbl, UI_PANEL_W - 16);
    lv_label_set_long_mode(g_reader_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(g_reader_lbl, ui_font_body_m(), 0);
    lv_obj_set_style_text_color(g_reader_lbl, C_TEXT, 0);
    lv_label_set_text_static(g_reader_lbl, "");
}

static void reader_load_page(int page)
{
    if (!g_reader_open || page < 0 || page >= g_reader_pages) {
        return;
    }
    g_reader_page = page;
    uint32_t off = g_reader_page_offs[page];
    uint32_t total = 0;
    bool truncated = false;
    size_t want = UI_EXPAND_PAGE_STEP + 1;
    if (want > sizeof s_expand_buf) want = sizeof s_expand_buf;
    int got = msg_store_read_body_range(s_expand_uid, s_expand_seq, off,
                                        s_expand_buf, want, &total, &truncated);
    if (got > 0) {
        size_t cut = (truncated && (size_t)got >= UI_EXPAND_PAGE_STEP)
                   ? utf8_safe_cut(s_expand_buf, (size_t)got)
                   : (size_t)got;
        s_expand_buf[cut] = '\0';
        /* Record exact UTF-8-aligned start of the next page. */
        if (page + 1 < g_reader_pages && page + 1 < UI_EXPAND_MAX_PAGES) {
            g_reader_page_offs[page + 1] = off + (uint32_t)cut;
        }
    } else {
        s_expand_buf[0] = '\0';
    }
    snprintf(g_reader_hdr_buf, sizeof g_reader_hdr_buf,
             "Page %d/%d  (< > | BACK)", g_reader_page + 1, g_reader_pages);
    if (g_reader_hdr) {
        lv_label_set_text_static(g_reader_hdr, g_reader_hdr_buf);
    }
    if (g_reader_lbl) {
        lv_label_set_text_static(g_reader_lbl, s_expand_buf);
        lv_obj_set_style_base_dir(g_reader_lbl, ui_text_base_dir(s_expand_buf), 0);
    }
    if (g_reader_scroll) {
        lv_obj_scroll_to_y(g_reader_scroll, 0, LV_ANIM_OFF);
    }
}

static bool conv_toggle_expand(int idx)
{
    if (!g_root || idx < 0 || idx >= g_count) {
        return false;
    }
    const ui_message_t *m = &g_cur.msgs[idx];
    if (g_reader_open) {
        reader_close();
        g_expanded = -1;
        return true;
    }
    if (g_expanded == idx) {
        g_expanded = -1;   /* already open: collapse */
        return true;
    }
    if (!m->body_truncated) {
        return false;
    }
    uint32_t total = 0;
    bool truncated = false;
    int got = msg_store_read_body_range(g_uid, m->seq, 0, s_expand_buf,
                                        sizeof s_expand_buf - 4, &total,
                                        &truncated);
    if (got > 0) {
        s_expand_uid = g_uid;
        s_expand_seq = m->seq;
        /* Long message (> ~4 KB): open the paged full-screen Reader overlay
         * so LVGL never lays out more than one 4 KB page at a time. */
        if (total > sizeof s_expand_buf - 4) {
            reader_ensure_widgets();
            if (g_reader) {
                g_reader_open = true;
                g_reader_total = total;
                g_reader_pages = (int)((total + UI_EXPAND_PAGE_STEP - 1u) / UI_EXPAND_PAGE_STEP);
                if (g_reader_pages < 1) g_reader_pages = 1;
                if (g_reader_pages > UI_EXPAND_MAX_PAGES) g_reader_pages = UI_EXPAND_MAX_PAGES;
                for (int p = 0; p < g_reader_pages; p++) {
                    g_reader_page_offs[p] = (uint32_t)p * UI_EXPAND_PAGE_STEP;
                }
                g_expanded = idx;
                reader_load_page(0);
                lv_obj_move_foreground(g_reader);
                return true;
            }
        }
        if (truncated) {
            size_t have = utf8_safe_cut(s_expand_buf, (size_t)got);
            s_expand_buf[have] = '\0';
            memcpy(s_expand_buf + have, "...", 4);
        }
    } else {
        s_expand_uid = DP_CHAT_UID_NONE;   /* stale-proof: never rendered */
        s_expand_seq = 0;
    }
    g_expanded = idx;
    return true;
}

/* ------------------------------------------------------------------ */
/* Leg 3: reply and forward — the NAV face's two side actions.          */
/* ------------------------------------------------------------------ */

/* Reply: the selected message becomes the quote. The attachment parks in
 * the compose row (it owns the send that spends it), the banner shows over
 * the compose row, and the reader lands in TYPE — answering means typing,
 * so the field takes focus right away. */
static void conv_start_reply(void)
{
    if (g_sel < 0 || g_sel >= g_count) {
        return;
    }
    const ui_message_t *m = &g_cur.msgs[g_sel];
    ui_compose_set_reply(m->id, m->body);
    reply_banner_sync();
    layout_page();
    ui_compose_set_focus(true);
    ui_shell_typing_sync(ui_compose_field());
    conv_apply_selection();
}

/* BACK cancels the quote: the banner goes, and the reader is cleanly back
 * in NAV (the two-tap Back rule keeps its shape — this IS tap one). */
static void conv_cancel_reply(void)
{
    if (!ui_compose_replying()) {
        return;
    }
    ui_compose_clear_reply();
    reply_banner_sync();
    layout_page();
    ui_field_t *f = ui_compose_field();
    if (ui_field_focused(f)) {
        ui_compose_set_focus(false);
        ui_shell_typing_sync(f);
        conv_apply_selection();
    }
}

/* Forward: the chat list doubles as the target picker. The forwarded text
 * is what the reader sees — the expanded text when this message is the
 * expanded one, the record's body otherwise. The picker sends on row
 * activation and cancels on BACK (ui_messaging.c); the source chat is
 * excluded there (forwarding a message to its own thread is noise). */
static void conv_start_forward(void)
{
    if (g_sel < 0 || g_sel >= g_count) {
        return;
    }
    const ui_message_t *m = &g_cur.msgs[g_sel];
    const char *text = m->body;
    if (g_expanded == g_sel && s_expand_uid == g_uid &&
        s_expand_seq == m->seq && s_expand_buf[0]) {
        text = s_expand_buf;
    }
    ui_messaging_forward_start(text, g_uid);
    ui_shell_push_screen(UI_SCREEN_CHATLIST);
}

/* Leg 3: a tap on a bubble selects it and — when the message carries more
 * text than the record shows — toggles its expansion. The finger and the
 * D-pad land on the same state; a tap on a whole message only selects. */
static void on_bubble_tap(lv_event_t *e)
{
    lv_obj_t *b = lv_event_get_target(e);
    int idx = -1;
    for (int i = 0; i < UI_CHATVIEW_POOL_SLOTS; i++) {
        /* The finger lands on the DEEPEST object under the pointer — the
         * body label, the group sender line, or the bubble itself — and
         * the event bubbles up to the bubble's callback with that target.
         * Any of the three IS the slot: matching the bubble alone made
         * real-input taps die silently (Eli's web retest, BUG-A). */
        if (g_slots[i].bubble == b || g_slots[i].body == b ||
            g_slots[i].from == b) {
            idx = i;
            break;
        }
    }
    if (idx < 0 || idx >= g_count) {
        return;
    }
    g_sel = idx;
    if (conv_toggle_expand(idx)) {
        build_chain();
    }
    conv_apply_selection();
    conv_scroll_to_selected();
}

/* A tap on the compose box (Pass 1): the finger is the keypad's way back
 * in — TYPE mode, caret at the tapped byte (the field view already placed
 * it). The one focus path syncs the strip and redraws the selection. */
static void conv_on_field_tap(ui_field_t *f, void *user)
{
    (void)user;
    if (!ui_field_focused(f)) {
        ui_compose_set_focus(true);
    }
}

/* NAV-1: scroll the thread by dy pixels (negative = up), clamped at both
 * ends — a thread never scrolls past its top or its bottom. Also the chip
 * tap's route home: scroll_to_bottom() lands the reader on the newest
 * message and the scroll event spends the pin. */
void ui_chatview_scroll(int dy)
{
    if (!g_scroll || !g_flow || dy == 0) {
        return;
    }
    int view_h = lv_obj_get_height(g_scroll);
    int max_y = lv_obj_get_height(g_flow) - view_h;
    if (max_y < 0) {
        max_y = 0;
    }
    int y = lv_obj_get_scroll_y(g_scroll) + dy;
    if (y < 0) {
        y = 0;
    }
    if (y > max_y) {
        y = max_y;
    }
    lv_obj_scroll_to_y(g_scroll, y, LV_ANIM_OFF);
}

int ui_chatview_scroll_y(void)
{
    return g_scroll ? lv_obj_get_scroll_y(g_scroll) : 0;
}

int ui_chatview_new_pending(void)
{
    return g_pending_new;
}

bool ui_chatview_chip_shown(void)
{
    return g_new_chip && !lv_obj_has_flag(g_new_chip, LV_OBJ_FLAG_HIDDEN);
}

/* Show/hide/resize the pin from g_pending_new. Called from layout (the chip
 * follows the scroll area), the refresh (the count changed) and the chip's
 * own tap. Steady state: text into a static buffer, geometry into set_pos —
 * no widget is created or destroyed here. */
static void new_chip_sync(void)
{
    if (!g_new_chip || !g_scroll || !g_chip_text) {
        return;
    }
    if (g_pending_new <= 0) {
        lv_obj_add_flag(g_new_chip, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_font_t *body_f = ui_font_body_m();
    int line_h = lv_font_get_line_height(body_f);
    snprintf(g_chip_buf, sizeof g_chip_buf, "%d new", g_pending_new);
    lv_point_t tsz, asz;
    lv_text_get_size(&tsz, g_chip_buf, body_f, 0, 0,
                     LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&asz, I_ARROW_DOWN, ui_font_icon_s(), 0, 0,
                     LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int pad = UI_BUBBLE_PAD;
    int gap = 4;
    int w = pad + asz.x + gap + tsz.x + pad;
    int h = line_h + 2 * pad - 4;
    lv_label_set_text_static(g_chip_text, g_chip_buf);
    lv_obj_set_size(g_new_chip, w, h);
    lv_obj_set_pos(g_chip_arrow, pad, (h - asz.y) / 2);
    lv_obj_set_pos(g_chip_text, pad + asz.x + gap, (h - line_h) / 2);
    /* Bottom-right of the thread area, clear of the compose row. */
    int scroll_bottom = lv_obj_get_y(g_scroll) + lv_obj_get_height(g_scroll);
    lv_obj_set_pos(g_new_chip,
                   UI_PANEL_W - w - UI_BUBBLE_INSET_X,
                   scroll_bottom - h - UI_BUBBLE_INSET_X);
    lv_obj_clear_flag(g_new_chip, LV_OBJ_FLAG_HIDDEN);
}

/* The chip's tap: the pin is spent — jump to the newest message. A drag
 * that started on the chip is not a tap (the same guard the header uses). */
static void on_new_chip_tap(lv_event_t *e)
{
    if (lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;
    }
    g_pending_new = 0;
    new_chip_sync();
    scroll_to_bottom();
}

static void conv_sd_chip_eval(void);   /* fwd: defined in the F5c block */

/* The reader reached the bottom by their own hand: everything the pin
 * counted is now in view — spend it. The refresh's own transient bottom
 * (open() parks at the bottom, then the held position is restored) is
 * guarded by g_refreshing, so a held reader never loses their pin to the
 * re-read. F5c: the same event edge-trigger the SD chip's evaluation. */
static void on_scroll_event(lv_event_t *e)
{
    (void)e;
    if (g_refreshing) {
        return;
    }
    /* N18: a reader who scrolls away from the bottom holds their place —
     * a late cold-window resolve lands them back only while they never
     * left. */
    if (g_scroll && g_flow) {
        int view_h = lv_obj_get_height(g_scroll);
        int y = lv_obj_get_scroll_y(g_scroll);
        if (y + view_h < lv_obj_get_height(g_flow) - 2) {
            g_reader_held = true;
        }
    }
    if (g_pending_new > 0) {
        int view_h = lv_obj_get_height(g_scroll);
        int y = lv_obj_get_scroll_y(g_scroll);
        if (y + view_h >= lv_obj_get_height(g_flow) - 2) {
            g_pending_new = 0;
            new_chip_sync();
        }
    }
    conv_sd_chip_eval();
}

/* Anchor the compose row at the bottom of the page and give the thread the
 * space above it. The row reports its own height (field line, plus the T9
 * ribbon while a word is composed, plus the mic row in an empty field).
 * Leg 3: while a reply is pending, the quote banner takes one body line
 * between the thread and the row — the thread gives that line up. */
static void layout_page(void)
{
    if (!g_root) {
        return;
    }
    int h = conv_page_h();
    lv_obj_set_size(g_root, UI_PANEL_W, h);
    ui_compose_anchor(h);
    int compose_y = h - ui_compose_height();
    int banner_h = 0;
    if (g_reply_banner &&
        !lv_obj_has_flag(g_reply_banner, LV_OBJ_FLAG_HIDDEN)) {
        banner_h = (int)lv_obj_get_height(g_reply_banner);
    }
    if (g_reply_banner) {
        lv_obj_set_pos(g_reply_banner, 0, compose_y - banner_h);
    }
    int body = compose_y - banner_h - UI_CONV_HDR_H;
    if (body < 0) {
        body = 0;
    }
    lv_obj_set_size(g_scroll, UI_PANEL_W, body);
    scroll_to_bottom();
    new_chip_sync();   /* the pin follows the thread area's geometry */
}

/* Leg 3: the reply quote banner — one line above the compose row (the
 * thread yields a line while it shows). Text goes through a static buffer:
 * showing/hiding the banner is an event, never a per-tick cost, and the
 * label never allocates. */
static char g_banner_text[56];

static void reply_banner_sync(void)
{
    if (!g_reply_banner) {
        return;
    }
    if (!ui_compose_replying()) {
        lv_obj_add_flag(g_reply_banner, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    snprintf(g_banner_text, sizeof g_banner_text, I_COMMENT "  %s",
             ui_compose_reply_preview());
    lv_label_set_text_static(g_reply_banner, g_banner_text);
    lv_obj_clear_flag(g_reply_banner, LV_OBJ_FLAG_HIDDEN);
}

/* The compose row traded the mic row / ribbon for bar space. */
static void on_compose_change(void)
{
    layout_page();
}

/* A message was sent or recorded from the row: the thread gained a message,
 * so reload it and follow it down (a send always goes to the bottom). */
static void on_compose_sent(void)
{
    /* F5a: the uid is the identity — a send never needs to re-resolve a
     * position; the list may reorder under the user's eyes, the uid does
     * not move. A chat that left the directory ends the page on the next
     * refresh (the refresh re-resolves by id). */
    if (g_uid == DP_CHAT_UID_NONE) {
        return;
    }
    ui_chatview_open(g_uid, g_chat_name);
    /* Leg 3: the send spent the reply attachment (ui_compose cleared it);
     * the banner and the geometry follow. */
    reply_banner_sync();
    layout_page();
}

static void on_hdr_tap(lv_event_t *e)
{
    if (lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;   /* a drag that started in the header is not a tap */
    }
    if (g_back_cb) {
        g_back_cb();
    }
}

/* The pending bar's rotation frames: one bar, four orientations. */
static const char *const g_pend_frames[4] = { "|", "/", "_", "\\" };

static void pend_tick(lv_timer_t *t)
{
    (void)t;
    g_pend_frame = (g_pend_frame + 1) % 4;
    const char *frame = g_pend_frames[g_pend_frame];
    for (int i = 0; i < UI_CHATVIEW_POOL_SLOTS; i++) {
        if (!lv_obj_has_flag(g_slots[i].pend, LV_OBJ_FLAG_HIDDEN)) {
            lv_obj_set_style_text_font(g_slots[i].pend, ui_font_body_m(), 0);
            lv_label_set_text_static(g_slots[i].pend, frame);
        }
    }
}

/* F5c: the y the bubble chain starts at. With the loading skeleton on
 * screen (a partial window: resident messages below, the missing older
 * page's placeholder above), the chain reserves the skeleton's band; in
 * the steady state (skeleton hidden — every golden frame) this is
 * UI_BUBBLE_PAD, exactly as before. */
static int conv_chain_top(void)
{
    if (g_skeleton && !lv_obj_has_flag(g_skeleton, LV_OBJ_FLAG_HIDDEN)) {
        return UI_BUBBLE_PAD + lv_obj_get_height(g_skeleton) + 4;
    }
    return UI_BUBBLE_PAD;
}

/* F5c: show/hide the loading placeholder. The label is pre-built (build);
 * showing it is a flag clear + a static-text bind — no allocation, and the
 * widget's identity survives every show/hide cycle (the "replaced in place"
 * assertion reads exactly this). */
static void conv_show_skeleton(bool show, uint32_t seq)
{
    if (!g_skeleton) {
        return;
    }
    if (!show) {
        lv_obj_add_flag(g_skeleton, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (seq > 0) {
        snprintf(g_skel_buf, sizeof g_skel_buf,
                 "[ ··· loading #%" PRIu32 " ··· ]", seq);
    } else {
        snprintf(g_skel_buf, sizeof g_skel_buf, "[ ··· loading ··· ]");
    }
    lv_obj_set_style_text_color(g_skeleton, C_TEXT_DIM, 0);
    lv_label_set_text_static(g_skeleton, g_skel_buf);
    lv_obj_clear_flag(g_skeleton, LV_OBJ_FLAG_HIDDEN);
}

/* Lay the open chat's messages out as a bubble chain inside g_flow.
 * Every message binds to one of the pre-built pool slots — no widget is
 * created or destroyed here. */
static void build_chain(void)
{
    lv_font_t *body_f = ui_font_body_m();
    int line_h = lv_font_get_line_height(body_f);
    int max_w  = UI_PANEL_W - 2 * UI_BUBBLE_INSET_X;

    int y = conv_chain_top();
    for (int i = 0; i < g_count; i++) {
        const ui_message_t *m = &g_cur.msgs[i];
        ui_bubble_slot_t *s = &g_slots[i];

        /* Leg 2: the expanded message renders the full text — by pointer,
         * straight from s_expand_buf (the label holds the string; the pool's
         * 257 B body buffers stay untouched). Stale-proof: only when the
         * loaded buffer belongs to THIS record. */
        const char *body_txt = m->body;
        if (i == g_expanded && m->body_truncated &&
            s_expand_uid == g_uid && s_expand_seq == m->seq &&
            s_expand_buf[0] != '\0') {
            body_txt = s_expand_buf;
        }

        /* Group boundary: consecutive messages from the SAME side sit tight
         * (GAP_SAME); a change of side opens a new group (GAP_GROUP). A
         * meaningful time gap also draws a divider chip. (This branch used
         * to read msgs[-1] for the first message and take the group gap on
         * every pair, so a same-side run never grouped.) */
        if (i > 0) {
            y += (g_cur.msgs[i - 1].mine == m->mine)
                     ? UI_BUBBLE_GAP_SAME : UI_BUBBLE_GAP_GROUP;
            if (ui_msg_needs_divider(&g_cur.msgs[i - 1], m)) {
                char tbuf[24];
                ui_msg_time_fmt(m->ts, tbuf, sizeof tbuf);
                snprintf(s->div_buf, sizeof s->div_buf, "[%s]", tbuf);
                lv_obj_set_style_text_font(s->divider, body_f, 0);
                lv_label_set_text_static(s->divider, s->div_buf);
                lv_obj_set_style_base_dir(s->divider, ui_text_base_dir(s->div_buf), 0);
                lv_obj_set_style_text_color(s->divider, C_TEXT_DIM, 0);
                lv_obj_set_width(s->divider, UI_PANEL_W);
                lv_obj_align(s->divider, LV_ALIGN_TOP_MID, 0, y);
                lv_obj_clear_flag(s->divider, LV_OBJ_FLAG_HIDDEN);
                y += line_h;
            }
        }



        /* Group senders ride above the body, incoming side only. */
        bool has_from = (m->from[0] != '\0') && !m->mine;
        int from_h = has_from ? line_h : 0;

        lv_point_t sz;
        lv_text_get_size(&sz, body_txt, body_f, 0, 0,
                         max_w - 2 * UI_BUBBLE_PAD, LV_TEXT_FLAG_NONE);
        int bw = sz.x + 2 * UI_BUBBLE_PAD;
        if (bw < 48) {
            bw = 48;
        }
        if (bw > max_w) {
            bw = max_w;
        }
        int bh = sz.y + from_h + 2 * UI_BUBBLE_PAD;
        int x = m->mine ? UI_PANEL_W - UI_BUBBLE_INSET_X - bw : UI_BUBBLE_INSET_X;

        lv_obj_set_size(s->bubble, bw, bh);
        lv_obj_set_pos(s->bubble, x, y);
        lv_obj_clear_flag(s->bubble, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_radius(s->bubble, UI_BUBBLE_RADIUS, 0);
        lv_obj_set_style_bg_color(s->bubble,
                                  m->mine ? C_HIGHLIGHT : C_SURFACE, 0);
        lv_obj_set_style_bg_opa(s->bubble, LV_OPA_COVER, 0);
        lv_obj_clear_flag(s->bubble, LV_OBJ_FLAG_HIDDEN);

        if (has_from) {
            snprintf(s->from_buf, sizeof s->from_buf, "%s", m->from);
            lv_obj_set_style_text_font(s->from, body_f, 0);
            lv_label_set_text_static(s->from, s->from_buf);
            lv_obj_set_style_base_dir(s->from, ui_text_base_dir(s->from_buf), 0);
            lv_obj_set_style_text_color(s->from, C_TEXT_DIM, 0);
            lv_obj_set_size(s->from, bw - 2 * UI_BUBBLE_PAD, line_h);
            lv_obj_align(s->from, LV_ALIGN_TOP_LEFT,
                         UI_BUBBLE_PAD, UI_BUBBLE_PAD);
            lv_obj_clear_flag(s->from, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s->from, LV_OBJ_FLAG_HIDDEN);
        }

        lv_obj_set_style_text_font(s->body, body_f, 0);
        if (body_txt != m->body) {
            /* expanded: the label points at s_expand_buf directly */
            lv_label_set_text_static(s->body, body_txt);
        } else {
            snprintf(s->body_buf, sizeof s->body_buf, "%s", m->body);
            lv_label_set_text_static(s->body, s->body_buf);
        }
        lv_obj_set_style_base_dir(s->body, ui_text_base_dir(body_txt), 0);
        lv_obj_set_style_text_color(s->body,
                                    m->mine ? C_ON_HL : C_TEXT, 0);
        lv_obj_set_size(s->body, bw - 2 * UI_BUBBLE_PAD, sz.y);
        lv_label_set_long_mode(s->body, LV_LABEL_LONG_WRAP);
        /* TOP_RIGHT takes a NEGATIVE x offset to pull the right edge in by
         * the pad (positive would push it past the bubble). */
        lv_obj_align(s->body,
                     m->mine ? LV_ALIGN_TOP_RIGHT : LV_ALIGN_TOP_LEFT,
                     m->mine ? -UI_BUBBLE_PAD : UI_BUBBLE_PAD,
                     UI_BUBBLE_PAD + from_h);
        lv_obj_clear_flag(s->body, LV_OBJ_FLAG_HIDDEN);



        /* Delivery marks (outgoing WA chats only): two UI_TICK_W x
         * UI_TICK_H marks on the bottom edge, touching it, right-aligned
         * inside the padding. WAHA ack scale: PENDING shows nothing,
         * SERVER one dim mark, DEVICE two dim marks, READ/PLAYED two
         * ON_HIGHLIGHT marks (PLAYED is rendered as READ — at this size there
         * is no room for a separate "played" glyph, and a played note
         * has at least been read). SMS chats get none of this. A FAILED
         * bubble (#25) carries an attention mark instead of ticks: the send
         * never reached the peer, so there is no delivery to show. */
        if (m->mine && !g_sms) {
            if (m->ack == UI_MSG_ACK_FAILED) {
                lv_point_t fsz;
                lv_text_get_size(&fsz, "!", body_f, 0, 0,
                                 LV_COORD_MAX, LV_TEXT_FLAG_NONE);
                lv_obj_set_style_text_font(s->fail, body_f, 0);
                lv_label_set_text_static(s->fail, "!");
                lv_obj_set_style_base_dir(s->fail, LV_BASE_DIR_LTR, 0);
                lv_obj_set_style_text_color(s->fail, C_ACCENT, 0);
                lv_obj_set_size(s->fail, fsz.x, line_h);
                lv_obj_set_pos(s->fail, bw - UI_BUBBLE_PAD - fsz.x,
                               bh - line_h);
                lv_obj_clear_flag(s->fail, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(s->pend, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(s->tick[0], LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(s->tick[1], LV_OBJ_FLAG_HIDDEN);
            } else if (m->ack != UI_MSG_ACK_LOCAL) {
                lv_obj_add_flag(s->fail, LV_OBJ_FLAG_HIDDEN);
                int n_marks = (m->ack >= UI_MSG_ACK_SERVER) ? 1 : 0;
                if (m->ack >= UI_MSG_ACK_DEVICE) {
                    n_marks = 2;
                }
                /* Delivery marks (spec §14.9): sent/delivered = TEXT_DIM,
                 * read/played = ON_HIGHLIGHT — the role designed for text on a
                 * C_HL bubble. ACCENT is the same orange as the light C_HL
                 * bubble: on it, the marks were invisible (1.00:1). */
                lv_color_t tick_c =
                    (m->ack >= UI_MSG_ACK_READ) ? C_ON_HL : C_TEXT_DIM;
                for (int t = 0; t < 2; t++) {
                    int tx = bw - UI_BUBBLE_PAD - (t + 1) * UI_TICK_W -
                             t * UI_TICK_GAP;
                    lv_obj_set_size(s->tick[t], UI_TICK_W, UI_TICK_H);
                    /* Touch the bubble's bottom edge. */
                    lv_obj_set_pos(s->tick[t], tx, bh - UI_TICK_H);
                    lv_obj_set_style_bg_color(s->tick[t], tick_c, 0);
                    lv_obj_set_style_bg_opa(s->tick[t], LV_OPA_COVER, 0);
                    if (t >= n_marks) {
                        lv_obj_add_flag(s->tick[t], LV_OBJ_FLAG_HIDDEN);
                    } else {
                        lv_obj_clear_flag(s->tick[t], LV_OBJ_FLAG_HIDDEN);
                    }
                }

                /* An unsent (PENDING) message shows a single rotating bar in
                 * the mark slot: "|" "/" "_" "\" cycling, one turn per
                 * second. Harness runs pin it to the first frame so golden
                 * frames are reproducible. */
                if (m->ack == UI_MSG_ACK_PENDING) {
                    lv_point_t psz;
                    lv_text_get_size(&psz, g_pend_frames[0], body_f, 0, 0,
                                     LV_COORD_MAX, LV_TEXT_FLAG_NONE);
                    lv_obj_set_style_text_font(s->pend, body_f, 0);
                    lv_label_set_text_static(s->pend, g_pend_frames[0]);
                    lv_obj_set_style_base_dir(s->pend, LV_BASE_DIR_LTR, 0);
                    lv_obj_set_style_text_color(s->pend, C_TEXT_DIM, 0);
                    lv_obj_set_size(s->pend, psz.x, line_h);
                    lv_obj_set_pos(s->pend, bw - UI_BUBBLE_PAD - psz.x,
                                   bh - line_h);
                    lv_obj_clear_flag(s->pend, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(s->pend, LV_OBJ_FLAG_HIDDEN);
                }
            } else {
                lv_obj_add_flag(s->fail, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(s->pend, LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(s->tick[0], LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(s->tick[1], LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            lv_obj_add_flag(s->fail, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s->pend, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s->tick[0], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s->tick[1], LV_OBJ_FLAG_HIDDEN);
        }

        y += bh;


        /* The group's timestamp under its last bubble. */
        bool last_of_group = (i == g_count - 1) ||
                             (g_cur.msgs[i + 1].mine != m->mine);
        if (last_of_group) {
            ui_msg_time_fmt(m->ts, s->time_buf, sizeof s->time_buf);
            lv_point_t tsz;
            /* max_width must be COORD_MAX, not 0: a zero width makes
             * lv_text_get_next_line() return only the FIRST letter. */
            lv_text_get_size(&tsz, s->time_buf, body_f, 0, 0,
                             LV_COORD_MAX, LV_TEXT_FLAG_NONE);
            lv_obj_set_style_text_font(s->time, body_f, 0);
            lv_label_set_text_static(s->time, s->time_buf);
            lv_obj_set_style_base_dir(s->time, ui_text_base_dir(s->time_buf), 0);
            lv_obj_set_style_text_color(s->time, C_TEXT_DIM, 0);
            /* Match the original freshly-created label's AUTO width
             * without relying on the pre-built 48 px default at that
             * build, which truncates long timestamps. */
            lv_obj_set_size(s->time, tsz.x, line_h);
            lv_obj_set_pos(s->time,
                           m->mine ? x + bw - tsz.x - 2 : UI_BUBBLE_INSET_X, y);
            lv_obj_clear_flag(s->time, LV_OBJ_FLAG_HIDDEN);
            y += line_h;
        } else {
            lv_obj_add_flag(s->time, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* Drive the pending bars: one persistent shared timer, 250 ms per
     * frame — created once at build, paused whenever nothing is pending,
     * so a steady-state refresh performs zero allocations. */
    bool any_pend = false;
    if (!ui_shell_clock_frozen()) {
        for (int i = 0; i < g_count; i++) {
            if (!lv_obj_has_flag(g_slots[i].pend, LV_OBJ_FLAG_HIDDEN)) {
                any_pend = true;
                break;
            }
        }
    }
    if (g_pend_timer) {
        if (any_pend) {
            lv_timer_resume(g_pend_timer);
        } else {
            lv_timer_pause(g_pend_timer);
        }
    }

    y += UI_BUBBLE_PAD;
    lv_obj_set_height(g_flow, y);

    /* Pass 1: the selection edge follows the rebuilt chain (the slots were
     * re-bound above; g_sel names the selected message, or nothing). The
     * rebuilt slots wear fresh pre-set borders, so the drawn-state cache is
     * invalidated and the apply redraws unconditionally. */
    s_drawn_nav = -1;
    conv_apply_selection();
}

/* A chat with no messages: an honest centred line, not a fake thread. */
static void build_empty(void)
{
    if (g_empty) {
        lv_obj_clear_flag(g_empty, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_font(g_empty, ui_font_body_m(), 0);
        lv_obj_set_style_text_color(g_empty, C_TEXT_DIM, 0);
        lv_obj_set_height(g_flow,
                          2 * UI_BUBBLE_PAD + lv_font_get_line_height(ui_font_body_m()));
    }
}

/* ---- F5c: the visible-degradation render path ------------------------ */

/* Acquire the open chat's window, releasing the previous one's page pins
 * first. The status lives in g_win.status; the return value is the count
 * (model_messages_acquire_window's contract). */
static dp_win_status_t conv_acquire(chat_uid_t uid)
{
    g_acquire_count++;   /* N18 seam: every acquire is observable */
    model_messages_window_release(&g_win);
    (void)model_messages_acquire_window(uid, 0, UI_MSG_MAX_PER_CHAT, &g_win);
    return g_win.status;
}

/* The SD divider chip: shown once per contiguous scroll into unavailable
 * territory (SD gone, older history exists above the window, the reader is
 * at the thread's top), hidden the moment any condition lapses. Edge-
 * triggered on the scroll event — never re-evaluated per frame. */
static void conv_sd_chip_eval(void)
{
    if (!g_sd_chip || !g_scroll) {
        return;
    }
    bool sd_gone = !hal_storage_present(HAL_STORAGE_SD);
    /* S3b/M20d: an EMPTY thread is trivially "at the top" — there is
     * nothing to scroll, so the stale scroll offset a previous chat
     * left behind must not suppress the chip. The chip announces
     * unreachable older history; with zero resident messages the reader
     * is by definition at the only position the thread has. */
    bool at_top  = lv_obj_get_scroll_y(g_scroll) <= 2 || g_count == 0;
    bool want    = sd_gone && g_has_older && g_open && at_top;
    if (want == g_sd_chip_shown) {
        return;
    }
    g_sd_chip_shown = want;
    if (want) {
        lv_obj_clear_flag(g_sd_chip, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(g_sd_chip, LV_OBJ_FLAG_HIDDEN);
    }
}

/* Render the acquired window (g_win) per its status — the single place the
 * conversation decides between chain, skeleton, and empty state. Manages
 * the 50 ms re-acquire loop: resumed while LOADING, paused on any terminal
 * status. Steady state (DP_WIN_OK, SD present) is byte-identical to the
 * old façade path: skeleton hidden, chain from conv_chain_top(). */
static void conv_render(void)
{
    dp_win_status_t st = g_win.status;
    g_sd_absent   = !hal_storage_present(HAL_STORAGE_SD);
    /* S3b/M20(d): MEDIA_ABSENT means the history EXISTS but is
     * unreachable (SD gone) — that is "older history above", exactly
     * what the chip announces. Without this the chip stayed hidden and
     * the view fell through to "No messages", the lie the
     * visible-degradation contract forbids. */
    g_has_older   = (g_win.first_seq > 1 || st == DP_WIN_MEDIA_ABSENT);
    g_win_loading = (st == DP_WIN_LOADING);
    g_last_seq    = g_win.last_seq;

    int n = 0;
    if (st == DP_WIN_OK || st == DP_WIN_LOADING || st == DP_WIN_MEDIA_ABSENT) {
        n = model_messages_window_to_msgs(&g_win, &g_cur);
    }
    g_count = n;
    /* Leg 2: a refresh that shrank the chain retires the expansion with
     * the messages it belonged to. */
    if (g_expanded >= g_count) {
        g_expanded = -1;
        reader_close();
    }

    if (st == DP_WIN_LOADING) {
        /* A fetch is in flight. The skeleton marks the missing band — above
         * a partial chain when some messages are already resident, alone
         * when nothing is — and the retry loop runs until it lands. */
        conv_show_skeleton(true, g_win.first_seq ? g_win.first_seq
                                                 : g_win.last_seq);
        if (n > 0) {
            g_open = true;
            clear_chain();
            build_chain();
        } else {
            g_open = false;
            clear_chain();
            lv_obj_set_height(g_flow,
                2 * UI_BUBBLE_PAD + lv_obj_get_height(g_skeleton));
        }
        if (g_load_timer) {
            lv_timer_resume(g_load_timer);
            g_load_loop_live = true;
        }
    } else {
        /* Terminal: nothing in flight. Skeleton down, loop stopped. */
        conv_show_skeleton(false, 0);
        if (g_load_timer) {
            lv_timer_pause(g_load_timer);
            g_load_loop_live = false;
        }
        if (st == DP_WIN_MEDIA_ABSENT) {
            /* S3b/M20(d): unreachable history. Never claim "No
             * messages" — the chain shows whatever is resident (often
             * nothing) and the SD chip carries the state. clear_chain()
             * hides the empty label, so skipping build_empty() here is
             * what keeps "No messages" off screen. */
            g_open = true;
            clear_chain();
            if (n > 0) {
                build_chain();
            }
        } else if (st == DP_WIN_EMPTY || n == 0) {
            g_open = false;
            clear_chain();
            build_empty();
        } else {
            g_open = true;
            clear_chain();
            build_chain();
        }
    }
    conv_sd_chip_eval();
}

/* The 50 ms re-acquire loop: while the window is LOADING, re-read it until
 * the worker's completion lands, then render and stop (conv_render pauses
 * the timer on any terminal status).
 *
 * N18: the loop is BOUNDED. A persistent DP_PAGE_ERR_QUOTA or an SD I/O
 * failure keeps reporting DP_WIN_LOADING forever; an uncapped loop would
 * spin at 20 Hz forever (the toast storm the audit measured). After
 * CONV_LOAD_RETRY_MAX consecutive LOADING attempts (~2 s at the 50 ms
 * period) the loop stops and the honest skeleton stays on screen; any
 * later open()/on_show() restarts it with a fresh budget.
 *
 * N18: when a LOADING window RESOLVES while the reader never left the
 * bottom, the page lands on the NEWEST message — the skeleton's position
 * (the top, the oldest resident message) must not strand the reader. A
 * reader who scrolled up (g_reader_held) keeps their place. */
#define CONV_LOAD_RETRY_MAX 40

static void conv_load_retry_cb(lv_timer_t *t)
{
    (void)t;
    if (g_uid == DP_CHAT_UID_NONE) {
        g_load_loop_live = false;
        lv_timer_pause(t);
        return;
    }
    bool was_loading = g_win_loading;
    conv_acquire(g_uid);
    if (g_win.status == DP_WIN_LOADING) {
        if (g_load_retries >= CONV_LOAD_RETRY_MAX) {
            /* The budget is spent: the loop stays dead until a
             * open()/on_show() resets the counter. */
            g_load_loop_live = false;
            lv_timer_pause(t);
            return;
        }
        g_load_retries++;
    } else {
        g_load_retries = 0;
    }
    conv_render();
    if (was_loading && g_win.status != DP_WIN_LOADING && g_open &&
        !g_reader_held) {
        /* The chain's new height is a deferred style computation — force
         * the layout pass before reading it, or the bottom lands on the
         * skeleton band's stale height and the reader stays stranded. */
        lv_obj_update_layout(g_flow);
        scroll_to_bottom();
    }
}

void ui_chatview_open(chat_uid_t uid, const char *name)
{
    /* Leg 1: only a FRESH open (a different chat, or none open before)
     * lands in NAV. The refresh paths re-open the SAME uid — above all
     * on_compose_sent, which re-resolves the page after every send: a
     * send must not throw the reader out of the compose box (the caps
     * would flip DELETE -> OPTIONS after every message). Same chat keeps
     * its mode; a different chat opens in NAV with a fresh draft. */
    const bool fresh_open = (uid != g_uid) || (g_uid == DP_CHAT_UID_NONE);
    if (fresh_open) {
        reader_close();
    }
    clear_chain();
    g_count = 0;
    g_open = false;
    g_sms = ui_chat_is_sms(uid);
    /* F5a: the uid IS the identity — no stored index to go stale. The id is
     * kept for the model's id-keyed calls (the open-chat pin, the read
     * receipt) and for the refresh's vanished-chat check. */
    g_chat_id[0] = '\0';
    if (uid != DP_CHAT_UID_NONE) {
        const char *cid = model_chat_id(uid);
        if (cid) {
            snprintf(g_chat_id, sizeof g_chat_id, "%s", cid);
        }
    }
    g_uid = uid;
    /* NOTIF-3: from this moment the model knows which conversation is being
     * read — a fresh message in it must not badge (sync.c's gate). The pin
     * is spent by a real visit: the reader lands at the bottom, everything
     * is in view. (The refresh re-reads under a guard and restores the
     * held pin itself.) */
    model_chats_set_open(g_chat_id[0] ? g_chat_id : NULL);
    g_pending_new = 0;
    /* N18: a new open gets a fresh retry budget and a fresh reader — the
     * previous chat's held position must not carry over. */
    g_load_retries = 0;
    g_reader_held = false;
    /* Copy through a local first: the refresh path passes g_chat_name
     * itself, and snprintf() with the same buffer as source and
     * destination is undefined — it blanked the header name on every
     * transport event, a send, or a refresh of the open chat. */
    char keep[UI_CHAT_NAME_LEN];
    snprintf(keep, sizeof keep, "%s", name ? name : "");
    snprintf(g_chat_name, sizeof g_chat_name, "%s", keep);

    lv_obj_set_style_text_font(g_name, ui_font_title(), 0);
    lv_label_set_text_static(g_name, g_chat_name);
    lv_obj_set_style_base_dir(g_name, ui_text_base_dir(g_chat_name), 0);

    /* F5c: the window API, never the blocking façade. A cold page reports
     * DP_WIN_LOADING and renders the skeleton (re-acquired on the 50 ms
     * loop until the worker's completion lands); an SD-gone chat reports
     * DP_WIN_MEDIA_ABSENT and renders its hot tail honestly. */
    conv_acquire(uid);
    conv_render();
    ui_compose_set_chat(uid);   /* a DIFFERENT chat: fresh draft */
    layout_page();
    /* Pass 1 / Leg 1 landed a fresh open in NAV; Eli reversed it (10/12
     * 00:49, direct order — the spec override is recorded in the commit):
     * a fresh open lands in TYPE, the compose row focused. A same-chat
     * refresh keeps the reader's mode. */
    if (fresh_open && uid != DP_CHAT_UID_NONE) {
        conv_enter_type();
    }
}

/* Re-load the open conversation from the model (a transport event was
 * applied while it was on screen). Two rules, both issue #35 item 8:
 *
 *   - a chat opened while EMPTY still refreshes: it has no g_open state to
 *     lose, so its first arriving message must land in the page;
 *   - a reader who had scrolled up keeps their position — only a view that
 *     was already at the bottom follows the new message down.
 */
void ui_chatview_refresh(void)
{
    if (!g_root || g_uid == DP_CHAT_UID_NONE) {
        return;   /* nothing has ever been opened in this page */
    }

    /* F5a: the uid is stable — but a chat can still LEAVE the directory (a
     * live reset, a demotion's slot clear). A JSON-fixture chat has no id
     * and no directory entry; it keeps its (empty) conversation honestly. */
    if (g_chat_id[0]) {
        chat_uid_t uid = model_chat_uid_by_id(g_chat_id);
        if (uid == DP_CHAT_UID_NONE) {
            /* F5c: the open chat left — drop its window pins, stop the
             * re-acquire loop, and clear every degradation affordance. */
            model_messages_window_release(&g_win);
            if (g_load_timer) {
                lv_timer_pause(g_load_timer);
                g_load_loop_live = false;
            }
            conv_show_skeleton(false, 0);
            g_win_loading = false;
            g_sd_absent = false;
            g_has_older = false;
            g_last_seq = 0;
            g_sd_chip_shown = false;
            if (g_sd_chip) {
                lv_obj_add_flag(g_sd_chip, LV_OBJ_FLAG_HIDDEN);
            }
            clear_chain();
            g_count = 0;
            g_open = false;
            g_uid = DP_CHAT_UID_NONE;
            g_chat_id[0] = '\0';
            model_chats_set_open(NULL);   /* the open chat is gone */
            build_empty();
            ui_compose_set_chat(DP_CHAT_UID_NONE);
            return;
        }
        g_uid = uid;
    }

    int keep_y = -1;
    if (g_open && g_scroll && g_flow) {
        int view_h    = lv_obj_get_height(g_scroll);
        int content_h = lv_obj_get_height(g_flow);
        int y         = lv_obj_get_scroll_y(g_scroll);
        if (y + view_h < content_h - 2) {
            keep_y = y;   /* scrolled up: hold the reading position */
        }
    }

    /* NOTIF-3: the pin survives the re-read, and what the thread gained
     * above a held viewport is counted here — open() below parks at the
     * bottom and spends the pin, so the held count is carried around it and
     * the gain is added back after the reading position is restored.
     *
     * The thread is a WINDOW (UI_CHATVIEW_POOL_SLOTS == the per-chat cap):
     * below capacity the count grows with every arrival; AT capacity a new
     * message evicts the oldest and the count cannot — so the tail id is
     * compared too: a changed tail means the reader missed at least one
     * message above the viewport. */
    int keep_pending = g_pending_new;
    /* F5c: the pin counts by msg_seq, exactly. The thread is a capped
     * window, so a count delta under-counts once it rolls past capacity;
     * the newest seq is immune to the cap — every arrival advances it by
     * one, however full the window. */
    uint32_t seq_before = g_last_seq;

    g_refreshing = true;
    ui_chatview_open(g_uid, g_chat_name);

    if (keep_y >= 0) {
        lv_obj_scroll_to_y(g_scroll, keep_y, LV_ANIM_OFF);
        g_reader_held = true;   /* N18: a restored reading position holds */
    }
    g_refreshing = false;

    /* S6/M20a: a LOADING window is a TRANSIENT state — its skeleton
     * means the reader has NOT seen the new messages, so the held pin
     * survives even when a short (skeleton) thread cannot report a
     * scrolled-up position and keep_y stays -1. open() above still
     * spends the pin (g_pending_new = 0); this restores it. Spend the
     * pin only on a TERMINAL window with the reader at the bottom. */
    if (keep_y >= 0 || g_win_loading) {
        /* M30: only a real resident tail is a meaningful diff base.
         * seq_before == 0 — a transient DP_WIN_LOADING, or the window
         * released while the page was hidden — would make gained the
         * whole window's seq and inflate the pin; g_last_seq <=
         * seq_before (a shrink) is not a gain. Count neither. */
        if (seq_before > 0 && g_last_seq > seq_before) {
            keep_pending += (int)(g_last_seq - seq_before);
        }
        g_pending_new = keep_pending;
        new_chip_sync();
    }
}

void ui_chatview_restyle(void)
{
    if (!g_root) {
        return;
    }
    lv_font_t *body_f = ui_font_body_m();
    lv_obj_set_style_text_font(g_caret, ui_font_icon_s(), 0);
    lv_obj_set_style_text_color(g_caret, C_TEXT_DIM, 0);
    lv_obj_set_style_text_font(g_name, ui_font_title(), 0);
    lv_obj_set_style_text_color(g_name, C_TEXT, 0);
    lv_obj_set_style_bg_color(g_hdr_line, C_BORDER, 0);
    for (int i = 0; i < UI_CHATVIEW_POOL_SLOTS; i++) {
        ui_bubble_slot_t *s = &g_slots[i];
        /* Every slot, hidden or not: a hidden widget still holds a font
           pointer, and the slot will be un-hidden by a later open. Re-bind
           the face unconditionally — the m-dependent colours follow only
           for live slots, whose message is still current. */
        lv_obj_set_style_text_font(s->body, body_f, 0);
        lv_obj_set_style_text_font(s->from, body_f, 0);
        lv_obj_set_style_text_font(s->time, body_f, 0);
        lv_obj_set_style_text_font(s->divider, body_f, 0);
        lv_obj_set_style_text_font(s->pend, body_f, 0);
        lv_obj_set_style_text_font(s->fail, body_f, 0);
        /* The selection edge obeys the theme too (Eli, 09/12): the role
         * colour re-binds on every slot, hidden or not — the build-time
         * binding would freeze the theme the page was built under, and
         * conv_apply_selection's drawn-state cache would not repaint it. */
        lv_obj_set_style_border_color(s->bubble, C_SEL_EDGE, 0);
        if (lv_obj_has_flag(s->bubble, LV_OBJ_FLAG_HIDDEN) || i >= g_count) {
            continue;
        }
        const ui_message_t *m = &g_cur.msgs[i];
        lv_obj_set_style_bg_color(s->bubble,
                                  m->mine ? C_HIGHLIGHT : C_SURFACE, 0);
        lv_obj_set_style_text_color(s->body,
                                    m->mine ? C_ON_HL : C_TEXT, 0);
        if (m->mine) {
            /* sent/delivered = TEXT_DIM, read/played = ON_HIGHLIGHT — the
             * role designed for text on a C_HL bubble (spec §14.9). */
            lv_color_t tick_c =
                (m->ack >= UI_MSG_ACK_READ) ? C_ON_HL : C_TEXT_DIM;
            for (int t = 0; t < 2; t++) {
                lv_obj_set_style_bg_color(s->tick[t], tick_c, 0);
                lv_obj_set_style_bg_opa(s->tick[t], LV_OPA_COVER, 0);
            }
        }
        lv_obj_set_style_text_color(s->pend, C_TEXT_DIM, 0);
        lv_obj_set_style_text_color(s->fail, C_ACCENT, 0);
        lv_obj_set_style_text_color(s->from, C_TEXT_DIM, 0);
        lv_obj_set_style_text_color(s->time, C_TEXT_DIM, 0);
        lv_obj_set_style_text_color(s->divider, C_TEXT_DIM, 0);
    }
    if (g_empty) {
        lv_obj_set_style_text_font(g_empty, body_f, 0);
        lv_obj_set_style_text_color(g_empty, C_TEXT_DIM, 0);
    }
    /* F5c: the skeleton and the SD chip wear the same dim-text roles. */
    if (g_skeleton) {
        lv_obj_set_style_text_font(g_skeleton, body_f, 0);
        lv_obj_set_style_text_color(g_skeleton, C_TEXT_DIM, 0);
    }
    if (g_sd_chip) {
        lv_obj_set_style_bg_color(g_sd_chip, C_SURFACE, 0);
        lv_obj_set_style_border_color(g_sd_chip, C_BORDER, 0);
    }
    if (g_sd_chip_text) {
        lv_obj_set_style_text_font(g_sd_chip_text, body_f, 0);
        lv_obj_set_style_text_color(g_sd_chip_text, C_TEXT_DIM, 0);
    }
    /* Leg 3: the reply banner wears the same dim-body roles — and like
     * every widget here it re-binds UNCONDITIONALLY: a hidden banner still
     * holds a font pointer, and an evicted face would leave it dangling
     * (the m8 eviction sweep aborts on exactly that). */
    if (g_reply_banner) {
        lv_obj_set_style_text_font(g_reply_banner, body_f, 0);
        lv_obj_set_style_text_color(g_reply_banner, C_TEXT_DIM, 0);
        lv_obj_set_style_bg_color(g_reply_banner, C_SURFACE, 0);
    }
    if (g_new_chip) {
        /* The pin wears the same roles as the row badges: accent on
         * surface, bordered like a bubble. */
        lv_obj_set_style_text_font(g_chip_arrow, ui_font_icon_s(), 0);
        lv_obj_set_style_text_color(g_chip_arrow, C_ACCENT, 0);
        lv_obj_set_style_text_font(g_chip_text, body_f, 0);
        lv_obj_set_style_text_color(g_chip_text, C_ACCENT, 0);
        lv_obj_set_style_bg_color(g_new_chip, C_SURFACE, 0);
        lv_obj_set_style_border_color(g_new_chip, C_BORDER, 0);
    }
    if (g_reader) {
        lv_obj_set_style_bg_color(g_reader, C_BG, 0);
        lv_obj_set_style_border_color(g_reader, C_BORDER, 0);
    }
    if (g_reader_hdr) {
        lv_obj_set_style_text_font(g_reader_hdr, body_f, 0);
        lv_obj_set_style_text_color(g_reader_hdr, C_ACCENT, 0);
        lv_obj_set_style_bg_color(g_reader_hdr, C_SURFACE, 0);
        lv_obj_set_style_border_color(g_reader_hdr, C_BORDER, 0);
    }
    if (g_reader_lbl) {
        lv_obj_set_style_text_font(g_reader_lbl, body_f, 0);
        lv_obj_set_style_text_color(g_reader_lbl, C_TEXT, 0);
    }
    ui_compose_restyle();   /* the compose row's tiles and field (#25) */
}

void ui_chatview_relayout(void)
{
    if (!g_root) {
        return;
    }
    ui_compose_relayout();
    layout_page();
}

/* Raw-key hooks for the shell (ui_pages.h): the page hands every key to the
 * compose row, which owns the editor and the capture gestures. */
bool ui_chatview_key_down(hal_key_t key, uint32_t now_ms)
{
    return ui_compose_key_down(key, now_ms);
}

bool ui_chatview_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    /* Full-screen paged Reader overlay (> 4 KB messages): owns all keys
     * while open. BACK/OK closes it; LEFT/RIGHT turns pages; UP/DOWN scrolls
     * the current page and turns pages at the ends. */
    if (g_reader_open) {
        if (key == HAL_KEY_SHOULDER_R || key == HAL_KEY_OK) {
            reader_close();
            g_expanded = -1;
            conv_apply_selection();
            return true;
        }
        if (key == HAL_KEY_RIGHT) {
            if (g_reader_page + 1 < g_reader_pages) {
                reader_load_page(g_reader_page + 1);
            }
            return true;
        }
        if (key == HAL_KEY_LEFT) {
            if (g_reader_page > 0) {
                reader_load_page(g_reader_page - 1);
            }
            return true;
        }
        if (key == HAL_KEY_DOWN && g_reader_scroll) {
            if (lv_obj_get_scroll_bottom(g_reader_scroll) <= 0) {
                if (g_reader_page + 1 < g_reader_pages) {
                    reader_load_page(g_reader_page + 1);
                }
            } else {
                lv_obj_scroll_by_bounded(g_reader_scroll, 0, -64, LV_ANIM_OFF);
            }
            return true;
        }
        if (key == HAL_KEY_UP && g_reader_scroll) {
            if (lv_obj_get_scroll_top(g_reader_scroll) <= 0) {
                if (g_reader_page > 0) {
                    reader_load_page(g_reader_page - 1);
                }
            } else {
                lv_obj_scroll_by_bounded(g_reader_scroll, 0, 64, LV_ANIM_OFF);
            }
            return true;
        }
        return true;
    }

    /* The strip's DELETE cap (SHOULDER-L) and BACK cap (SHOULDER-R) are
     * tapped through the physical-key funnel — the actions are the page's
     * own entry points, not the raw field path (the #44 rule: a two-tap
     * Back that deactivates and keeps the draft).
     *
     * Pass 1: SHOULDER-L is mode-dependent. TYPE -> the field's delete
     * path. NAV -> DECLINE: the shell's own keymap path (the NAV keymap
     * binds ACT_OPEN_OPTIONS) opens the chat options sidebar through the
     * standard do_action — the page does not re-implement navigation. */
    if (key == HAL_KEY_SHOULDER_L) {
        if (ui_chatview_mode() == CHAT_MODE_NAV) {
            return false;   /* the shell opens the options sidebar */
        }
        ui_compose_delete_tap();
        return true;
    }
    if (key == HAL_KEY_SHOULDER_R) {
        /* Leg 3: BACK cancels a pending reply quote first — the reader
         * backed out of answering, and the page stays (this IS tap one of
         * the two-tap rule; tap two leaves as always). */
        if (ui_compose_replying()) {
            conv_cancel_reply();
            return true;
        }
        /* Leg 2: BACK #1 collapses an expanded message BEFORE it leaves
         * the screen — the two-tap rule keeps its shape (collapse, then
         * exit). With nothing expanded BACK is the page's exit as always. */
        if (ui_chatview_mode() == CHAT_MODE_NAV && g_expanded >= 0) {
            conv_toggle_expand(g_expanded);   /* g_expanded == idx: collapse */
            build_chain();
            conv_scroll_to_selected();
            return true;
        }
        ui_compose_back_tap();
        return true;
    }
    /* Leg 3: in NAV, RIGHT/LEFT are the side actions — RIGHT answers the
     * selected message (quote banner + TYPE), LEFT forwards it (the chat
     * list opens as the target picker). An empty thread has nothing to
     * answer or forward: the keys fall through. */
    if (ui_chatview_mode() == CHAT_MODE_NAV && g_sel >= 0 &&
        (key == HAL_KEY_RIGHT || key == HAL_KEY_LEFT)) {
        if (key == HAL_KEY_RIGHT) {
            conv_start_reply();
        } else {
            conv_start_forward();
        }
        return true;
    }
    /* Leg 2 + Eli #1 (10/12): in NAV, OK is the PAGE's key — it toggles
     * the selected message's expansion, and it NEVER falls through to the
     * compose row: that fall-through was the "OK starts a voice note while
     * reading" report. A message whose whole text is visible is not
     * expandable; OK on it is an honest no-op, not a voice note. */
    if (key == HAL_KEY_OK && ui_chatview_mode() == CHAT_MODE_NAV) {
        if (g_sel >= 0 && conv_toggle_expand(g_sel)) {
            build_chain();
            conv_apply_selection();
            conv_scroll_to_selected();
        }
        return true;
    }
    /* Pass 1: in NAV mode UP/DOWN are the reading keys — they walk the
     * message selection (one step per press, one per §14.8 repeat tick;
     * the view scrolls to keep the selected bubble visible). In TYPE mode
     * they are the field's own keys (caret line, word composition) and
     * fall through to the compose row untouched. */
    /* Eli #3 (10/12): in TYPE, UP when the caret cannot go further up —
     * empty field, or the caret already on the first line — leaves TYPE
     * and enters NAV on the BOTTOM-MOST VISIBLE message (not blindly the
     * newest: the reader is done with the keyboard and wants to read what
     * is on screen). */
    if (key == HAL_KEY_UP && ui_chatview_mode() == CHAT_MODE_TYPE) {
        if (ui_compose_field_empty() ||
            ui_field_caret_at_top(ui_compose_field())) {
            int bottom = conv_bottom_visible();
            ui_compose_set_focus(false);
            g_sel = bottom;
            conv_apply_selection();
            ui_shell_typing_sync(ui_compose_field());
            return true;
        }
    }
    if ((key == HAL_KEY_UP || key == HAL_KEY_DOWN) &&
        ui_chatview_nav_zone() == NAV_ZONE_THREAD) {
        /* Eli #4 (10/12): in NAV, DOWN when the selection is already on
         * the bottom of the list leaves NAV and focuses the compose row —
         * the symmetric complement of #3. */
        if (key == HAL_KEY_DOWN && g_count > 0 && g_sel >= g_count - 1) {
            conv_enter_type();
            return true;
        }
        conv_nav_move(key == HAL_KEY_UP ? -1 : 1);
        return true;
    }

    bool consumed = ui_compose_key(key, held_ms, now_ms);
    if (consumed) {
        /* The field may have changed mode or FOCUS under the shell's feet
         * (a typing key from NAV re-focuses; the # key cycles the mode):
         * the strip must reflect it, the model must persist it, and the
         * selection border must follow the mode — the same calls the #43
         * strip makes after a consumed key. */
        ui_shell_typing_sync(ui_compose_field());
        conv_apply_selection();
    }
    return consumed;
}

/* Leg 3: the OPTIONS sidebar's command entries — the same three actions
 * the NAV face's keys carry (RIGHT reply, LEFT forward, OK expand).
 * The sidebar only opens in NAV (SHOULDER-L), so the mode check is a
 * guard, not a path. */
void ui_chatview_cmd_reply(void)
{
    if (ui_chatview_mode() != CHAT_MODE_NAV) {
        return;
    }
    conv_start_reply();
}

void ui_chatview_cmd_forward(void)
{
    if (ui_chatview_mode() != CHAT_MODE_NAV) {
        return;
    }
    conv_start_forward();
}

void ui_chatview_cmd_expand(void)
{
    if (ui_chatview_mode() != CHAT_MODE_NAV) {
        return;
    }
    if (conv_toggle_expand(g_sel)) {
        build_chain();
        conv_apply_selection();
        conv_scroll_to_selected();
    }
}

bool ui_chatview_repeatable(hal_key_t key)
{
    return ui_compose_repeatable(key);
}

lv_obj_t *ui_chatview_build(lv_obj_t *parent)
{
    g_root = lv_obj_create(parent);
    lv_obj_remove_style_all(g_root);
    lv_obj_set_size(g_root, UI_PANEL_W, conv_page_h());
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_root, LV_OBJ_FLAG_HIDDEN);

    /* The header doubles as the touch back: the strip keeps the BACK cap,
     * and the header band stays a free touch route for it. */
    g_hdr_tap = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_hdr_tap);
    lv_obj_set_size(g_hdr_tap, UI_PANEL_W, UI_CONV_HDR_H);
    lv_obj_set_pos(g_hdr_tap, 0, 0);
    lv_obj_clear_flag(g_hdr_tap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(g_hdr_tap, on_hdr_tap, LV_EVENT_RELEASED, NULL);

    g_caret = lv_label_create(g_root);
    lv_label_set_text(g_caret, I_CARET_L);
    lv_obj_set_style_text_font(g_caret, ui_font_icon_s(), 0);
    lv_obj_set_style_text_color(g_caret, C_TEXT_DIM, 0);
    lv_obj_set_pos(g_caret, UI_CONV_CARET_X, UI_CONV_CARET_Y);

    g_name = lv_label_create(g_root);
    lv_obj_set_size(g_name, UI_PANEL_W - 4 * UI_BUBBLE_INSET_X,
                    UI_CONV_HDR_H - 6);
    lv_obj_align(g_name, LV_ALIGN_TOP_LEFT, UI_CONV_NAME_X, UI_CONV_NAME_Y);
    lv_obj_set_style_text_color(g_name, C_TEXT, 0);
    lv_obj_set_style_text_font(g_name, ui_font_title(), 0);
    lv_label_set_long_mode(g_name, LV_LABEL_LONG_CLIP);
    lv_label_set_text_static(g_name, "");

    g_hdr_line = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_hdr_line);
    lv_obj_set_size(g_hdr_line, UI_PANEL_W, 1);
    lv_obj_set_pos(g_hdr_line, 0, UI_CONV_HDR_H - 1);
    lv_obj_set_style_bg_color(g_hdr_line, C_BORDER, 0);
    lv_obj_set_style_bg_opa(g_hdr_line, LV_OPA_COVER, 0);

    g_scroll = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_scroll);
    lv_obj_set_size(g_scroll, UI_PANEL_W,
                    conv_page_h() - UI_CONV_HDR_H - ui_compose_height());
    lv_obj_set_pos(g_scroll, 0, UI_CONV_HDR_H);
    lv_obj_set_scrollbar_mode(g_scroll, LV_SCROLLBAR_MODE_OFF);   /* flat */

    g_flow = lv_obj_create(g_scroll);
    lv_obj_remove_style_all(g_flow);
    lv_obj_set_width(g_flow, UI_PANEL_W);
    lv_obj_set_height(g_flow, 10);
    lv_obj_clear_flag(g_flow, LV_OBJ_FLAG_SCROLLABLE);

    /* Pre-build the whole bubble pool: one container per message slot plus
     * every child a bubble can carry, all hidden, created once here. Every
     * local style property the refresh path can touch is pre-populated at
     * build time (width/height/x/y/fonts/colors/align/base_dir): LVGL
     * reallocs a label's property array when a new prop is first set, so a
     * slot that later gains a style property inside a steady-state frame
     * would allocate. With all props present from the start, in-place
     * updates only assign values and never realloc. */
    lv_font_t *body_f = ui_font_body_m();
    int line_h = lv_font_get_line_height(body_f);
    for (int i = 0; i < UI_CHATVIEW_POOL_SLOTS; i++) {
        ui_bubble_slot_t *s = &g_slots[i];

        /* bubble container */
        s->bubble = lv_obj_create(g_flow);
        lv_obj_remove_style_all(s->bubble);
        lv_obj_set_pos(s->bubble, 0, 0);
        lv_obj_set_size(s->bubble, 48, line_h);
        lv_obj_set_style_radius(s->bubble, UI_BUBBLE_RADIUS, 0);
        lv_obj_set_style_bg_opa(s->bubble, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(s->bubble, C_SURFACE, 0);
        /* Pass 1: the selection edge's properties are PRE-SENT on every
         * slot (width 0, role colour) — applying/clearing the NAV selection
         * later is a value assignment on an existing property, never a
         * style realloc inside a steady-state frame. */
        lv_obj_set_style_border_width(s->bubble, 0, 0);
        lv_obj_set_style_border_color(s->bubble, C_SEL_EDGE, 0);
        lv_obj_clear_flag(s->bubble, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s->bubble, LV_OBJ_FLAG_HIDDEN);
        /* Leg 2: the finger reads too — a tap selects the message and
         * toggles its expansion (on_bubble_tap finds the slot by target). */
        lv_obj_add_event_cb(s->bubble, on_bubble_tap, LV_EVENT_RELEASED, NULL);

        /* sender (optional, incoming only) */
        s->from = lv_label_create(s->bubble);
        lv_label_set_long_mode(s->from, LV_LABEL_LONG_CLIP);
        lv_obj_set_pos(s->from, 0, 0);
        lv_obj_set_size(s->from, 48, line_h);
        lv_obj_set_style_text_font(s->from, body_f, 0);
        lv_obj_set_style_text_color(s->from, C_TEXT_DIM, 0);
        lv_obj_set_style_text_align(s->from, LV_TEXT_ALIGN_AUTO, 0);
        lv_obj_set_style_base_dir(s->from, LV_BASE_DIR_LTR, 0);
        lv_obj_set_style_align(s->from, LV_ALIGN_TOP_LEFT, 0);
        lv_obj_add_flag(s->from, LV_OBJ_FLAG_HIDDEN);

        /* body */
        s->body = lv_label_create(s->bubble);
        lv_label_set_long_mode(s->body, LV_LABEL_LONG_WRAP);
        lv_obj_set_pos(s->body, 0, 0);
        lv_obj_set_size(s->body, 48, line_h);
        lv_obj_set_style_text_font(s->body, body_f, 0);
        lv_obj_set_style_text_color(s->body, C_TEXT, 0);
        lv_obj_set_style_text_align(s->body, LV_TEXT_ALIGN_AUTO, 0);
        lv_obj_set_style_base_dir(s->body, LV_BASE_DIR_LTR, 0);
        lv_obj_set_style_align(s->body, LV_ALIGN_TOP_LEFT, 0);
        lv_obj_add_flag(s->body, LV_OBJ_FLAG_HIDDEN);

        /* time label (bottom of group) */
        s->time = lv_label_create(g_flow);
        lv_obj_set_pos(s->time, 0, 0);
        lv_obj_set_size(s->time, 48, line_h);
        lv_obj_set_style_text_font(s->time, body_f, 0);
        lv_obj_set_style_text_color(s->time, C_TEXT_DIM, 0);
        lv_obj_set_style_text_align(s->time, LV_TEXT_ALIGN_AUTO, 0);
        lv_obj_set_style_base_dir(s->time, LV_BASE_DIR_LTR, 0);
        lv_obj_add_flag(s->time, LV_OBJ_FLAG_HIDDEN);

        /* divider chip */
        s->divider = lv_label_create(g_flow);
        lv_obj_set_pos(s->divider, 0, 0);
        lv_obj_set_size(s->divider, UI_PANEL_W, line_h);
        lv_obj_set_style_text_font(s->divider, body_f, 0);
        lv_obj_set_style_text_color(s->divider, C_TEXT_DIM, 0);
        lv_obj_set_style_base_dir(s->divider, LV_BASE_DIR_LTR, 0);
        lv_obj_set_style_align(s->divider, LV_ALIGN_TOP_MID, 0);
        lv_obj_add_flag(s->divider, LV_OBJ_FLAG_HIDDEN);

        /* delivery ticks */
        for (int t = 0; t < 2; t++) {
            s->tick[t] = lv_obj_create(s->bubble);
            lv_obj_remove_style_all(s->tick[t]);
            lv_obj_set_pos(s->tick[t], 0, 0);
            lv_obj_set_size(s->tick[t], UI_TICK_W, UI_TICK_H);
            lv_obj_set_style_radius(s->tick[t], 0, 0);
            lv_obj_set_style_bg_color(s->tick[t], C_TEXT_DIM, 0);
            lv_obj_set_style_bg_opa(s->tick[t], LV_OPA_COVER, 0);
            lv_obj_add_flag(s->tick[t], LV_OBJ_FLAG_HIDDEN);
        }

        /* pending bar + failed mark */
        s->pend = lv_label_create(s->bubble);
        lv_obj_set_pos(s->pend, 0, 0);
        lv_obj_set_size(s->pend, 48, line_h);
        lv_obj_set_style_text_font(s->pend, body_f, 0);
        lv_obj_set_style_text_color(s->pend, C_TEXT_DIM, 0);
        lv_obj_set_style_text_align(s->pend, LV_TEXT_ALIGN_AUTO, 0);
        lv_obj_set_style_base_dir(s->pend, LV_BASE_DIR_LTR, 0);
        lv_obj_add_flag(s->pend, LV_OBJ_FLAG_HIDDEN);

        s->fail = lv_label_create(s->bubble);
        lv_obj_set_pos(s->fail, 0, 0);
        lv_obj_set_size(s->fail, 48, line_h);
        lv_obj_set_style_text_font(s->fail, body_f, 0);
        lv_obj_set_style_text_color(s->fail, C_ACCENT, 0);
        lv_obj_set_style_text_align(s->fail, LV_TEXT_ALIGN_AUTO, 0);
        lv_obj_set_style_base_dir(s->fail, LV_BASE_DIR_LTR, 0);
        lv_obj_add_flag(s->fail, LV_OBJ_FLAG_HIDDEN);

        /* BUG-A (Eli's web retest): a real finger lands on the DEEPEST
         * object under the pointer — the body label, the sender line, a
         * tick — and LVGL bubbles an event to the parent only when the
         * target carries LV_OBJ_FLAG_EVENT_BUBBLE. Without it the bubble's
         * tap callback never fired on real input: tap-to-expand existed
         * only in synthetic tests that sent the event to the bubble
         * directly. Flag every child that can be a touch target;
         * on_bubble_tap resolves any of them to the slot. */
        lv_obj_add_flag(s->from, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_flag(s->body, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_flag(s->time, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_flag(s->divider, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_flag(s->pend, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_flag(s->fail, LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_flag(s->tick[0], LV_OBJ_FLAG_EVENT_BUBBLE);
        lv_obj_add_flag(s->tick[1], LV_OBJ_FLAG_EVENT_BUBBLE);
    }

    g_empty = lv_label_create(g_flow);
    lv_label_set_text(g_empty, "No messages");
    lv_obj_set_style_text_font(g_empty, ui_font_body_m(), 0);
    lv_obj_set_style_text_color(g_empty, C_TEXT_DIM, 0);
    lv_obj_set_width(g_empty, UI_PANEL_W);
    lv_obj_align(g_empty, LV_ALIGN_TOP_MID, 0, 2 * UI_BUBBLE_PAD);
    lv_obj_add_flag(g_empty, LV_OBJ_FLAG_HIDDEN);

    /* F5c's loading placeholder: one pre-built label in the thread's own
     * column, hidden by default. Shown while the window reports LOADING;
     * its identity survives every show/hide cycle (the "replaced in place"
     * assertion reads this pointer). TEXT_DIM, static text, no allocation. */
    g_skeleton = lv_label_create(g_flow);
    lv_obj_set_style_text_font(g_skeleton, body_f, 0);
    lv_obj_set_style_text_color(g_skeleton, C_TEXT_DIM, 0);
    lv_obj_set_width(g_skeleton, UI_PANEL_W);
    lv_obj_set_style_text_align(g_skeleton, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_size(g_skeleton, UI_PANEL_W, line_h);
    lv_obj_align(g_skeleton, LV_ALIGN_TOP_MID, 0, UI_BUBBLE_PAD);
    lv_label_set_text_static(g_skeleton, "");
    lv_obj_add_flag(g_skeleton, LV_OBJ_FLAG_HIDDEN);

    /* NOTIF-3's pin: container + FA arrow + "N new", pre-built and hidden,
     * floating over the thread's bottom-right corner. The chip watches the
     * scroll area: a reader who reaches the bottom spends it (on_scroll_event). */
    g_new_chip = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_new_chip);
    lv_obj_set_size(g_new_chip, 80, line_h + 8);
    lv_obj_set_pos(g_new_chip, UI_PANEL_W - 88, UI_CONV_HDR_H + 8);
    lv_obj_set_style_bg_color(g_new_chip, C_SURFACE, 0);
    lv_obj_set_style_bg_opa(g_new_chip, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(g_new_chip, UI_BUBBLE_RADIUS, 0);
    lv_obj_set_style_border_width(g_new_chip, 1, 0);
    lv_obj_set_style_border_color(g_new_chip, C_BORDER, 0);
    lv_obj_clear_flag(g_new_chip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(g_new_chip, on_new_chip_tap, LV_EVENT_RELEASED, NULL);
    lv_obj_add_flag(g_new_chip, LV_OBJ_FLAG_HIDDEN);

    g_chip_arrow = lv_label_create(g_new_chip);
    lv_label_set_text_static(g_chip_arrow, I_ARROW_DOWN);
    lv_obj_set_style_text_font(g_chip_arrow, ui_font_icon_s(), 0);
    lv_obj_set_style_text_color(g_chip_arrow, C_ACCENT, 0);
    lv_obj_set_style_base_dir(g_chip_arrow, LV_BASE_DIR_LTR, 0);

    g_chip_text = lv_label_create(g_new_chip);
    lv_obj_set_style_text_font(g_chip_text, body_f, 0);
    lv_obj_set_style_text_color(g_chip_text, C_ACCENT, 0);
    lv_obj_set_style_base_dir(g_chip_text, LV_BASE_DIR_LTR, 0);
    lv_label_set_text_static(g_chip_text, "");

    /* F5c's SD divider chip: a pre-built banner floating at the top of the
     * thread area, hidden by default. Shown (once per contiguous scroll
     * into unavailable territory) when the SD card is gone, older history
     * exists above the window, and the reader is at the thread's top. */
    g_sd_chip = lv_obj_create(g_root);
    lv_obj_remove_style_all(g_sd_chip);
    /* Two body lines: the notice wraps at the 320 px panel width. */
    lv_obj_set_size(g_sd_chip, UI_PANEL_W, 2 * line_h + 2 * UI_BUBBLE_PAD);
    lv_obj_set_pos(g_sd_chip, 0, UI_CONV_HDR_H);
    lv_obj_set_style_bg_color(g_sd_chip, C_SURFACE, 0);
    lv_obj_set_style_bg_opa(g_sd_chip, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(g_sd_chip, 1, 0);
    lv_obj_set_style_border_color(g_sd_chip, C_BORDER, 0);
    lv_obj_clear_flag(g_sd_chip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(g_sd_chip, LV_OBJ_FLAG_HIDDEN);
    g_sd_chip_text = lv_label_create(g_sd_chip);
    lv_obj_set_style_text_font(g_sd_chip_text, body_f, 0);
    lv_obj_set_style_text_color(g_sd_chip_text, C_TEXT_DIM, 0);
    lv_label_set_long_mode(g_sd_chip_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_size(g_sd_chip_text, UI_PANEL_W - 2 * UI_BUBBLE_PAD, 2 * line_h);
    lv_obj_set_style_text_align(g_sd_chip_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(g_sd_chip_text, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text_static(g_sd_chip_text, CONV_SD_CHIP_TEXT);

    /* Leg 3: the reply quote banner — one body line above the compose row,
     * pre-built and hidden; reply_banner_sync()/layout_page() own it from
     * here. The thread yields the line while it shows (layout_page). */
    g_reply_banner = lv_label_create(g_root);
    lv_label_set_long_mode(g_reply_banner, LV_LABEL_LONG_CLIP);
    lv_obj_set_size(g_reply_banner, UI_PANEL_W, line_h + 4);
    lv_obj_set_style_text_font(g_reply_banner, body_f, 0);
    lv_obj_set_style_text_color(g_reply_banner, C_TEXT_DIM, 0);
    lv_obj_set_style_base_dir(g_reply_banner, LV_BASE_DIR_AUTO, 0);
    lv_obj_set_style_bg_color(g_reply_banner, C_SURFACE, 0);
    lv_obj_set_style_bg_opa(g_reply_banner, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_left(g_reply_banner, UI_BUBBLE_PAD, 0);
    lv_obj_set_style_pad_right(g_reply_banner, UI_BUBBLE_PAD, 0);
    lv_obj_set_style_pad_top(g_reply_banner, 2, 0);
    lv_label_set_text_static(g_reply_banner, "");
    lv_obj_add_flag(g_reply_banner, LV_OBJ_FLAG_HIDDEN);

    lv_obj_add_event_cb(g_scroll, on_scroll_event, LV_EVENT_SCROLL, NULL);

    /* The pending-bar timer is created once and paused until an outgoing
     * PENDING bubble is shown (see build_chain). */
    g_pend_timer = lv_timer_create(pend_tick, 250, NULL);
    lv_timer_pause(g_pend_timer);

    /* F5c's re-acquire loop: created once, paused. conv_render resumes it
     * while the window is LOADING and pauses it on any terminal status. */
    g_load_timer = lv_timer_create(conv_load_retry_cb, 50, NULL);
    lv_timer_pause(g_load_timer);

    /* The compose row (#25): field + STT + send, and the mic row under it. */
    ui_compose_build(g_root, UI_PANEL_W);
    ui_compose_set_on_change(on_compose_change);
    ui_compose_set_on_sent(on_compose_sent);
    /* Pass 1: the page's half of the focus handoff — every focus change
     * (typing key, BACK #1, compose-box tap) redraws the selection edge. */
    ui_compose_set_on_focus(conv_apply_selection);
    /* Pass 1: tapping the compose box is a way into TYPE mode (the field
     * view places the caret at the tapped byte, then calls this). */
    ui_field_set_tap_cb(ui_compose_field(), conv_on_field_tap, NULL);

    return g_root;
}

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h). Navigation stays      */
/* the shell's; this module owns the widgets + the key hooks.         */
/* ----------------------------------------------------------------- */

static lv_obj_t *chatview_build(void)
{
    return ui_chatview_build(ui_shell_content_area());
}

static void chatview_on_hide(void)
{
    reader_close();
    ui_compose_clear();
    /* F5c: the page is off-screen — stop the re-acquire loop so a cold
     * chat does not keep waking the UI thread in the background. The next
     * open() re-evaluates and resumes it if still LOADING. */
    if (g_load_timer) {
        lv_timer_pause(g_load_timer);
        g_load_loop_live = false;
    }
    /* M30: the page is off-screen — drop the window's page pins now.
     * Before this the hidden conversation kept its pinned cache pages
     * until the NEXT chat opened (conv_acquire releases the previous
     * window first), leaking quota for as long as no other chat was
     * opened. The next ui_chatview_open() re-acquires; release is
     * idempotent and safe on an already-released window. */
    model_messages_window_release(&g_win);
    /* NOTIF-3: the page is no longer on top — nothing is being read here
     * anymore, so a fresh message in this chat badges like any other. */
    model_chats_set_open(NULL);
}

static void chatview_on_show(void)
{
    if (g_uid != DP_CHAT_UID_NONE && g_root) {
        /* N18: on_hide released the window (M30) and paused the loop; a
         * return to the page — a BACK hop, the options screen — RE-ACQUIRES
         * the window so the thread is resident again, resumes the retry loop
         * if the window is still cold (fresh budget), and restores the
         * open-chat pin (NOTIF-3) that on_hide cleared. */
        model_chats_set_open(g_chat_id[0] ? g_chat_id : NULL);
        g_load_retries = 0;
        conv_acquire(g_uid);
        conv_render();
        /* Eli #2 (10/12): re-entering a chat lands in TYPE — the compose
         * row focused, the pre-Leg-1 focus-first behaviour. BACK #1 reaches
         * NAV when the reader wants to walk the thread. */
        conv_enter_type();
    } else {
        /* Never opened: the strip still needs to know which field it
         * tracks — the standard typing-sync call. */
        ui_shell_typing_sync(ui_compose_field());
    }
}

const ui_page_t ui_page_conv = {
    .name      = "conv",
    .screen    = UI_SCREEN_CONV,
    .kind      = UI_PAGE_KIND_EDITOR,
    .build     = chatview_build,
    .keymap    = ui_chatview_keymap,
    .options   = ui_opts_conv,
    .on_hide   = chatview_on_hide,
    .on_show   = chatview_on_show,
    .key       = ui_chatview_key,
    .key_down  = ui_chatview_key_down,
    .repeatable = ui_chatview_repeatable,
    .full_height = false,
    .relayout  = ui_chatview_relayout,
};

/* ----------------------------------------------------------------- */
/* F5c test seams — observation only, no mutation.                     */
/* ----------------------------------------------------------------- */

bool ui_chatview_skeleton_shown(void)
{
    return g_skeleton && !lv_obj_has_flag(g_skeleton, LV_OBJ_FLAG_HIDDEN);
}

bool ui_chatview_sd_chip_shown(void)
{
    return g_sd_chip && !lv_obj_has_flag(g_sd_chip, LV_OBJ_FLAG_HIDDEN);
}

/* S3b/M20(d) seam: the "No messages" empty label is on screen. A chat
 * whose history is unreachable (MEDIA_ABSENT with nothing resident) must
 * NOT claim emptiness — the SD chip carries that state instead. */
bool ui_chatview_empty_shown(void)
{
    return g_root && g_empty &&
           !lv_obj_has_flag(g_empty, LV_OBJ_FLAG_HIDDEN);
}

lv_obj_t *ui_chatview_slot_obj(int i)
{
    if (i < 0 || i >= UI_CHATVIEW_POOL_SLOTS) {
        return NULL;
    }
    return g_slots[i].bubble;
}

uint32_t ui_chatview_last_seq(void)
{
    return g_last_seq;
}

/* N18 test seams — observation only, plus one pump of the retry loop.
 * ui_chatview_test_load_retry() runs exactly one iteration of the 50 ms
 * re-acquire loop (the loop's own callback), so a test drives the cold
 * resolve deterministically instead of waiting on the timer. */
void ui_chatview_test_load_retry(void)
{
    if (g_load_timer) {
        conv_load_retry_cb(g_load_timer);
    }
}

int ui_chatview_load_retries(void)
{
    return g_load_retries;
}

bool ui_chatview_load_loop_live(void)
{
    return g_load_loop_live;
}

uint32_t ui_chatview_acquire_count(void)
{
    return g_acquire_count;
}
