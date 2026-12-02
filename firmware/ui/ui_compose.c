/*
 * ui_compose.c — the compose row of the conversation screen (see ui_compose.h).
 *
 * Shape (Eli's sketch, 28/11): the compose bar at the bottom — the shared T9
 * field with Whisper STT and send on its right — and, while the field is
 * empty, the voice-note button centred under it. The mic disappears as soon
 * as there is text (a voice-note mode only makes sense in an empty field),
 * and the T9 ribbon takes its place.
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
#include "ui_text.h"
#include "ui_theme.h"
#include "model/settings.h"
#include "ui_shell.h"   /* ui_shell_go_back: the page-leave seam */
#include "ui_typing.h"

#define C_SURFACE     ui_color(UI_ROLE_SURFACE)
#define C_BORDER      ui_color(UI_ROLE_BORDER)
#define C_TEXT        ui_color(UI_ROLE_TEXT)
#define C_TEXT_DIM    ui_color(UI_ROLE_TEXT_DIM)
#define C_ACCENT      ui_color(UI_ROLE_ACCENT)
#define C_HIGHLIGHT   ui_color(UI_ROLE_HIGHLIGHT)
#define C_ON_HL       ui_color(UI_ROLE_ON_HIGHLIGHT)

/* Metrics. The bar is the field plus the Whisper STT tile against the right
 * edge, with a small mode chip between the field and the STT tile; under
 * the bar sits one short row that is the mic (empty field) or the send
 * tile (text in the field), with the Delete button at the left-hand end and
 * the Back button at the right-hand end. The Send state shrinks to 104 px
 * (a third of the 320-px row, for a five-letter word); the Voice-note state is
 * unchanged (176 x 34, the hold gesture's hit area) and keeps the same y.
 *
 * Measured layout (320 px panel, 8 px insets, 4 px gaps):
 *   field line: [field 196] [chip 56] [STT 44]             = 304
 *   bottom row: [Delete 40] [Send/mic] [Back 40]           = 304
 *     Delete:  x=8..48 · Back: x=272..312 · Send: 108..212 · Mic: 72..248
 * The field never dips below 196 px, so the T9 ribbon keeps ~49 px pills. */
#define CMP_INSET_X   8
#define CMP_BTN       44
#define CMP_BTN_GAP   4
#define CMP_MIC_H     34
#define CMP_MIC_W     176
#define CMP_SEND_W    104
#define CMP_MIC_GAP   6
#define CMP_DEL_W     40
#define CMP_BACK_W    40
#define CMP_CHIP_W    56
#define CMP_LOCK_LIFT 24   /* a swipe this far up locks the touch capture */
#define CMP_LOCK_BOUNCE_PX 6   /* the lock's "lift a little" (#42)       */
#define CMP_LOCK_LIFT_MS   90  /* ...and how long the lift takes          */
#define CMP_LOCK_SETTLE_MS 140 /* ...and the settle back                  */

static lv_obj_t *g_root;
static lv_obj_t *g_stt_btn, *g_stt_lbl;
static lv_obj_t *g_send_btn, *g_send_lbl, *g_send_word;
static lv_obj_t *g_mic_btn, *g_mic_icon, *g_mic_lbl;
static lv_obj_t *g_del_btn, *g_back_btn;
static lv_obj_t *g_del_lbl, *g_back_lbl;
static lv_obj_t *g_chip_lbl;
static char g_chip_buf[24];

static ui_field_t  g_field;
static ui_capture_t g_mic_cap, g_stt_cap;
static int  g_chat = -1;
static int  g_width;
static int  g_field_w;
static int  g_anchor_y = 0;
static int  g_last_h = 0;
static bool g_mic_ok;    /* the OK press in flight is the voice note */
static int  g_mic_press_y;

static bool g_painting = false;   /* paint() is re-entered via the field's change hook */
static void (*g_on_change)(void);   /* height moved: re-lay out the page */
static void (*g_on_sent)(void);     /* a message was added to the thread */
static const char *(*g_stt_src)(void);

/* ------------------------------------------------------------------ */
/* State helpers                                                       */
/* ------------------------------------------------------------------ */

static bool field_empty(void)
{
    return g_field.text[0] == '\0' && g_field.word[0] == '\0';
}

/* The mic row belongs to an EMPTY field (Eli: it disappears once text is
 * typed) — except while a capture it owns is still running: hiding the stop
 * control of a live recording would trap it. */
static bool mic_row_shown(void)
{
    return g_root && (field_empty() || ui_capture_running(&g_mic_cap));
}

/* The bottom row is one slot with two tenants: while the field is empty it
 * is the voice note; once there is text it is Send (the touch twin of the
 * green key, and the mic has nothing to record over typed text). */
static bool send_row_shown(void)
{
    return g_root && !mic_row_shown() && !field_empty();
}

static int row_y(void)
{
    return ui_field_height(&g_field) + CMP_MIC_GAP;
}

int ui_compose_root_y(void)
{
    if (!g_root) {
        return 0;
    }
    return (int)lv_obj_get_y(g_root);
}

int ui_compose_height(void)
{
    if (!g_root) {
        return 0;
    }
    return ui_field_height(&g_field) + CMP_MIC_GAP + CMP_MIC_H;
}

ui_field_t *ui_compose_field(void)
{
    return &g_field;
}

void ui_compose_set_on_change(void (*fn)(void)) { g_on_change = fn; }
void ui_compose_set_on_sent(void (*fn)(void))   { g_on_sent = fn; }
void ui_compose_set_stt_source(const char *(*fn)(void)) { g_stt_src = fn; }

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

/* The mic row's word: the gesture it is currently in. */
static const char *mic_word(void)
{
    if (ui_capture_locked(&g_mic_cap)) {
        return "Locked";
    }
    if (ui_capture_running(&g_mic_cap)) {
        return "Recording";
    }
    return "Voice note";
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
    lv_label_set_text(lbl, text);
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

/* Buttons and mic row follow the editor and the capture states. */

/* The mode indicator in the field line: "<lang>/<mode>" — the phone's own
 * state (language and mode persist across pages and reboots, #44). Hebrew
 * is abbreviated to "עב" (Eli, 2026-12-02); the mode suffix stays. */
static void update_chip(void)
{
    if (!g_chip_lbl) {
        return;
    }
    /* The field's live mode is the phone's mode: persist it (the setter
     * no-ops when unchanged). */
    ui_field_mode_t m = ui_field_mode(&g_field);
    if (m == UI_FIELD_MODE_ABC || m == UI_FIELD_MODE_T9 || m == UI_FIELD_MODE_123) {
        model_settings_set_keyboard_mode(m == UI_FIELD_MODE_ABC ? MODEL_KBM_ABC
                                         : m == UI_FIELD_MODE_123 ? MODEL_KBM_123
                                         : MODEL_KBM_T9);
    }
    const char *lang = (model_settings()->keyboard_lang == MODEL_KB_HEBREW)
                           ? "עב" : "En";
    snprintf(g_chip_buf, sizeof g_chip_buf, "%s/%s", lang,
             ui_field_mode_label(&g_field));
    set_label_if_changed(g_chip_lbl, g_chip_buf);
}

static void paint(void)
{
    if (!g_root) {
        return;
    }
    g_painting = true;

    ui_field_refresh(&g_field);
    update_chip();

    /* The chip's x tracks the field width (it sits between field and STT). */
    if (g_chip_lbl) {
        lv_obj_set_pos(g_chip_lbl, CMP_INSET_X + g_field_w + CMP_BTN_GAP, 0);
    }

    /* Delete and Back pin to the row's ends; y follows the field height. */
    if (g_del_btn) {
        lv_obj_set_pos(g_del_btn, CMP_INSET_X, row_y());
    }
    if (g_back_btn) {
        lv_obj_set_pos(g_back_btn, g_width - CMP_INSET_X - CMP_BACK_W, row_y());
    }

    /* The mic row exists only in an empty field (Eli's rule: the mic
     * disappears once text is typed) — and while a capture it owns runs. */
    if (mic_row_shown()) {
        lv_obj_remove_flag(g_mic_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(g_mic_btn, (g_width - CMP_MIC_W) / 2, row_y());
        bool live = ui_capture_running(&g_mic_cap);
        lv_obj_set_style_bg_color(g_mic_btn, live ? C_HIGHLIGHT : C_SURFACE, 0);
        lv_obj_set_style_border_color(g_mic_btn,
                                      ui_capture_locked(&g_mic_cap)
                                          ? C_ACCENT : C_BORDER, 0);
        set_label_if_changed(g_mic_lbl, mic_word());
        lv_obj_set_style_text_color(g_mic_lbl, live ? C_ON_HL : C_TEXT, 0);
        lv_obj_set_style_text_color(g_mic_icon, live ? C_ON_HL : C_ACCENT, 0);
    } else {
        lv_obj_add_flag(g_mic_btn, LV_OBJ_FLAG_HIDDEN);
    }

    /* The bottom row's other tenant: Send, once there is something to send.
     * Send is shrunk to a third of the row (104 px) for a five-letter word;
     * the mic keeps 176 px (its hit area is the hold gesture's). The y and
     * the height are identical across states — the bounce animation and the
     * press-hold depend on them. */
    if (send_row_shown()) {
        lv_obj_remove_flag(g_send_btn, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(g_send_btn, CMP_SEND_W, CMP_MIC_H);
        lv_obj_set_pos(g_send_btn, (g_width - CMP_SEND_W) / 2, row_y());
    } else {
        lv_obj_add_flag(g_send_btn, LV_OBJ_FLAG_HIDDEN);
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
    if (g_chat < 0) {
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
    if (g_chat < 0) {
        return false;
    }
    char buf[UI_FIELD_TEXT_MAX + 1];
    ui_field_take_text(&g_field, buf, sizeof buf);
    if (!buf[0]) {
        return false;
    }
    char id[UI_MSG_ID_LEN] = "";
    int rc = compose_send(g_chat, buf, id, sizeof id);
    if (rc < 0 && !id[0]) {
        return false;   /* emit_mine refused: keep the draft */
    }
    ui_field_clear(&g_field);
    (void)now_ms;
    sync_row();
    return true;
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

static void on_mic_pressed(lv_event_t *e)
{
    (void)e;
    uint32_t now = lv_tick_get();
    g_mic_press_y = pointer_y();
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

static void on_mic_pressing(lv_event_t *e)
{
    (void)e;
    pressing_lock(&g_mic_cap, g_mic_btn);
}

/* The press was taken away while the finger is still down (LVGL re-searched
 * the object under it). That is NOT a release, and treating it as one is how
 * a slide produced a 0-second note: the capture ended at the moment the
 * finger left the tile (#42 item 3). PRESS_LOCK keeps the tile's press for
 * the whole drag, so this is a safety net; when it does fire the slide is a
 * lock attempt, never a stop. */
static void on_mic_press_lost(lv_event_t *e)
{
    (void)e;
    if (!ui_capture_running(&g_mic_cap)) {
        return;
    }
    ui_capture_lock(&g_mic_cap);
    paint();
    lock_bounce(g_mic_btn);
}

static void on_mic_released(lv_event_t *e)
{
    (void)e;
    uint32_t now = lv_tick_get();
    if (ui_capture_lift(&g_mic_cap, now)) {
        deliver_mic(now);
    } else {
        paint();
    }
}

static void on_stt_pressed(lv_event_t *e)
{
    (void)e;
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

static void on_send_tap(lv_event_t *e)
{
    if (ui_input_drag_moved() || lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;   /* a drag across the tile is not a tap */
    }
    ui_compose_send(lv_tick_get());
}

/* Delete: the left-hand end of the compose row, the touch twin of the
 * backspace shoulder (SHOULDER-L). It drives the field's own deletion path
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

static void on_delete_tap(lv_event_t *e)
{
    (void)e;
    ui_compose_delete_tap();
}

/* Back: the right-hand end of the compose row, beside Send. The two-tap
 * rule (Eli, 2026-12-02): the FIRST tap leaves typing/selection — it
 * deactivates the field (the ribbon and caret hide) and keeps the draft;
 * the SECOND tap leaves the page (ui_shell_go_back, the same funnel the
 * right shoulder / BACK key takes). This is the NEW control's rule, NOT the
 * existing shoulder's (which deletes while there is text). */
void ui_compose_back_tap(void)
{
    if (!g_root) {
        return;
    }
    if (ui_field_focused(&g_field)) {
        ui_field_set_focus(&g_field, false);
        ui_field_refresh(&g_field);
        paint();
    } else {
        ui_shell_go_back();
    }
}

static void on_back_tap(lv_event_t *e)
{
    (void)e;
    ui_compose_back_tap();
}

/* The mode chip: tapping cycles T9 -> ABC -> 123 -> T9 (the field's own
 * mode path, the same one the # key and the strip's mode half take). */
static void on_chip_tap(lv_event_t *e)
{
    if (ui_input_drag_moved() || lv_indev_get_press_moved(lv_event_get_indev(e))) {
        return;   /* a drag is not a tap */
    }
    if (!ui_field_focused(&g_field)) {
        /* Leave the field's deactivated state by re-focusing it first: the
         * strip and this chip are the field's faces, not the page's. */
        ui_field_set_focus(&g_field, true);
        ui_field_refresh(&g_field);
        paint();
        return;
    }
    ui_field_cycle_mode(&g_field);
    ui_field_refresh(&g_field);
    paint();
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
    /* The Back button's deactivation (#44) is a real state, not a cosmetic
     * one: a typing key is the keypad's way back in — it re-focuses the
     * field and falls through. Anything else hands back to the shell, so
     * BACK leaves the page and quick-actions stay the shell's. */
    if (!ui_field_focused(&g_field)) {
        if (!key_types(key)) {
            return false;
        }
        ui_field_set_focus(&g_field, true);
        ui_field_refresh(&g_field);
        paint();
    }

    if (key == HAL_KEY_OK && g_mic_ok) {
        g_mic_ok = false;
        if (ui_capture_up(&g_mic_cap, now_ms)) {
            deliver_mic(now_ms);
        } else {
            paint();
        }
        return true;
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

void ui_compose_set_chat(int chat_idx)
{
    if (!g_root) {
        return;
    }
    if (chat_idx == g_chat) {
        return;   /* a refresh of the SAME thread keeps the draft */
    }
    g_chat = chat_idx;
    ui_field_clear(&g_field);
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
    g_width = w;

    g_root = lv_obj_create(parent);
    lv_obj_remove_style_all(g_root);
    lv_obj_set_size(g_root, w, CMP_BTN);
    lv_obj_set_pos(g_root, 0, 0);
    lv_obj_clear_flag(g_root, LV_OBJ_FLAG_SCROLLABLE);

    /* The shared editor: the phone's ONE engine and base dictionary. */
    ui_field_init(&g_field, ui_typing_engine(), ui_typing_dict());
    ui_field_set_placeholder(&g_field, "Type a message");
    ui_field_set_picker_enabled(&g_field, true);   /* #48 picker in the bar */

    /* The mode chip sits between the field and the STT tile: the mode
     * indicator is the face of the phone's typing state on this screen. */
    int field_w = w - 2 * CMP_INSET_X - CMP_CHIP_W - CMP_BTN - 2 * CMP_BTN_GAP;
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

    /* The mode chip (the mode indicator, #44): "<lang>/<mode>" in the field
     * line, next to the field. Tap cycles the mode (the same path the # key
     * and the strip's mode half take). */
    int chip_x = CMP_INSET_X + field_w + CMP_BTN_GAP;
    g_chip_lbl = lv_label_create(g_root);
    lv_obj_set_style_pad_all(g_chip_lbl, 0, 0);
    lv_obj_set_size(g_chip_lbl, CMP_CHIP_W, CMP_BTN);
    lv_obj_set_pos(g_chip_lbl, chip_x, 0);
    lv_obj_set_style_radius(g_chip_lbl, 0, 0);
    lv_obj_set_style_bg_opa(g_chip_lbl, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(g_chip_lbl, C_SURFACE, 0);
    lv_obj_set_style_border_width(g_chip_lbl, 2, 0);
    lv_obj_set_style_border_color(g_chip_lbl, C_BORDER, 0);
    lv_obj_set_style_text_align(g_chip_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text_static(g_chip_lbl, "En/T9");
    lv_obj_add_flag(g_chip_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(g_chip_lbl, on_chip_tap, LV_EVENT_RELEASED, NULL);

    /* The Delete button: the left-hand end of the bottom row, the touch twin
     * of the backspace shoulder. */
    g_del_btn = mk_button(g_root, CMP_INSET_X, CMP_BTN + CMP_MIC_GAP,
                          CMP_DEL_W, CMP_MIC_H);
    g_del_lbl = lv_label_create(g_del_btn);
    lv_obj_remove_flag(g_del_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(g_del_lbl, 0, 0);
    lv_label_set_text(g_del_lbl, I_DELETE);
    lv_obj_center(g_del_lbl);
    lv_obj_add_event_cb(g_del_btn, on_delete_tap, LV_EVENT_RELEASED, NULL);

    /* The Back button: the right-hand end of the bottom row, beside Send.
     * Two taps: exit typing first, then leave the page (see the seam). */
    g_back_btn = mk_button(g_root, w - CMP_INSET_X - CMP_BACK_W,
                           CMP_BTN + CMP_MIC_GAP, CMP_BACK_W, CMP_MIC_H);
    g_back_lbl = lv_label_create(g_back_btn);
    lv_obj_remove_flag(g_back_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(g_back_lbl, 0, 0);
    lv_label_set_text(g_back_lbl, I_BACK);
    lv_obj_center(g_back_lbl);
    lv_obj_add_event_cb(g_back_btn, on_back_tap, LV_EVENT_RELEASED, NULL);

    /* Send: the bottom row's other tenant (green key's touch twin). */
    g_send_btn = mk_button(g_root, (w - CMP_SEND_W) / 2, CMP_BTN + CMP_MIC_GAP,
                           CMP_SEND_W, CMP_MIC_H);
    g_send_lbl = lv_label_create(g_send_btn);
    lv_obj_remove_flag(g_send_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(g_send_lbl, 0, 0);
    lv_label_set_text(g_send_lbl, I_SEND);
    lv_obj_align(g_send_lbl, LV_ALIGN_LEFT_MID, 14, 0);
    g_send_word = lv_label_create(g_send_btn);
    lv_obj_remove_flag(g_send_word, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(g_send_word, 0, 0);
    lv_label_set_text(g_send_word, "Send");
    lv_obj_align(g_send_word, LV_ALIGN_LEFT_MID, 30, 0);
    lv_obj_add_event_cb(g_send_btn, on_send_tap, LV_EVENT_RELEASED, NULL);

    /* The voice-note button, centred under the bar (empty field only). */
    g_mic_btn = mk_button(g_root, (w - CMP_MIC_W) / 2, CMP_BTN + CMP_MIC_GAP,
                          CMP_MIC_W, CMP_MIC_H);
    g_mic_icon = lv_label_create(g_mic_btn);
    lv_obj_remove_flag(g_mic_icon, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(g_mic_icon, 0, 0);
    lv_label_set_text(g_mic_icon, I_MIC);
    lv_obj_align(g_mic_icon, LV_ALIGN_LEFT_MID, 12, 0);

    g_mic_lbl = lv_label_create(g_mic_btn);
    lv_obj_remove_flag(g_mic_lbl, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_pad_all(g_mic_lbl, 0, 0);
    lv_label_set_text(g_mic_lbl, "Voice note");
    lv_obj_align(g_mic_lbl, LV_ALIGN_LEFT_MID, 38, 0);

    lv_obj_add_event_cb(g_mic_btn, on_mic_pressed, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(g_mic_btn, on_mic_pressing, LV_EVENT_PRESSING, NULL);
    lv_obj_add_flag(g_mic_btn, LV_OBJ_FLAG_PRESS_LOCK);   /* #42 - see above */
    lv_obj_add_event_cb(g_mic_btn, on_mic_released, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(g_mic_btn, on_mic_press_lost, LV_EVENT_PRESS_LOST, NULL);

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
    lv_obj_set_style_text_font(g_send_lbl, ui_font_icon_s(), 0);
    lv_obj_set_style_text_font(g_send_word, ui_font_body_m(), 0);
    lv_obj_set_style_text_font(g_mic_icon, ui_font_icon_s(), 0);
    lv_obj_set_style_text_font(g_mic_lbl, ui_font_body_m(), 0);
    lv_obj_set_style_text_color(g_send_word, C_TEXT, 0);
    lv_obj_set_style_text_color(g_send_lbl, C_ACCENT, 0);

    /* The #44 furniture: chip (the mode/language indicator), Delete and
     * Back. Fonts: chrome for the chip (it must fit 56 px), the standard
     * icons for Delete and Back. */
    lv_obj_set_style_text_font(g_chip_lbl, ui_font_chrome(), 0);
    lv_obj_set_style_text_color(g_chip_lbl, C_ACCENT, 0);
    lv_obj_set_style_text_font(g_del_lbl, ui_font_icon_s(), 0);
    lv_obj_set_style_text_color(g_del_lbl, C_TEXT_DIM, 0);
    lv_obj_set_style_text_font(g_back_lbl, ui_font_icon_s(), 0);
    lv_obj_set_style_text_color(g_back_lbl, C_TEXT, 0);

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
