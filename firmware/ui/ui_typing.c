/*
 * ui_typing.c — one engine, one base dictionary, one language choice.
 *
 * See ui_typing.h. The split from the pages is what keeps "the words the
 * user accepted" in one overlay: the lab page (#34 P1b) and the messaging
 * search box (#29) hand the SAME t9_t to their ui_field, so a word taught
 * on one is a candidate on the other.
 *
 * No LVGL and no file I/O: the host binds its sample blob through
 * ui_typing_set_dict(); a device with no binding maps its flash partition
 * through model/t9_dict.c's hal_flash seam (the same call the lab page
 * used to make for itself).
 *
 * The dictionary belongs to a language (issue #41 B3): each open or bound
 * dictionary remembers the keyboard language it was opened for, and
 * ui_typing_apply_language() drops it when that choice changes, so the next
 * ui_typing_dict() re-opens the partition of the NEW language. A failed
 * open is not retried for the same label — the partition table does not
 * change under us.
 */

#include "ui_typing.h"

#include <string.h>

#include "hal/hal_mem.h"      /* DP_BIG_BSS: the engine is ~43 KB on the chip */
#include "model/settings.h"

static DP_BIG_BSS t9_t     g_t9;        /* PSRAM on the chip, not DRAM   */
static DP_BIG_BSS t9_dict_t g_dict;     /* mapped from the partition     */
static const t9_dict_t *g_dict_p;       /* the one in use, if any        */
static int   g_dict_lang = -1;          /* keyboard_lang of the dict in use */
static char  g_tried_label[16];         /* partition label last opened for */
static bool  g_started;                 /* engine reset + language applied */

const char *ui_typing_partition_label(void)
{
    return (model_settings()->keyboard_lang == MODEL_KB_HEBREW)
               ? "t9_dict_he" : "t9_dict";
}

void ui_typing_apply_language(void)
{
    if (g_started) {
        t9_set_language(&g_t9,
                        (model_settings()->keyboard_lang == MODEL_KB_HEBREW)
                            ? T9_LANG_HEBREW : T9_LANG_LATIN);
    }
    /* A dictionary is only valid for the language it was opened for. When
     * the choice changes, drop whatever is in use — bound or mapped — so
     * ui_typing_dict() re-opens the new partition (or reports none). This
     * holds before the engine has started too: a seed then opens for the
     * NEW language. The "already tried" marker is cleared with the pointer:
     * a stale marker alone would make the next ui_typing_dict() skip the
     * fresh open — and, with the partition now mapped, return NULL forever. */
    if (g_dict_p && g_dict_lang != model_settings()->keyboard_lang) {
        g_dict_p = NULL;
        g_dict_lang = -1;
        g_tried_label[0] = '\0';
    }
}

t9_t *ui_typing_engine(void)
{
    if (!g_started) {
        t9_reset(&g_t9);
        g_started = true;
        ui_typing_apply_language();
    }
    return &g_t9;
}

const t9_dict_t *ui_typing_dict(void)
{
    if (g_dict_p) {
        return g_dict_p;
    }
    const char *want = ui_typing_partition_label();
    if (!g_tried_label[0] || strcmp(g_tried_label, want) != 0) {
        strncpy(g_tried_label, want, sizeof g_tried_label - 1);
        g_tried_label[sizeof g_tried_label - 1] = '\0';
        if (t9_dict_open_partition(&g_dict, want) == T9_DICT_OK) {
            g_dict_p = &g_dict;
            g_dict_lang = model_settings()->keyboard_lang;
        }
    }
    return g_dict_p;
}

void ui_typing_set_dict(const t9_dict_t *dict)
{
    g_dict_p = dict;
    /* A bound dictionary speaks for its own language (the blob's header),
     * not for whatever the settings happen to say: the drop check in
     * ui_typing_apply_language() compares the two, and a Latin blob kept
     * past a Hebrew toggle would be served to the wrong script. */
    g_dict_lang = dict ? dict->lang : -1;
    if (!dict) {
        g_tried_label[0] = '\0';
    }
}
