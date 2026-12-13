/*
 * ui_compose.h — the compose row of the conversation screen (issue #25).
 *
 * The bottom block of a conversation: the shared T9 field (ui_field) with the
 * Whisper STT button on its right. The compose row sits ABOVE the shared
 * softkey strip (#45): the strip's DELETE/BACK caps and its centre cap — the
 * send/voice-note control — are the page's bottom furniture (see the page's
 * key hook), not a bespoke second row of buttons.
 *
 * Input contract (issue #25's key-map comments are authoritative):
 *
 *   OK            voice note   hold → record · double-press → lock · only
 *                               while the field is empty
 *   *             Whisper STT  hold → dictate · double-press → lock; works
 *                               while a T9 word is being composed (#46)
 *   SHOULDER-L    backspace, accelerated while held
 *   CALL (green)  send
 *   T9 keys       the shared field (ui_field): digits, 0, 1, #, OK-commit,
 *                 BACK-backspace; `*` is dictation, candidates page on LEFT/RIGHT
 *
 * Every one of those also exists on the touch panel (see ui_capture.h for the
 * hold/lift/swipe-up/tap contract): the page is not done when only one path
 * works.
 *
 * What a finished capture BECOMES is deliberately split: a voice note is a
 * bubble in the thread (compose_send_voice — no audio path yet, so no delivery
 * marks); an STT transcript is inserted at the caret through the caller's
 * source hook (ui_compose_set_stt_source), which stays NULL until the relay
 * can transcribe. Nothing here invents text.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hal/hal_input.h"
#include "lvgl.h"
#include "model/chat_dir.h"   /* chat_uid_t (F5a) */

#include "ui_field.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build the row under `parent` (the conversation page's root), spanning `w`
 * pixels. Anchored later with ui_compose_anchor(). */
void ui_compose_build(lv_obj_t *parent, int w);

/* Open a conversation in the row: clears the field, resets both captures,
 * remembers whose messages a send belongs to. */
void ui_compose_set_chat(chat_uid_t uid);   /* F5a: the open chat's stable uid */

/* Leg 3 — the reply attachment. The chat view starts a reply (RIGHT in
 * NAV): set_reply() parks the answered message's id + snippet here; the
 * next send carries them into the record (compose_send_reply) and clears
 * the attachment; clear_reply() cancels it (BACK); set_chat() drops it
 * (it belongs to the old thread). */
void ui_compose_set_reply(const char *msg_id, const char *preview);
void ui_compose_clear_reply(void);
bool ui_compose_replying(void);
const char *ui_compose_reply_preview(void);   /* the banner reads it */

/* Bottom-anchor the block inside a page `page_h` tall. */
void ui_compose_anchor(int page_h);

/* The height the block wants right now (field line + ribbon). */
int ui_compose_height(void);

/* The vertical position of the row in its parent — the exact value the
 * page's layout asks for (page_h - ui_compose_height()), or 0 before build.
 * A test seam for "the compose box is re-anchored after the field view
 * changed size" (audit m5-R3). */
int ui_compose_root_y(void);

/* Raw-key hooks of the page (ui_pages.h `key_down` / `key`). */
bool ui_compose_key_down(hal_key_t key, uint32_t now_ms);
bool ui_compose_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms);

/* May this key repeat while held? Only the backspace shoulder, and only when
 * there is something to delete. */
bool ui_compose_repeatable(hal_key_t key);

/* Per-iteration poll: finishes a capture whose double-press window closed. */
void ui_compose_tick(uint32_t now_ms);

/* Called after any change that moves the block's height (the page re-lays
 * out the thread) — set by the conversation page. */
void ui_compose_set_on_change(void (*fn)(void));

/* Called when a capture produced a voice note: the thread gained a message. */
void ui_compose_set_on_sent(void (*fn)(void));

/* Where a transcript comes from. NULL (the default) means nothing can
 * transcribe yet — the STT button still records and locks, it just has no
 * text to insert. */
void ui_compose_set_stt_source(const char *(*fn)(void));

/* Send whatever the field holds (the green key and the send button both land
 * here). Returns true when a message was actually sent. */
bool ui_compose_send(unsigned now_ms);

/* Drop the draft (leaving the page: a half-typed message is not kept). */
void ui_compose_clear(void);

/* Appearance / geometry passes (spec §14.9). */
void ui_compose_restyle(void);
void ui_compose_relayout(void);

/* Tests and the page: the editor behind the row. */
ui_field_t *ui_compose_field(void);
/* Chat-nav batch #3: true when neither committed text nor a candidate
 * word sits in the field — UP has nothing to move up through. */
bool ui_compose_field_empty(void);
/* NAV-1/NAV-2: the field's focus — the conversation page's key-zone truth
 * (ui_chat_view.c reads this, never the field itself). */
bool ui_compose_field_focused(void);
/* BUG-B (Eli's web retest): observation seams for the mode gate — whether
 * either capture is in flight, and the mic/STT tile (the touch target the
 * gate covers alongside the centre cap and the key_down funnel). */
bool ui_compose_test_capture_running(void);
lv_obj_t *ui_compose_test_stt_btn(void);

/* Focus handoff (navigation vs. typing, Pass 1): the ONE path that changes
 * the field's focus — it sets focus, refreshes the field, syncs the strip
 * (the page's caps follow the mode), notifies the registered page callback
 * (the conversation page redraws its selection border), and repaints. The
 * strip's BACK cap and a tap on the compose box both land here. */
void ui_compose_set_focus(bool on);
/* The page's callback for every focus change (may be NULL). */
void ui_compose_set_on_focus(void (*fn)(void));

#ifdef __cplusplus
}
#endif

/* The strip's DELETE cap (SHOULDER-L) and BACK cap (SHOULDER-R) — the
 * actions the page's key hook calls. The Delete call drives the field's own
 * deletion path (ui_field_key's BACK branch); the Back call follows the
 * two-tap rule: first tap deactivates the field (draft kept), second tap
 * leaves the page. */
void ui_compose_delete_tap(void);
void ui_compose_back_tap(void);
