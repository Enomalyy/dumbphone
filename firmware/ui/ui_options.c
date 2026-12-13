/*
 * ui_options.c — the per-page options tables behind the SHOULDER-L sidebar.
 *
 * Pages are data (spec §4): each page owns a small const table of
 * opt_entry_t rows, exposed through one accessor per page. Every listed
 * option is an action that WORKS in the current UI state — opening a real
 * page. Nothing here is inert: the sidebar shows only options
 * relevant to the page it overlays. The page registry (ui_shell.c) wires
 * each page's `options` field to its accessor (spec §16.3).
 */

#include "ui_shell.h"   /* the screen enum: UI_SCREEN_* */
#include <stddef.h>

#include "ui/ui_options.h"
#include "ui/ui_icons.h"
#include "ui/ui_chat_view.h"  /* Leg 3: the conversation page's commands  */
#include "ui/ui_wifi.h"       /* the Wi-Fi page's Rescan / Forget actions */

/* HOME: a compose entry + jumps into the Calls pages. */
static const opt_entry_t opts_home[] = {
    { "New Chat",     I_ENVELOPE, OPT_ACTION_PAGE, UI_SCREEN_STUB, "New Message" },
    { "Call History", I_PHONE,    OPT_ACTION_PAGE, UI_SCREEN_CALLHIST, NULL },
    { "Contacts",     I_USERS,    OPT_ACTION_PAGE, UI_SCREEN_CONTACTS, NULL },
};

/* Messaging (the chat list): the same compose entry + Calls jumps, plus
 * the Messaging settings page (#30) — the nested per-category page. */
static const opt_entry_t opts_messaging[] = {
    { "New Chat",     I_ENVELOPE,  OPT_ACTION_PAGE, UI_SCREEN_STUB, "New Message" },
    { "Call History", I_PHONE,     OPT_ACTION_PAGE, UI_SCREEN_CALLHIST, NULL },
    { "Contacts",     I_USERS,     OPT_ACTION_PAGE, UI_SCREEN_CONTACTS, NULL },
    { "Messaging",    I_GEAR,      OPT_ACTION_PAGE, UI_SCREEN_MESSAGING_SETTINGS, NULL },
    { "About",        I_GEAR,      OPT_ACTION_PAGE, UI_SCREEN_MESSAGING_ABOUT, NULL },
    { "Groups",      I_USERS,     OPT_ACTION_PAGE, UI_SCREEN_MESSAGING_GROUPS, NULL },
    { "Calls",       I_PHONE,     OPT_ACTION_PAGE, UI_SCREEN_MESSAGING_CALLS, NULL },
};

/* Main menu: its SETTINGS category is where settings live (spec §14.13) —
 * the entry switches the menu to it. The main-menu view is chosen by
 * Display's one cycling Menu Style row (spec §14.3) — the sidebar no longer
 * carries per-style entries. */
static const opt_entry_t opts_menu[] = {
    { "Settings", I_ELLIPSIS, OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};

/* Display page: the Theme submenu and the three font roles are one level
 * deeper; the menu's SETTINGS category is one back. */
static const opt_entry_t opts_display[] = {
    { "Themes",     I_PALETTE,   OPT_ACTION_PAGE, UI_SCREEN_THEME, NULL },
    { "Font Roles", I_TH,        OPT_ACTION_PAGE, UI_SCREEN_FONT, NULL },
    { "Settings",   I_GEAR,      OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};

/* Theme page: back to Display; the menu's SETTINGS category is one back. */
static const opt_entry_t opts_theme[] = {
    { "Display",  I_PALETTE, OPT_ACTION_PAGE, UI_SCREEN_DISPLAY, NULL },
    { "Settings", I_GEAR,    OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};

/* Wallpaper selector (stage 3): back to Display, whose value column shows the
 * stored design once the page pops; the menu's SETTINGS category is one back. */
static const opt_entry_t opts_wallpaper[] = {
    { "Display",  I_PALETTE, OPT_ACTION_PAGE, UI_SCREEN_DISPLAY, NULL },
    { "Settings", I_GEAR,    OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};
static const opt_entry_t opts_font[] = {
    { "Display",  I_TH,   OPT_ACTION_PAGE, UI_SCREEN_DISPLAY, NULL },
    { "Settings", I_GEAR, OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};

/* The shortcut menu and its picker (#23): back to the menu's SETTINGS
 * category. The config page is one row per assignable key. */
static const opt_entry_t opts_shortcuts[] = {
    { "Settings", I_GEAR, OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};

/* Call history: a compose entry + the contacts list. */
static const opt_entry_t opts_callhist[] = {
    { "New Call",   I_BOLT,  OPT_ACTION_PAGE, UI_SCREEN_STUB, "New Call" },
    { "Contacts",   I_USERS, OPT_ACTION_PAGE, UI_SCREEN_CONTACTS, NULL },
};

/* Contacts: back to the call history. */
static const opt_entry_t opts_contacts[] = {
    { "Call History", I_PHONE, OPT_ACTION_PAGE, UI_SCREEN_CALLHIST, NULL },
};

/* Dial (#22): the two lists its number line is a shortcut into. */
static const opt_entry_t opts_dial[] = {
    { "Contacts",     I_USERS, OPT_ACTION_PAGE, UI_SCREEN_CONTACTS, NULL },
    { "Call History", I_PHONE, OPT_ACTION_PAGE, UI_SCREEN_CALLHIST, NULL },
};

/* Stub leaf: back to the main menu. */
static const opt_entry_t opts_stub[] = {
    { "Main Menu", I_ELLIPSIS, OPT_ACTION_MAIN_MENU, UI_SCREEN_NONE, NULL },
};

/* One accessor per page — the lock screen has no options: locked is a
 * state, not a page with actions. */
const opt_entry_t *ui_opts_home(int *n)      { *n = 3; return opts_home; }
const opt_entry_t *ui_opts_chatlist(int *n)  { *n = 7; return opts_messaging; }
const opt_entry_t *ui_opts_menu(int *n)      { *n = 1; return opts_menu; }
const opt_entry_t *ui_opts_display(int *n)   { *n = 3; return opts_display; }
const opt_entry_t *ui_opts_theme(int *n)     { *n = 2; return opts_theme; }
const opt_entry_t *ui_opts_wallpaper(int *n) { *n = 2; return opts_wallpaper; }
const opt_entry_t *ui_opts_font(int *n)      { *n = 2; return opts_font; }
const opt_entry_t *ui_opts_shortcuts(int *n) { *n = 1; return opts_shortcuts; }

/* Storage page: back to the menu's SETTINGS category. */
static const opt_entry_t opts_storage[] = {
    { "Settings", I_GEAR, OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};
const opt_entry_t *ui_opts_storage(int *n) { *n = 1; return opts_storage; }

/* Messaging page: back to the menu's SETTINGS category. */
static const opt_entry_t opts_messaging_settings[] = {
    { "Settings", I_GEAR, OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};
const opt_entry_t *ui_opts_messaging_settings(int *n) { *n = 1; return opts_messaging_settings; }
const opt_entry_t *ui_opts_callhist(int *n)  { *n = 2; return opts_callhist; }
const opt_entry_t *ui_opts_contacts(int *n)  { *n = 1; return opts_contacts; }
const opt_entry_t *ui_opts_dial(int *n)      { *n = 2; return opts_dial; }
const opt_entry_t *ui_opts_stub(int *n)      { *n = 1; return opts_stub; }
const opt_entry_t *ui_opts_lock(int *n)      { *n = 0; return NULL; }
/* Leg 3 (chat D-pad nav): the conversation page's NAV sidebar — the same
 * three side actions the NAV face's keys carry (RIGHT reply, LEFT forward,
 * OK expand), so a reader who forgets the keys still finds them. Command
 * entries (OPT_ACTION_CMD): the sidebar closes, then the page acts. */
static const opt_entry_t opts_conv[] = {
    { "Reply",   I_COMMENT, OPT_ACTION_CMD, UI_SCREEN_NONE, NULL,
      ui_chatview_cmd_reply },
    { "Forward", I_SEND,    OPT_ACTION_CMD, UI_SCREEN_NONE, NULL,
      ui_chatview_cmd_forward },
    { "Expand",  I_ELLIPSIS, OPT_ACTION_CMD, UI_SCREEN_NONE, NULL,
      ui_chatview_cmd_expand },
};
const opt_entry_t *ui_opts_conv(int *n)      { *n = 3; return opts_conv; }
const opt_entry_t *ui_opts_field(int *n)     { *n = 0; return NULL; }

/* Flavour text editor: back to the Display page, which owns the row. */
static const opt_entry_t opts_flavourtext[] = {
    { "Display", I_FONT, OPT_ACTION_PAGE, UI_SCREEN_DISPLAY, NULL },
};
const opt_entry_t *ui_opts_flavourtext(int *n) { *n = 1; return opts_flavourtext; }

/* Wi-Fi page: the two actions the rows carry, plus the way back to the
 * menu's SETTINGS category. */
static const opt_entry_t opts_wifi[] = {
    { "Rescan",  I_SIGNAL, OPT_ACTION_CMD, UI_SCREEN_NONE, NULL,
      ui_wifi_rescan },
    { "Forget network",  I_DELETE, OPT_ACTION_CMD, UI_SCREEN_NONE, NULL,
      ui_wifi_forget },
    { "Settings", I_GEAR, OPT_ACTION_SETTINGS_CAT, UI_SCREEN_NONE, NULL },
};
const opt_entry_t *ui_opts_wifi(int *n) { *n = 3; return opts_wifi; }

/* Password page: back to the Wi-Fi list, which owns the network choice. */
static const opt_entry_t opts_wifipass[] = {
    { "Wi-Fi", I_WIFI, OPT_ACTION_PAGE, UI_SCREEN_WIFI, NULL },
};
const opt_entry_t *ui_opts_wifipass(int *n) { *n = 1; return opts_wifipass; }
