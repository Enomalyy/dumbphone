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
 */

#include "ui_typing.h"

#include "hal/hal_mem.h"      /* DP_BIG_BSS: the engine is ~43 KB on the chip */
#include "model/settings.h"

static DP_BIG_BSS t9_t     g_t9;        /* PSRAM on the chip, not DRAM   */
static DP_BIG_BSS t9_dict_t g_dict;     /* mapped from the partition     */
static const t9_dict_t *g_dict_p;       /* the one in use, if any        */
static bool g_started;                  /* engine reset + language applied */
static bool g_partition_tried;

const char *ui_typing_partition_label(void)
{
    return (model_settings()->keyboard_lang == MODEL_KB_HEBREW)
               ? "t9_dict_he" : "t9_dict";
}

void ui_typing_apply_language(void)
{
    if (!g_started) {
        return;   /* engine() will seed it */
    }
    t9_set_language(&g_t9,
                    (model_settings()->keyboard_lang == MODEL_KB_HEBREW)
                        ? T9_LANG_HEBREW : T9_LANG_LATIN);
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
    if (!g_partition_tried) {
        g_partition_tried = true;
        if (t9_dict_open_partition(&g_dict, ui_typing_partition_label()) ==
            T9_DICT_OK) {
            g_dict_p = &g_dict;
        }
    }
    return g_dict_p;
}

void ui_typing_set_dict(const t9_dict_t *dict)
{
    g_dict_p = dict;
}
