/*
 * ui_icons.h — Font Awesome 6 solid glyph strings (spec §7: whole-pixel icons).
 *
 * Icons are drawn as bitmap-font glyphs from the baked-in FA-Solid face; each
 * is a handful of whole-pixel primitives in one palette colour. The constants
 * live here so every module (shell, renderer, pages) names the same codepoints
 * without duplicating the table. Add a glyph once, here, and use it anywhere.
 */
#pragma once

#include <stdint.h>

#define I_USER       u8"\uF007"   /* user                */
#define I_USERS      u8"\uF0C0"   /* users               */
#define I_ARCHIVE    u8"\uF187"   /* box-archive         */
#define I_ENVELOPE   u8"\uF0E0"   /* envelope            */
#define I_PHONE      u8"\uF095"   /* phone               */
#define I_COMMENT    u8"\uF075"   /* comment (WhatsApp)  */
#define I_MAP_PIN    u8"\uF276"   /* map-pin             */
#define I_JOURNAL    u8"\uF02D"   /* book                */
#define I_GEAR       u8"\uF013"   /* gear                */
#define I_SIGNAL     u8"\uF012"   /* signal bars         */
#define I_BATTERY    u8"\uF240"   /* battery-full        */
#define I_PLANE      u8"\uF072"   /* plane               */
#define I_BOLT       u8"\uF0E7"   /* bolt                */
#define I_CARET_R    u8"\uF0DA"   /* caret-right (select) */
#define I_CARET_L    u8"\uF0D9"   /* caret-left           */
#define I_ELLIPSIS   u8"\uF141"   /* ellipsis             */
#define I_INBOX      u8"\uF02C"   /* inbox (ALL category) */
#define I_HEART      u8"\uF004"   /* heart (FAVORITES)    */
#define I_TH         u8"\uF00A"   /* th-large (grid view) */
#define I_LOCK       u8"\uF023"   /* lock (lock screen)   */
#define I_ARROW_DOWN u8"\uF063"   /* arrow-down (NOTIF-3's "N new" pin) */
/* Appearance rows (Settings > Display / Font). Named here like every other
 * glyph so a page never carries a bare codepoint. */
#define I_PALETTE    u8"\uF53F"   /* palette (appearance) */
#define I_ADJUST     u8"\uF042"   /* circle-half-stroke (dark/light) */
#define I_FONT       u8"\uF031"   /* font                 */
#define I_HEADING    u8"\uF1DC"   /* heading              */
#define I_PARAGRAPH  u8"\uF1DD"   /* paragraph            */
/* The compose row (#25). Three FA-Solid glyphs: the voice note, Whisper STT
 * (a microphone with sound lines — the dictation control), and send. */
#define I_MIC        u8"\uF130"   /* microphone           */
#define I_MIC_LINES  u8"\uF3C9"   /* microphone-lines (STT) */
#define I_SEND       u8"\uF1D8"   /* paper-plane (send)   */
/* The compose row's new furniture (#44): a Back affordance (caret-left, the
 * page-leave twin of the right shoulder) and a Delete affordance (backspace,
 * the shoulder's touch twin). Same codepoints the field already uses for
 * its caret and its backspace — one glyph per role. */
#define I_BACK       u8"\uF0D9"   /* caret-left (back)    */
#define I_DELETE     u8"\uF55A"   /* backspace (delete)  */
/* The quick-actions sheet (#24): the two slider icons, the ringer states and
 * the placeholder tiles the sketch draws. Codepoints are read out of the
 * SHIPPED FA-Solid.ttf, whose table is FA5-era: bell-slash is F1F6 there
 * (FA6's F1E6 is `plug`), wifi is F1EB, and sun/moon are BMP glyphs. */
#define I_SUN        u8"\u2600"   /* sun (brightness)     */
#define I_VOLUME     u8"\uF028"   /* volume-high (full sound) */
#define I_VOLUME_OFF u8"\uF6A9"   /* volume-xmark (no sound)  */
#define I_PHONE_VIBR u8"\uF3CD"   /* mobile-screen-button (vibration) */
#define I_BELL_OFF   u8"\uF1F6"   /* bell-slash (do not disturb) */
#define I_BELL       u8"\uF0F3"   /* bell (popup previews)            */
#define I_WIFI       u8"\uF1EB"   /* wifi                 */
#define I_TORCH      u8"\uF0EB"   /* lightbulb (torch)    */
#define I_MOON       u8"\u23FE"   /* moon (sleep)         */
#define I_CLOCK      u8"\uF017"   /* clock                */

/* Per-glyph ink-centre correction for tray cells (issue #27). The dynamic
 * nudge in ui_menu.c centres the reported ink box inside the reported
 * advance; tiny_ttf's rounded bitmap boxes leave a residual of up to ~1 px
 * per glyph. Measured on the 320-px frames, only the phone needs one: +1 px
 * moves its ink centre from -1.5 px to -0.5 px, matching its siblings; every
 * other tray glyph is already within 0.5 px of its cell centre. */
static inline int ui_icon_x_nudge(uint32_t cp)
{
    switch (cp) {
    case 0xF095: return +1;   /* phone */
    default:     return 0;
    }
}
