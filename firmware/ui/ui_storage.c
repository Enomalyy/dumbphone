/*
 * ui_storage.c — the Settings > Storage page (issue #50).
 *
 * The page is a canonical menu_t; this file owns the values and the action.
 * It reads the device model (storage_device.h) — the SAME seam hal_storage
 * uses — and the store's journal size, and writes nothing directly except
 * the dev FILL action (a sparse file in the user volume: its purpose is to
 * make full-flash visible, so it bypasses the ENOSPC gate deliberately).
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include "ui/ui_pages.h"
#include "ui/ui_options.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(DP_HOST_BUILD)
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "host/src/storage_device.h"
#define DP_STORAGE_MODEL 1
#endif
#include "hal/hal_mem.h"
#include "model/chat_model.h"
#include "model/messages.h"
#include "model/store.h"
#include "ui/ui_menu.h"
#include "ui/ui_storage.h"
#include "ui/ui_keymap.h"

/* The value rows are inert; two action rows carry the FILL and EJECT semantics. */
enum {
    STORAGE_ROW_INTERNAL = 0,
    STORAGE_ROW_SD,
    STORAGE_ROW_JOURNAL,
    STORAGE_ROW_MESSAGES,
    STORAGE_ROW_FILL,
    STORAGE_ROW_EJECT,
};
#define N_STORAGE_ROWS 6

/* FILL levels, cycled: 70 -> 90 -> 100 -> 70 ... */
static const unsigned g_fill_levels[] = { 70, 90, 100 };
static unsigned g_fill_idx = 0;

static menu_item_t g_storage_items[N_STORAGE_ROWS] = {
    { .label = "Internal",  .icon = "", .target = UI_SCREEN_NONE },
    { .label = "SD card",   .icon = "", .target = UI_SCREEN_NONE },
    { .label = "Journal",   .icon = "", .target = UI_SCREEN_NONE },
    { .label = "Messages",  .icon = "", .target = UI_SCREEN_NONE },
    { .label = "Fill",      .icon = "", .target = UI_SCREEN_NONE },
    { .label = "Eject SD",  .icon = "", .target = UI_SCREEN_NONE },
};

/* Row metas must live in static storage (the renderer borrows pointers). */
static char g_internal_meta[48];
static char g_sd_meta[56];
static char g_journal_meta[32];
static char g_messages_meta[24];
static char g_fill_meta[16];

static const keymap_t km_storage = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

static menu_t g_storage_page = {
    .title   = "STORAGE",
    .items   = g_storage_items,
    .n_items = N_STORAGE_ROWS,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_storage,
};

static void human_bytes(uint64_t bytes, char *buf, size_t len)
{
    if (bytes >= 1ULL * 1024 * 1024 * 1024) {
        snprintf(buf, len, "%.1f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024 * 1024) {
        snprintf(buf, len, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024) {
        snprintf(buf, len, "%.1f KB", (double)bytes / 1024.0);
    } else {
        snprintf(buf, len, "%llu B", (unsigned long long)bytes);
    }
}

/* Big data structures live in PSRAM (hal_mem.h); a static here costs one
   buffer of external RAM instead of a whole list + per-chat message struct
   on the stack. */
static DP_BIG_BSS ui_chat_msgs_t total_messages_tmp;
static DP_BIG_BSS ui_chat_list_t total_messages_snapshot;

static int total_messages(void)
{
    /* F5a: the snapshot's rows carry their STABLE uid — count each chat's
     * messages by uid, never by position (the list re-sorts under the
     * user's eyes; a position would go stale mid-count). With an empty
     * directory the chat list falls back to the direct source (the shot
     * harness' fixtures, ui_messaging.c); count those rows too, or the
     * page shows 0 messages while the conversations plainly have them. */
    if (model_chats_snapshot(&total_messages_snapshot) < 0 &&
        ui_chat_source_load(&total_messages_snapshot) < 0) {
        return 0;
    }
    int total = 0;
    for (int i = 0; i < total_messages_snapshot.count; i++) {
        if (ui_chat_messages_load(total_messages_snapshot.chats[i].uid,
                                  &total_messages_tmp) == 0) {
            total += total_messages_tmp.count;
        }
    }
    return total;
}

static void refresh_values(void)
{
#if defined(DP_STORAGE_MODEL)
    uint64_t flash_used = storage_device_flash_used();
    uint64_t flash_cap  = storage_device_total(0);
    uint64_t sd_used    = storage_device_sd_used();
    uint64_t sd_cap     = storage_device_total(1);
    bool sd_present     = storage_device_sd_present();

    char used[16], cap[16];
    human_bytes(flash_used, used, sizeof used);
    human_bytes(flash_cap, cap, sizeof cap);
    if (flash_cap > 0 && flash_used >= flash_cap) {
        snprintf(g_internal_meta, sizeof g_internal_meta, "FULL");
    } else {
        snprintf(g_internal_meta, sizeof g_internal_meta, "%s / %s",
                 used, cap);
    }
    g_storage_items[STORAGE_ROW_INTERNAL].meta = g_internal_meta;

    if (!sd_present) {
        snprintf(g_sd_meta, sizeof g_sd_meta, "ABSENT");
    } else {
        char u[16], c[16];
        human_bytes(sd_used, u, sizeof u);
        human_bytes(sd_cap, c, sizeof c);
        snprintf(g_sd_meta, sizeof g_sd_meta, "%s / %s", u, c);
    }
    g_storage_items[STORAGE_ROW_SD].meta = g_sd_meta;

    size_t journal_bytes = 0;
    if (store_log_size(&journal_bytes) == 0) {
        char b[16];
        human_bytes(journal_bytes, b, sizeof b);
        snprintf(g_journal_meta, sizeof g_journal_meta, "%s", b);
    } else {
        snprintf(g_journal_meta, sizeof g_journal_meta, "0 B");
    }
    g_storage_items[STORAGE_ROW_JOURNAL].meta = g_journal_meta;
#else
    snprintf(g_internal_meta, sizeof g_internal_meta, "unknown");
    g_storage_items[STORAGE_ROW_INTERNAL].meta = g_internal_meta;
    snprintf(g_sd_meta, sizeof g_sd_meta, "unknown");
    g_storage_items[STORAGE_ROW_SD].meta = g_sd_meta;
    snprintf(g_journal_meta, sizeof g_journal_meta, "unknown");
    g_storage_items[STORAGE_ROW_JOURNAL].meta = g_journal_meta;
#endif

    snprintf(g_messages_meta, sizeof g_messages_meta, "%d", total_messages());
    g_storage_items[STORAGE_ROW_MESSAGES].meta = g_messages_meta;

    snprintf(g_fill_meta, sizeof g_fill_meta, "%u%%",
             g_fill_levels[g_fill_idx]);
    g_storage_items[STORAGE_ROW_FILL].meta = g_fill_meta;

    bool present =
#if defined(DP_STORAGE_MODEL)
        storage_device_sd_present();
#else
        true;
#endif
    g_storage_items[STORAGE_ROW_EJECT].label = present ? "Eject SD" : "Insert SD";
    g_storage_items[STORAGE_ROW_EJECT].meta = NULL;
}

void ui_storage_refresh(void) { refresh_values(); }

const keymap_t *ui_storage_keymap(void) { return &km_storage; }

menu_t *ui_storage_page(void)
{
    refresh_values();
    return &g_storage_page;
}

/* The dev FILL action: make the user volume look full without hammering the
 * gate (the point is to see the full-flash state, not to exercise a write).
 * A sparse file in the user volume; the device's usage counters read its
 * size, so the header/rows go honest. By design it bypasses hal_storage's
 * ENOSPC gate — nothing in the page claims otherwise, and the side-effect
 * is owned by the row, not a hidden path. */
static void apply_fill(unsigned pct)
{
#if defined(DP_STORAGE_MODEL)
    uint64_t cap = storage_device_total(0);
    uint64_t target = (uint64_t)((double)cap * pct / 100.0);
    const char *root = storage_device_root();

    char dir[1024];
    snprintf(dir, sizeof dir, "%s", root);
    mkdir(dir, 0755);
    char sub[1024];
    snprintf(sub, sizeof sub, "%s/user", root);
    mkdir(sub, 0755);

    char path[1024];
    snprintf(path, sizeof path, "%s/user/fill.bin", root);
    int fd = open(path, O_CREAT | O_WRONLY, 0644);
    if (fd < 0) return;
    ftruncate(fd, (off_t)target);
    close(fd);
#endif
}

void ui_storage_activate(uint8_t sel)
{
    if (sel == STORAGE_ROW_FILL) {
        unsigned pct = g_fill_levels[g_fill_idx];
        apply_fill(pct);
        g_fill_idx = (g_fill_idx + 1) % (sizeof g_fill_levels / sizeof g_fill_levels[0]);
    } else if (sel == STORAGE_ROW_EJECT) {
#if defined(DP_STORAGE_MODEL)
        if (storage_device_sd_present()) {
            storage_device_sd_eject();
        } else {
            storage_device_sd_insert();
        }
#endif
    }
}

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h).                       */
/* ----------------------------------------------------------------- */

static list_page_t *g_storage_list;

static lv_obj_t *storage_build(void)
{
    g_storage_list = ui_list_build(ui_shell_content_area(), ui_storage_page());
    return g_storage_list ? ui_list_root(g_storage_list) : NULL;
}

static menu_t *storage_menu(void)
{
    return ui_storage_page();
}

static list_page_t *storage_list(void)
{
    return g_storage_list;
}

static void storage_activate(void)
{
    if (!g_storage_list) {
        return;
    }
    ui_storage_activate(ui_list_sel(g_storage_list));
    ui_storage_refresh();
    ui_list_refresh(g_storage_list);
}

/* The rows are filled by an activate() call, so a re-show after transport
 * events must refresh them again, or they show stale boot-time rows. */
static void storage_on_show(void)
{
    if (!g_storage_list) {
        return;
    }
    ui_storage_refresh();
    ui_list_refresh(g_storage_list);
}

const ui_page_t ui_page_storage = {
    .name    = "storage",
    .screen  = UI_SCREEN_STORAGE,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = storage_build,
    .menu    = storage_menu,
    .list    = storage_list,
    .keymap  = ui_storage_keymap,
    .activate = storage_activate,
    .options = ui_opts_storage,
    .on_show = storage_on_show,
};
