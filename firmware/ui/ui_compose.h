/*
 * ui_compose.h — the compose row of the conversation screen (issue #25).
 *
 * The bottom block of a conversation: the shared T9 field (ui_field) with the
 * Whisper STT button and the send button on its right, and — while the field
 * is EMPTY — the voice-note button centred under it. The softkey strip is
 * replaced on this screen (Eli's sketch, 28/11): the compose/T9 row is the
 * bottom furniture here, so the page is a full-height one (ui_pages.h).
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

#include "ui_field.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build the row under `parent` (the conversation page's root), spanning `w`
 * pixels. Anchored later with ui_compose_anchor(). */
void ui_compose_build(lv_obj_t *parent, int w);

/* Open a conversation in the row: clears the field, resets both captures,
 * remembers whose messages a send belongs to. */
void ui_compose_set_chat(int chat_idx);

/* Bottom-anchor the block inside a page `page_h` tall. */
void ui_compose_anchor(int page_h);

/* The height the block wants right now (field line + ribbon + mic row). */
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

#ifdef __cplusplus
}
#endif

/* #44 — the compose row's new controls. Called by the buttons' handlers
 * (and by tests); the Delete call drives the field's own deletion path
 * (ui_field_key's BACK branch), the Back call follows the two-tap rule
 * documented in ui_compose.c: first tap exits typing (deactivates the
 * field), second tap leaves the page. */
void ui_compose_delete_tap(void);
void ui_compose_back_tap(void);
