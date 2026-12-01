/*
 * ui_messaging_settings.c — the Messaging settings page (#30).
 *
 * Rows are value rows: CENTER toggles the model value and the row's meta
 * column shows the new state. This page is the overflow for rarely-changed
 * messaging settings — anything that needs a real page lands here only
 * once it works (the header rule).
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include "ui/ui_pages.h"
#include "ui/ui_options.h"
#include "model/settings.h"
#include "ui/ui_messaging_settings.h"
#include "ui/ui_icons.h"
#include "ui/ui_keymap.h"

/* Row enum — value rows. */
enum {
    MSG_ROW_READ_RECEIPTS = 0,
    MSG_ROW_NOTIFY_PREVIEW,
    MSG_ROW_MEDIA_WIFI,
    MSG_ROW_KEEP_MEDIA,
    MSG_ROW_SOUND,
    N_MSG_ROWS
};

static const keymap_t km_msg = {
    .shoulder_l = ACT_OPEN_OPTIONS,
    .shoulder_r = ACT_GO_BACK,
    .center     = ACT_ACTIVATE,
    .end        = ACT_GOTO_HOME,
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
};

static menu_item_t g_msg_items[N_MSG_ROWS] = {
    { .label = "Read receipts", .icon = I_COMMENT, .target = UI_SCREEN_NONE },
    { .label = "Notification previews", .icon = I_BELL, .target = UI_SCREEN_NONE },
    { .label = "Media on WiFi", .icon = I_WIFI, .target = UI_SCREEN_NONE },
    { .label = "Keep media", .icon = I_ARCHIVE, .target = UI_SCREEN_NONE },
    { .label = "Sounds", .icon = I_VOLUME, .target = UI_SCREEN_NONE },
};

static menu_t g_msg_page = {
    .title   = "MESSAGING",
    .items   = g_msg_items,
    .n_items = N_MSG_ROWS,
    .sel     = 0,
    .cats    = NULL,
    .n_cats  = 0,
    .cat_sel = 0,
    .keys    = km_msg,
};

static void refresh(void)
{
    g_msg_items[MSG_ROW_READ_RECEIPTS].meta =
        model_settings()->msg_read_receipts ? "ON" : "OFF";
    g_msg_items[MSG_ROW_NOTIFY_PREVIEW].meta =
        model_settings()->msg_notify_preview ? "ON" : "OFF";
    g_msg_items[MSG_ROW_MEDIA_WIFI].meta =
        model_settings()->msg_media_wifi ? "ON" : "OFF";
    g_msg_items[MSG_ROW_KEEP_MEDIA].meta =
        model_settings()->msg_keep_media ? "ON" : "OFF";
    g_msg_items[MSG_ROW_SOUND].meta =
        model_settings()->msg_sound ? "ON" : "OFF";
}

menu_t *ui_messaging_settings_page(void)
{
    refresh();
    return &g_msg_page;
}

void ui_messaging_settings_activate(uint8_t sel)
{
    if (sel >= N_MSG_ROWS) {
        return;
    }
    switch (sel) {
    case MSG_ROW_READ_RECEIPTS:
        model_settings_set_msg_read_receipts(!model_settings()->msg_read_receipts);
        break;
    case MSG_ROW_NOTIFY_PREVIEW:
        model_settings_set_msg_notify_preview(!model_settings()->msg_notify_preview);
        break;
    case MSG_ROW_MEDIA_WIFI:
        model_settings_set_msg_media_wifi(!model_settings()->msg_media_wifi);
        break;
    case MSG_ROW_KEEP_MEDIA:
        model_settings_set_msg_keep_media(!model_settings()->msg_keep_media);
        break;
    case MSG_ROW_SOUND:
        model_settings_set_msg_sound(!model_settings()->msg_sound);
        break;
    }
}

void ui_messaging_settings_refresh(void)
{
    refresh();
}

const keymap_t *ui_messaging_settings_keymap(void)
{
    return &km_msg;
}

/* ----------------------------------------------------------------- */
/* The self-contained page struct (ui_pages.h).                       */
/* ----------------------------------------------------------------- */

static list_page_t *g_msg_settings_list;

static lv_obj_t *msg_settings_build(void)
{
    g_msg_settings_list = ui_list_build(ui_shell_content_area(), ui_messaging_settings_page());
    return g_msg_settings_list ? ui_list_root(g_msg_settings_list) : NULL;
}

static menu_t *msg_settings_menu(void)
{
    return ui_messaging_settings_page();
}

static list_page_t *msg_settings_list(void)
{
    return g_msg_settings_list;
}

static void msg_settings_activate(void)
{
    if (!g_msg_settings_list) {
        return;
    }
    ui_messaging_settings_activate(ui_list_sel(g_msg_settings_list));
    ui_messaging_settings_refresh();
    ui_list_refresh(g_msg_settings_list);
}

const ui_page_t ui_page_messaging_settings = {
    .name    = "messaging",
    .screen  = UI_SCREEN_MESSAGING_SETTINGS,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = msg_settings_build,
    .menu    = msg_settings_menu,
    .list    = msg_settings_list,
    .keymap  = ui_messaging_settings_keymap,
    .activate = msg_settings_activate,
    .options = ui_opts_messaging_settings,
};
