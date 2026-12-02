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

#include "lvgl.h"

#include "hal/hal_mem.h"   /* DP_BIG_BSS: the loaded thread lives in PSRAM on the chip */
#include "model/chat_model.h"
#include "model/messages.h"
#include "ui_chat_view.h"
#include "ui_compose.h"     /* the compose row (#25): editor, mic, STT, send */
#include "ui_pages.h"
#include "ui_options.h"
#include "ui_icons.h"
#include "ui_keymap.h"
#include "ui_shell.h"
#include "ui_text.h"
#include "ui_theme.h"

/* Colours are ROLES (ui_theme.h); the theme table owns the values. */
#define C_SURFACE    ui_color(UI_ROLE_SURFACE)
#define C_BORDER     ui_color(UI_ROLE_BORDER)
#define C_TEXT       ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM   ui_color(UI_ROLE_TEXT_DIM)
#define C_HIGHLIGHT  ui_color(UI_ROLE_HIGHLIGHT)
#define C_ON_HL      ui_color(UI_ROLE_ON_HIGHLIGHT)
#define C_ACCENT     ui_color(UI_ROLE_ACCENT)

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

static DP_BIG_BSS ui_chat_msgs_t g_cur;
static int  g_count = 0;
static bool g_open  = false;   /* a conversation with messages is shown */
static bool g_sms   = false;   /* non-WhatsApp chat: no WA treatment    */
static int  g_idx   = -1;             /* the open chat's model index    */
static char g_chat_name[UI_CHAT_NAME_LEN];

/* The header doubles as the page's touch back: the strip's BACK cap is
 * tappable, but the header band stays a free touch route for it. The page
 * does not navigate itself — the shell hands the callback in. */
static void (*g_back_cb)(void);
static lv_obj_t *g_hdr_tap;

/* The page's contextual keymap (spec §4). The compose row (#25) owns the
 * keys it needs through the page's raw-key hooks, so the keymap only keeps
 * the caps the strip paints: SHOULDER-L DELETE and SHOULDER-R BACK. the
 * row also owns the editor (the key hook), so the cap labels are display-
 * only — the real behaviour stays in ui_compose.c's key hook and the two
 * tap paths. END goes home. */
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
    return &km_conv;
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

/* Anchor the compose row at the bottom of the page and give the thread the
 * space above it. The row reports its own height (field line, plus the T9
 * ribbon while a word is composed, plus the mic row in an empty field). */
static void layout_page(void)
{
    if (!g_root) {
        return;
    }
    int h = conv_page_h();
    lv_obj_set_size(g_root, UI_PANEL_W, h);
    ui_compose_anchor(h);
    int body = h - ui_compose_height() - UI_CONV_HDR_H;
    if (body < 0) {
        body = 0;
    }
    lv_obj_set_size(g_scroll, UI_PANEL_W, body);
    scroll_to_bottom();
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
    if (g_idx < 0) {
        return;
    }
    ui_chatview_open(g_idx, g_chat_name);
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

/* Lay the open chat's messages out as a bubble chain inside g_flow.
 * Every message binds to one of the pre-built pool slots — no widget is
 * created or destroyed here. */
static void build_chain(void)
{
    lv_font_t *body_f = ui_font_body_m();
    int line_h = lv_font_get_line_height(body_f);
    int max_w  = UI_PANEL_W - 2 * UI_BUBBLE_INSET_X;

    int y = UI_BUBBLE_PAD;
    for (int i = 0; i < g_count; i++) {
        const ui_message_t *m = &g_cur.msgs[i];
        ui_bubble_slot_t *s = &g_slots[i];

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
        lv_text_get_size(&sz, m->body, body_f, 0, 0,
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

        snprintf(s->body_buf, sizeof s->body_buf, "%s", m->body);
        lv_obj_set_style_text_font(s->body, body_f, 0);
        lv_label_set_text_static(s->body, s->body_buf);
        lv_obj_set_style_base_dir(s->body, ui_text_base_dir(s->body_buf), 0);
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

void ui_chatview_open(int chat_idx, const char *name)
{
    clear_chain();
    g_count = 0;
    g_open = false;
    g_sms = ui_chat_is_sms(chat_idx);
    g_idx = chat_idx;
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

    if (ui_chat_messages_load(chat_idx, &g_cur) == 0) {
        g_open = true;
        g_count = g_cur.count;
        build_chain();
    } else {
        build_empty();
    }
    ui_compose_set_chat(chat_idx);   /* a DIFFERENT chat: fresh draft */
    layout_page();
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
    if (!g_root || g_idx < 0) {
        return;   /* nothing has ever been opened in this page */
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

    ui_chatview_open(g_idx, g_chat_name);

    if (keep_y >= 0) {
        lv_obj_scroll_to_y(g_scroll, keep_y, LV_ANIM_OFF);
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
    /* The strip's DELETE cap (SHOULDER-L) and BACK cap (SHOULDER-R) are
     * tapped through the physical-key funnel — the actions are the page's
     * own entry points, not the raw field path (the #44 rule: a two-tap
     * Back that deactivates and keeps the draft). */
    if (key == HAL_KEY_SHOULDER_L) {
        ui_compose_delete_tap();
        return true;
    }
    if (key == HAL_KEY_SHOULDER_R) {
        ui_compose_back_tap();
        return true;
    }
    bool consumed = ui_compose_key(key, held_ms, now_ms);
    if (consumed) {
        /* The field may have cycled its mode under the shell's feet (the
         * # key): the strip must reflect it and the model must persist it —
         * the same call the #43 strip makes after a consumed key. */
        ui_shell_typing_sync(ui_compose_field());
    }
    return consumed;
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
    lv_label_set_long_mode(g_name, LV_LABEL_LONG_DOT);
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
        lv_obj_clear_flag(s->bubble, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s->bubble, LV_OBJ_FLAG_HIDDEN);

        /* sender (optional, incoming only) */
        s->from = lv_label_create(s->bubble);
        lv_label_set_long_mode(s->from, LV_LABEL_LONG_DOT);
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
    }

    g_empty = lv_label_create(g_flow);
    lv_label_set_text(g_empty, "No messages");
    lv_obj_set_style_text_font(g_empty, ui_font_body_m(), 0);
    lv_obj_set_style_text_color(g_empty, C_TEXT_DIM, 0);
    lv_obj_set_width(g_empty, UI_PANEL_W);
    lv_obj_align(g_empty, LV_ALIGN_TOP_MID, 0, 2 * UI_BUBBLE_PAD);
    lv_obj_add_flag(g_empty, LV_OBJ_FLAG_HIDDEN);

    /* The pending-bar timer is created once and paused until an outgoing
     * PENDING bubble is shown (see build_chain). */
    g_pend_timer = lv_timer_create(pend_tick, 250, NULL);
    lv_timer_pause(g_pend_timer);

    /* The compose row (#25): field + STT + send, and the mic row under it. */
    ui_compose_build(g_root, UI_PANEL_W);
    ui_compose_set_on_change(on_compose_change);
    ui_compose_set_on_sent(on_compose_sent);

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
    ui_compose_clear();
}

static void chatview_on_show(void)
{
    /* The strip takes over for this page: the DELETE/BACK caps and the
     * centre send/voice-note control. The focus is the field's face, so the
     * shell is told which field the strip tracks — the standard
     * typing-sync call. */
    ui_shell_typing_sync(ui_compose_field());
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
