/*
 * ui_compose.c — the compose row of the conversation screen (see ui_compose.h).
 *
 * Shape (Eli's sketch, 28/11): the compose bar at the bottom — the shared T9
 * field with Whisper STT on its right — and, below the row, the softkey
 * strip: DELETE / centre / BACK (#45). The centre cap IS the send/voice-note
 * control (its look and hit area are the default three-cap path, exactly
 * like the menu's): while the field is empty it is the voice note (hold to
 * record, swipe-up to lock, tap to stop); once text is typed it is Send.
 * Below the row sits the softkey strip: DELETE / centre / BACK (#45).
 *
 * Three input paths feed one editor, exactly as issue #25 requires: the
 * hardware keys (ui_compose_key_down / ui_compose_key, called by the shell's
 * raw-key hooks), and the touch panel through this row's own buttons. The
 * gestures themselves are ui_capture.c's state machine, so the keys and the
 * finger cannot drift apart.
 *
 * The row owns no section of the thread; the page anchors it and re-lays out
 * the scroll area when its height changes (ui_compose_set_on_change).
 */

#include <stdio.h>
#include <string.h>

#include "lvgl.h"

#include "model/chat_model.h"
#include "model/compose.h"
#include "ui_capture.h"
#include "ui_compose.h"
#include "ui_field.h"
#include "ui_icons.h"
#include "ui_input.h"   /* UI_LONG_PRESS_MS: the "held" threshold */
#include "ui_quick.h"
#include "ui_sidebar.h"
#include "ui_text.h"
#include "ui_theme.h"
#include "model/settings.h"
#include "ui_shell.h"   /* ui_shell_go_back: the page-leave seam */
#include "ui_typing.h"

#define C_GROUND      ui_color(UI_ROLE_GROUND)
#define C_SURFACE     ui_color(UI_ROLE_SURFACE)
#define C_BORDER      ui_color(UI_ROLE_BORDER)
#define C_TEXT        ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)
#define C_ACCENT      ui_color(UI_ROLE_ACCENT)
#define C_HIGHLIGHT   ui_color(UI_ROLE_HIGHLIGHT)
#define C_ON_HL       ui_color(UI_ROLE_ON_HIGHLIGHT)

/* Metrics. The bar is the field plus the Whisper STT tile against the right
 * edge. The DELETE / centre / BACK caps live in the softkey strip below —
 * the strip's centre cap IS the send/voice-note control (#45), grown over
 * time to match the menu's three-cap path.
 *
 * Measured layout (320 px panel, 8 px insets, 4 px gaps):
 *   field line: [field 252] [STT 44]                      = 304
 * The field keeps its full width (no chip), so the T9 ribbon keeps ~52 px
 * pills. The strip's centre cap is the voice note (empty field) / Send
 * (text) control. */
#define CMP_INSET_X   8
#define CMP_BTN       44
#define CMP_BTN_GAP   4
#define CMP_LOCK_LIFT 24   /* a swipe this far up locks the touch capture */
#define CMP_LOCK_BOUNCE_PX 6   /* the lock's "lift a little" (#42)       */
#define CMP_LOCK_LIFT_MS   90  /* ...and how long the lift takes          */
#define CMP_LOCK_SETTLE_MS 140 /* ...and the settle back                  */

static lv_obj_t *g_root;
static lv_obj_t *g_stt_btn, *g_stt_lbl;

static ui_field_t  g_field;
static ui_capture_t g_mic_cap, g_stt_cap;
static chat_uid_t g_chat = DP_CHAT_UID_NONE;   /* F5a: the open chat's stable uid */

/* Leg 3: the pending reply attachment. The chat view sets it when the
 * reader starts a reply (RIGHT in NAV / the OPTIONS row); a send carries it
 * into the record and clears it; BACK cancels it. Held here (not in the
 * view) because the SEND lives in this file — the row owns the send. */
static char g_reply_id[24];        /* the answered message's id ("" = none) */
static char g_reply_preview[40];   /* a snippet of the answered message    */
static int  g_field_w;
static int  g_anchor_y = 0;
static int  g_last_h = 0;
static bool g_mic_ok;    /* the OK press in flight is the voice note */
static int  g_mic_press_y;
/* The strip's centre cap (the send/voice-note control, #45): the shell
 * owns the element; this module owns the label and the gestures. */
static lv_obj_t *g_cap;
static lv_obj_t *g_cap_lbl;
static bool g_cap_wired;

static bool g_painting = false;   /* paint() is re-entered via the field's change hook */
static void (*g_on_change)(void);   /* height moved: re-lay out the page */
static void (*g_on_sent)(void);     /* a message was added to the thread */
static void (*g_on_focus)(void);    /* focus moved: the page redraws (Pass 1) */
static const char *(*g_stt_src)(void);

/* ------------------------------------------------------------------ */
/* State helpers                                                       */
/* ------------------------------------------------------------------ */

static bool field_empty(void)
{
    return g_field.text[0] == '\0' && g_field.word[0] == '\0';
}

/* True while the conversation page is visible and owns the strip's centre
 * cap (not hidden behind another screen or a modal overlay). The cap lives
 * on the shared softkey bar, so every handler and paint path touching it
 * must check this first. */
static bool compose_active(void)
{
    return g_root && lv_obj_is_visible(g_root) &&
           !ui_sidebar_is_open() && !ui_quick_is_open();
}

/* The centre cap is the voice note while the field is empty (and while a
 * note is live), Send otherwise — the touch twin of the green key, and the
 * mic has nothing to record over typed text. A live note always stays the
 * capture control (#41 B4: hiding the stop control of a running recording
 * would trap it). */
static bool voice_mode(void)
{
    return field_empty() || ui_capture_running(&g_mic_cap);
}

/* Eli (10/12 web retest, BUG-B): the voice and STT controls belong to
 * TYPE. In NAV the page owns every key and tap, and a capture started
 * from NAV would record over a reader who is browsing — the OK-key
 * fall-through removal (#1) covered the release funnel, but key_down and
 * the touch targets still reached the capture controls from NAV.
 * Field focus IS the mode proxy the page itself uses; the one exception
 * is a capture already in flight, which must stay liftable and stoppable
 * no matter what focus did — the same rule g_mic_ok's comment states for
 * the OK key's release. */
static bool capture_allowed(void)
{
    return ui_field_focused(&g_field) ||
           ui_capture_running(&g_mic_cap) ||
           ui_capture_running(&g_stt_cap);
}

int ui_compose_root_y(void)
{
    if (!g_root) {
        return 0;
    }
    /* lv_obj_set_pos() writes the row's requested position; the computed
     * coords lv_obj_get_y() reads are only recomputed on a layout pass.
     * On the device the frame loop commits every anchor before the next
     * draw, but a direct reader (the re-anchor test) must not depend on one
     * happening to have run — commit here so the seam always reports where
     * the box actually is. Test-only path: no production caller. */
    lv_obj_update_layout(g_root);
    return (int)lv_obj_get_y(g_root);
}

int ui_compose_height(void)
{
    if (!g_root) {
        return 0;
    }
    return ui_field_height(&g_field);
}

ui_field_t *ui_compose_field(void)
{
    return &g_field;
}

/* Chat-nav batch #3: the page asks whether the field is empty before it
 * hands UP to the conversation's NAV transition. */
bool ui_compose_field_empty(void)
{
    return field_empty();
}

/* NAV-1/NAV-2 (spec §3): the compose field's focus is the truth behind the
 * conversation page's two key zones — the page reads this one accessor
 * instead of reaching into the field or duplicating the check. */
bool ui_compose_field_focused(void)
{
    return ui_field_focused(&g_field);
}

bool ui_compose_test_capture_running(void)
{
    return ui_capture_running(&g_mic_cap) || ui_capture_running(&g_stt_cap);
}

lv_obj_t *ui_compose_test_stt_btn(void)
{
    return g_stt_btn;
}

static void paint(void);

void ui_compose_set_on_change(void (*fn)(void)) { g_on_change = fn; }
void ui_compose_set_on_sent(void (*fn)(void))   { g_on_sent = fn; }
void ui_compose_set_on_focus(void (*fn)(void))  { g_on_focus = fn; }
void ui_compose_set_stt_source(const char *(*fn)(void)) { g_stt_src = fn; }

/* The ONE focus-change path (Pass 1: navigation vs. typing). Focus, refresh,
 * strip sync, the page's callback, repaint — in that order, so the caps and
 * the selection border can never disagree with the field. */
void ui_compose_set_focus(bool on)
{
    if (!g_root) {
        return;
    }
    ui_field_set_focus(&g_field, on);
    ui_field_refresh(&g_field);
    ui_shell_typing_sync(&g_field);
    if (g_on_focus) {
        g_on_focus();
    }
    paint();
}

/* ------------------------------------------------------------------ */
/* Painting                                                            */
/* ------------------------------------------------------------------ */

/* One square icon button: surface tile, 2 px role border, accent glyph. */
static lv_obj_t *mk_button(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *b = lv_obj_create(parent);
    lv_obj_remove_style_all(b);
    lv_obj_set_size(b, w, h);
    lv_obj_set_pos(b, x, y);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(b, 0, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(b, C_SURFACE, 0);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_style_border_color(b, C_BORDER, 0);
    return b;
}

static lv_obj_t *mk_icon(lv_obj_t *parent, const char *glyph)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(l, 0, 0);
    lv_label_set_text(l, glyph);
    lv_obj_center(l);
    return l;
}

/* The centre cap's word: the gesture it is currently in. Short, the cap's
 * width cannot hold the mic button's long forms. */
static const char *voice_word(void)
{
    if (ui_capture_locked(&g_mic_cap)) {
        return "Lock";
    }
    if (ui_capture_running(&g_mic_cap)) {
        return "REC";
    }
    return "VOICE";
}

/* Label text is set only when it actually changes: lv_label_set_text
 * reallocates the text buffer every call, so a steady-tick paint() that
 * re-sets an unchanged label is a steady-state app alloc (leg 35). */
static void set_label_if_changed(lv_obj_t * lbl, const char * text)
{
    if (!lbl || !text) {
        return;
    }
    const char * cur = lv_label_get_text(lbl);
    if (cur && strcmp(cur, text) == 0) {
        return;
    }
    lv_label_set_text_static(lbl, text);
}

static void paint(void);

/* The field grew or shrank (a ribbon appeared/collapsed, a box grew or
 * shrank): re-run the same paint() the normal path does. The change hook
 * fires from ui_field_refresh inside paint() as well, which is why paint()
 * carries a re-entrancy guard and this hook simply falls through then. */
static void on_field_change(ui_field_t *f, void *user)
{
    (void)f;
    (void)user;
    if (g_painting) {
        return;
    }
    paint();
}

/* The field follows the editor state; the centre cap follows the capture
 * states. */
static void paint(void)
{
    if (!g_root) {
        return;
    }
    g_painting = true;

    ui_field_refresh(&g_field);

    /* The centre cap (the strip's middle cap) is the SELECT button in BOTH
     * modes — Eli 10/12, label-only: SELECT is its resting word whether the
     * field is empty or full, and pressing it never sends (sending is the
     * CALL button's job, universal and intentional). A live note still wears
     * the capture's own words (REC / Lock): that is the capture gesture's
     * feedback, not the button's identity. Behaviour is untouched. Its look
     * is the standard three-cap path — ground face, border, text; the live
     * note wears the accent highlight like the old mic button did. */
    if (g_cap && g_cap_lbl && compose_active()) {
        bool live = ui_capture_running(&g_mic_cap);
        bool locked = ui_capture_locked(&g_mic_cap);
        set_label_if_changed(g_cap_lbl,
                             (live || locked) ? voice_word() : "SELECT");
        if (live) {
            lv_obj_set_style_bg_color(g_cap, C_HIGHLIGHT, 0);
            lv_obj_set_style_border_color(g_cap, C_HIGHLIGHT, 0);
            lv_obj_set_style_text_color(g_cap_lbl, C_ON_HL, 0);
        } else {
            lv_obj_set_style_bg_color(g_cap, C_GROUND, 0);
            lv_obj_set_style_border_color(g_cap, C_BORDER, 0);
            lv_obj_set_style_text_color(g_cap_lbl, C_TEXT, 0);
        }
    }

    /* The STT tile: highlighted while dictating; its glyph is dim when no
     * transcription source exists (the gesture is still there — the data
     * path is not, and the panel should say so). */
    bool stt_live = ui_capture_running(&g_stt_cap);
    lv_obj_set_style_bg_color(g_stt_btn, stt_live ? C_HIGHLIGHT : C_SURFACE, 0);
    lv_obj_set_style_border_color(g_stt_btn,
                                  ui_capture_locked(&g_stt_cap)
                                      ? C_ACCENT : C_BORDER, 0);
    lv_obj_set_style_text_color(g_stt_lbl,
                                stt_live ? C_ON_HL
                                         : (g_stt_src ? C_ACCENT : C_TEXT_DIM), 0);

    lv_obj_set_height(g_root, ui_compose_height());

    int h = ui_compose_height();
    if (h != g_last_h) {
        g_last_h = h;
        if (g_on_change) {
            g_on_change();   /* the thread trades rows for the ribbon/mic */
        }
    }
    g_painting = false;
}

/* ------------------------------------------------------------------ */
/* Actions                                                             */
/* ------------------------------------------------------------------ */

static void sync_row(void)
{
    paint();
    if (g_on_sent) {
        g_on_sent();
    }
}

static void deliver_mic(uint32_t now_ms)
{
    if (g_chat == DP_CHAT_UID_NONE) {
        return;
    }
    if (compose_send_voice(g_chat, ui_capture_secs(&g_mic_cap, now_ms), NULL, 0) == 0) {
        sync_row();
    } else {
        paint();
    }
}

static void deliver_stt(void)
{
    const char *t = g_stt_src ? g_stt_src() : NULL;
    if (!t || !t[0]) {
        paint();   /* nothing to insert: the gesture ended, nothing invented */
        return;
    }
    ui_field_insert(&g_field, t);
    paint();
}

bool ui_compose_send(unsigned now_ms)
{
    if (g_chat == DP_CHAT_UID_NONE) {
        return false;
    }
    char buf[UI_FIELD_TEXT_MAX + 1];
    ui_field_take_text(&g_field, buf, sizeof buf);
    if (!buf[0]) {
        return false;
    }
    char id[UI_MSG_ID_LEN] = "";
    int rc;
    if (g_reply_id[0]) {
        /* Leg 3: a pending reply rides the record into the store. */
        rc = compose_send_reply(g_chat, buf, g_reply_id, g_reply_preview,
                                id, sizeof id);
        g_reply_id[0] = '\0';
        g_reply_preview[0] = '\0';
    } else {
        rc = compose_send(g_chat, buf, id, sizeof id);
    }
    if (rc < 0 && !id[0]) {
        return false;   /* emit_mine refused: keep the draft */
    }
    ui_field_clear(&g_field);
    (void)now_ms;
    sync_row();
    return true;
}

/* Leg 3: the reply attachment (the chat view owns the banner and the
 * keys; this file owns the send that spends it). */
void ui_compose_set_reply(const char *msg_id, const char *preview)
{
    snprintf(g_reply_id, sizeof g_reply_id, "%s", msg_id ? msg_id : "");
    snprintf(g_reply_preview, sizeof g_reply_preview, "%s",
             preview ? preview : "");
}

void ui_compose_clear_reply(void)
{
    g_reply_id[0] = '\0';
    g_reply_preview[0] = '\0';
}

bool ui_compose_replying(void)
{
    return g_reply_id[0] != '\0';
}

const char *ui_compose_reply_preview(void)
{
    return g_reply_preview;
}

/* ------------------------------------------------------------------ */
/* Touch: the same gestures, with a finger                             */
/* ------------------------------------------------------------------ */

static int pointer_y(void)
{
    lv_indev_t *indev = lv_indev_active();
    if (!indev) {
        return 0;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    return p.y;
}

static void on_cap_pressed(lv_event_t *e)
{
    (void)e;
    if (!compose_active()) {
        return;
    }
    uint32_t now = lv_tick_get();
    g_mic_press_y = pointer_y();
    if (!voice_mode()) {
        return;   /* Send is a tap; nothing starts on press */
    }
    if (!capture_allowed()) {
        return;   /* NAV: no voice note over a browsing reader (BUG-B) */
    }
    /* A press while LOCKED stops the note: that press IS the delivery
     * (#41 B4 — ignoring the return here threw every locked note away). */
    if (ui_capture_down(&g_mic_cap, now)) {
        deliver_mic(now);
    } else {
        paint();
    }
}

/* "Lift a little and settle back" (#42 item 3): locking has to be VISIBLE.
 * Two legs on the button's own y - up CMP_LOCK_BOUNCE_PX, then back down to
 * where the layout put it - played by one anim (duration + playback). paint()
 * owns the settled position, so the anim never fights the layout: it ends
 * exactly where it started. */
static void lock_bounce(lv_obj_t *btn)
{
    if (!btn) {
        return;
    }
    int y = lv_obj_get_y(btn);
    lv_anim_delete(btn, (lv_anim_exec_xcb_t)lv_obj_set_y);
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, btn);
    lv_anim_set_values(&a, y, y - CMP_LOCK_BOUNCE_PX);
    lv_anim_set_duration(&a, CMP_LOCK_LIFT_MS);
    lv_anim_set_playback_duration(&a, CMP_LOCK_SETTLE_MS);
    lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_y);
    lv_anim_start(&a);
}

/* Swipe up while holding: the button locks (Android's gesture, Eli's table).
 * LVGL only delivers PRESSING while the finger moves, which is exactly when
 * this can fire. */
static void pressing_lock(ui_capture_t *cap, lv_obj_t *btn)
{
    if (ui_capture_locked(cap)) {
        return;
    }
    if (pointer_y() < g_mic_press_y - CMP_LOCK_LIFT) {
        ui_capture_lock(cap);
        paint();
        lock_bounce(btn);
    }
}

static void on_cap_pressing(lv_event_t *e)
{
    (void)e;
    if (!compose_active() || !voice_mode() || !capture_allowed()) {
        return;   /* the lock gesture belongs to the voice note (TYPE only) */
    }
    pressing_lock(&g_mic_cap, g_cap);
}

/* The press was taken away while the finger is still down (LVGL re-searched
 * the object under it). That is NOT a release, and treating it as one is how
 * a slide produced a 0-second note: the capture ended at the moment the
 * finger left the tile (#42 item 3). PRESS_LOCK keeps the tile's press for
 * the whole drag, so this is a safety net; when it does fire the slide is a
 * lock attempt, never a stop. */
static void on_cap_press_lost(lv_event_t *e)
{
    (void)e;
    if (!compose_active() || !ui_capture_running(&g_mic_cap)) {
        return;
    }
    ui_capture_lock(&g_mic_cap);
    paint();
    lock_bounce(g_cap);
}

static void on_cap_released(lv_event_t *e)
{
    if (!compose_active()) {
        return;
    }
    uint32_t now = lv_tick_get();
    if (!voice_mode()) {
        /* Send: the strip's middle cap — the drag guard applies here, a
         * release is not a send while the finger moved. */
        if (ui_input_drag_moved() || lv_indev_get_press_moved(lv_event_get_indev(e))) {
            return;   /* a drag across the cap is not a tap */
        }
        ui_compose_send(now);
        return;
    }
    /* Voice note: lifting the finger stops the note (the swipe-up lock
     * leaves the capture running, swallow_up handles the release). */
    if (ui_capture_lift(&g_mic_cap, now)) {
        deliver_mic(now);
    } else {
        paint();
    }
}

static void on_stt_pressed(lv_event_t *e)
{
    (void)e;
    if (!capture_allowed()) {
        return;   /* NAV: no dictation over a browsing reader (BUG-B) */
    }
    uint32_t now = lv_tick_get();
    g_mic_press_y = pointer_y();
    if (ui_capture_down(&g_stt_cap, now)) {
        deliver_stt();   /* a locked dictation stops on this press (#41 B4) */
    } else {
        paint();
    }
}

static void on_stt_pressing(lv_event_t *e)
{
    (void)e;
    if (!capture_allowed()) {
        return;   /* NAV: no dictation lock over a browsing reader */
    }
    pressing_lock(&g_stt_cap, g_stt_btn);
}

static void on_stt_press_lost(lv_event_t *e)
{
    (void)e;
    if (!ui_capture_running(&g_stt_cap)) {
        return;
    }
    ui_capture_lock(&g_stt_cap);
    paint();
    lock_bounce(g_stt_btn);
}

static void on_stt_released(lv_event_t *e)
{
    (void)e;
    uint32_t now = lv_tick_get();
    if (ui_capture_lift(&g_stt_cap, now)) {
        deliver_stt();
    } else {
        paint();
    }
}

/* Delete: the strip's DELETE cap (the same funnel the backspace shoulder —
 * SHOULDER-L — takes). It drives the field's own deletion path
 * (ui_field_key's BACK branch) — no new deletion mechanism. On an empty
 * field the field declines the key, which is a harmless no-op: Delete never
 * leaves the page. */
void ui_compose_delete_tap(void)
{
    if (!g_root) {
        return;
    }
    ui_field_key(&g_field, HAL_KEY_BACK, 0, lv_tick_get());
    paint();
}

/* Back: the strip's BACK cap (the same funnel the right shoulder takes).
 * The two-tap rule (Eli, 2026-12-02): the FIRST tap leaves typing/selection —
 * it deactivates the field (the ribbon and caret hide) and keeps the draft;
 * the SECOND tap leaves the page (ui_shell_go_back, the same funnel the
 * right shoulder / BACK key takes). The rule is the PAGE's, not the shoulder's. */
void ui_compose_back_tap(void)
{
    if (!g_root) {
        return;
    }
    if (ui_field_focused(&g_field)) {
        /* TYPE -> NAV: the one focus path keeps the draft, syncs the strip
         * (DELETE -> OPTIONS) and lets the page redraw its selection. */
        ui_compose_set_focus(false);
    } else {
        ui_shell_go_back();
    }
}

/* ------------------------------------------------------------------ */
/* Keys                                                                */
/* ------------------------------------------------------------------ */

/* A key that types: digits and the field's modifiers (* and #). The
 * deactivated-field rule below uses it. */
static bool key_types(hal_key_t key)
{
    if (key >= HAL_KEY_DIGIT_0 && key <= HAL_KEY_DIGIT_9) {
        return true;
    }
    return key == HAL_KEY_STAR || key == HAL_KEY_HASH;
}

bool ui_compose_key_down(hal_key_t key, uint32_t now_ms)
{
    if (!g_root) {
        return false;
    }
    if (key == HAL_KEY_OK && !ui_field_picker_open(&g_field) &&
        (field_empty() || ui_capture_running(&g_mic_cap))) {
        if (!capture_allowed()) {
            return false;   /* NAV: the page owns OK (BUG-B) */
        }
        /* Empty field: OK IS the voice note (hold → record). With text in the
         * field OK belongs to the editor (commit the candidate) — except while
         * a note is live: a dictation can land text in the field mid-note, and
         * the stop control must not disappear behind it (#41 B4). An open
         * punctuation picker owns OK before both paths: it is a modal choice,
         * so the highlighted mark commits (audit 2026-11-30 #9). */
        g_mic_ok = true;
        /* LOCKED + press = stop and deliver. The release that follows is
         * swallowed by g_mic_ok, exactly like the record press's. */
        if (ui_capture_down(&g_mic_cap, now_ms)) {
            deliver_mic(now_ms);
        } else {
            paint();
        }
        return true;
    }
    if (key == HAL_KEY_STAR) {
        if (!capture_allowed()) {
            return false;   /* NAV: no dictation over a browsing reader */
        }
        /* Whisper STT: #46 (Eli, 13:11) moved this from the right shoulder
         * onto `*` (hash was already T9; the shoulder is BACK again). */
        if (ui_capture_down(&g_stt_cap, now_ms)) {
            deliver_stt();   /* a locked dictation stops on this press (#41 B4) */
        } else {
            paint();
        }
        return true;
    }
    return false;
}

bool ui_compose_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    if (!g_root) {
        return false;
    }

    /* A voice-note press that ui_compose_key_down() started owns its release
     * regardless of field focus (e.g. after Back #1 deactivated the field).
     * Rejecting the release here would leave g_mic_cap stuck in RECORDING,
     * so the next press would lock it instead of starting a new note. */
    if (key == HAL_KEY_OK && g_mic_ok) {
        g_mic_ok = false;
        if (ui_capture_up(&g_mic_cap, now_ms)) {
            deliver_mic(now_ms);
        } else {
            paint();
        }
        return true;
    }

    /* The Back button's deactivation (#44) is a real state, not a cosmetic
     * one: a typing key is the keypad's way back in — it re-focuses the
     * field and falls through. Anything else hands back to the shell, so
     * BACK leaves the page and quick-actions stay the shell's. */
    if (!ui_field_focused(&g_field)) {
        if (!key_types(key)) {
            return false;
        }
        /* NAV -> TYPE: the typing key is the keypad's way back in — the one
         * focus path re-focuses, syncs the strip and lets the page redraw,
         * then the key itself falls through to the field below. */
        ui_compose_set_focus(true);
    }

    if (key == HAL_KEY_STAR) {
        if (ui_capture_up(&g_stt_cap, now_ms)) {
            deliver_stt();
        } else {
            paint();
        }
        return true;
    }

    if (key == HAL_KEY_CALL) {
        ui_compose_send(now_ms);
        return true;   /* the green key is send — even with nothing to send */
    }

    if (key == HAL_KEY_SHOULDER_L) {
        /* Backspace, accelerated while held (the shell repeats it). On an
         * empty box there is nothing else the shoulder means here — unless
         * the punctuation picker is open, where it dismisses the picker. */
        if (!field_empty() || ui_field_picker_open(&g_field)) {
            ui_field_key(&g_field, HAL_KEY_BACK, 0, now_ms);
            paint();
        }
        return true;
    }

    if (ui_field_key(&g_field, key, held_ms, now_ms)) {
        paint();
        return true;
    }
    return false;   /* BACK on an empty box: the page leaves */
}

bool ui_compose_repeatable(hal_key_t key)
{
    /* #55: the backspace shoulder, and the caret arrows — held they accelerate
     * through the committed text (the shell's §14.8 repeat). */
    if (key == HAL_KEY_SHOULDER_L) {
        return g_root && (!field_empty() || ui_field_picker_open(&g_field));
    }
    return key == HAL_KEY_LEFT || key == HAL_KEY_RIGHT ||
           key == HAL_KEY_UP   || key == HAL_KEY_DOWN;
}

void ui_compose_tick(uint32_t now_ms)
{
    if (ui_capture_tick(&g_mic_cap, now_ms)) {
        deliver_mic(now_ms);
        return;
    }
    if (ui_capture_tick(&g_stt_cap, now_ms)) {
        deliver_stt();
    }
}

/* The deferred stop needs polling; LVGL's timer runs in lv_timer_handler,
 * i.e. on the UI thread, once per iteration budget. */
static void cmp_timer_cb(lv_timer_t *t)
{
    (void)t;
    /* #14: a timer that outlives its page must not tick — the page cleared
     * its captures in ui_compose_clear(), and a visibility check keeps the
     * caller honest if a draft or capture is ever restored later. */
    if (!g_root || !lv_obj_is_visible(g_root)) {
        return;
    }
    ui_compose_tick(lv_tick_get());
}

/* ------------------------------------------------------------------ */
/* Page lifecycle                                                      */
/* ------------------------------------------------------------------ */

void ui_compose_set_chat(chat_uid_t uid)
{
    if (!g_root) {
        return;
    }
    /* F5a: the uid IS the stable chat identity — the list re-sorts under
     * the user's eyes and the draft and the capture are kept for the SAME
     * chat no matter where it lands. (The old code compared stable ids
     * because an index was not stable; a uid never is.) */
    if (uid == g_chat) {
        return;   /* same chat: keep everything */
    }
    g_chat = uid;
    ui_field_clear(&g_field);
    /* Pass 1 / Leg 1: a DIFFERENT chat opens in NAV — the field is not
     * focused (the page selects the newest message); the reader's first
     * typing key or a tap on the box is the way into TYPE. The draft of
     * the old chat is gone; the capture states reset with it. So does a
     * reply attachment (Leg 3): it belongs to the old chat's thread. */
    g_reply_id[0] = '\0';
    g_reply_preview[0] = '\0';
    ui_field_set_focus(&g_field, false);
    ui_capture_reset(&g_mic_cap);
    ui_capture_reset(&g_stt_cap);
    g_mic_ok = false;
    paint();
}

void ui_compose_clear(void)
{
    if (!g_root) {
        return;
    }
    ui_field_clear(&g_field);
    ui_field_set_focus(&g_field, true);
    ui_capture_reset(&g_mic_cap);
    ui_capture_reset(&g_stt_cap);
    g_mic_ok = false;
    paint();
}

void ui_compose_anchor(int page_h)
{
    if (!g_root) {
        return;
    }
    g_anchor_y = page_h - ui_compose_height();
    if (g_anchor_y < 0) {
        g_anchor_y = 0;
    }
    lv_obj_set_pos(g_root, 0, g_anchor_y);
}

void ui_compose_build(lv_obj_t *parent, int w)
{
    if (!parent || g_root) {
        return;
    }

    g_root = lv_obj_create(parent);
    lv_obj_remove_style_all(g_root);
    lv_obj_set_size(g_root, w, CMP_BTN);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);

    /* The shared editor: the phone's ONE engine and base dictionary. */
    ui_field_init(&g_field, ui_typing_engine(), ui_typing_dict());
    ui_field_set_placeholder(&g_field, "Type a message");
    ui_field_set_picker_enabled(&g_field, true);   /* #48 picker in the bar */

    /* The field keeps its full width (no chip); the STT tile stays against
     * the bar's edge. The mode readout is the status bar's, not a third
     * control in the row. */
    int field_w = w - 2 * CMP_INSET_X - CMP_BTN - CMP_BTN_GAP;
    if (field_w < 60) {
        field_w = 60;
    }
    g_field_w = field_w;
    ui_field_build(&g_field, g_root, CMP_INSET_X, 0, field_w);
    /* The ribbon collapsing/appearing on a pill tap (or a commit/cancel) must
     * re-anchor this row — tell paint(), which fires the re-anchor. */
    ui_field_set_change_cb(&g_field, on_field_change, NULL);

    /* Whisper STT: the right shoulder's touch twin, against the bar's edge. */
    int bx = CMP_INSET_X + field_w + CMP_BTN_GAP;
    g_stt_btn = mk_button(g_root, bx, 0, CMP_BTN, CMP_BTN);
    g_stt_lbl = mk_icon(g_stt_btn, I_MIC_LINES);
    lv_obj_add_event_cb(g_stt_btn, on_stt_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(g_stt_btn, on_stt_pressing, LV_EVENT_PRESSING, NULL);
    /* #42: the tile owns the press for the whole drag. Without PRESS_LOCK
     * LVGL re-searches the object under the finger on every move, so a slide
     * up hands the press to whatever is behind the tile: the tile stops
     * seeing PRESSING (the lock can never fire) and its PRESS_LOST ended the
     * capture there. */
    lv_obj_add_flag(g_stt_btn, LV_OBJ_FLAG_PRESS_LOCK);
    lv_obj_add_event_cb(g_stt_btn, on_stt_released, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(g_stt_btn, on_stt_press_lost, LV_EVENT_PRESS_LOST, NULL);

    /* The centre cap of the softkey strip IS the send/voice-note control
     * (#45) — the standard three-cap path's middle cap. The shell owns the
     * element; this module owns the label and the gestures. #42's PRESS_LOCK
     * keeps the cap's press for the whole drag, or a slide hands the press to
     * whatever is behind the strip (the bounce can never fire, and a
     * PRESS_LOST ends the capture at the slide's edge). */
    g_cap = ui_shell_centre_cap();
    g_cap_lbl = ui_shell_centre_cap_label();
    if (g_cap && !g_cap_wired) {
        lv_obj_add_event_cb(g_cap, on_cap_pressed, LV_EVENT_PRESSED, NULL);
        lv_obj_add_event_cb(g_cap, on_cap_pressing, LV_EVENT_PRESSING, NULL);
        lv_obj_add_flag(g_cap, LV_OBJ_FLAG_PRESS_LOCK);
        lv_obj_add_event_cb(g_cap, on_cap_released, LV_EVENT_RELEASED, NULL);
        lv_obj_add_event_cb(g_cap, on_cap_press_lost, LV_EVENT_PRESS_LOST, NULL);
        g_cap_wired = true;
    }

    ui_capture_reset(&g_mic_cap);
    ui_capture_reset(&g_stt_cap);

    ui_compose_restyle();
    g_last_h = ui_compose_height();
    paint();

    /* One timer for the deferred stop (0.1 s granularity on a 0.35 s
     * window). LVGL frees it with the screen. */
    lv_timer_create(cmp_timer_cb, 100, NULL);
}

void ui_compose_restyle(void)
{
    if (!g_root) {
        return;
    }
    ui_field_restyle(&g_field);

    lv_obj_set_style_text_font(g_stt_lbl, ui_font_icon(), 0);

    paint();
}

void ui_compose_relayout(void)
{
    if (!g_root) {
        return;
    }
    ui_field_relayout(&g_field);
    paint();
}
