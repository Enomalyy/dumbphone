/*
 * ui_screens.h — the one identity for every page and screen in the UI
 * (roadmap Phase 1, F2: the single page-identity enum, nothing else maps
 * a page onto a page).
 *
 * UI_SCREEN_NONE (-1) is not a screen: it is the inert target value, the
 * one identity no registry row claims. HOME is its own screen (wallpaper +
 * widgets, spec §2): the base of the stack — END returns here from anywhere
 * and a second END on it locks. CHATLIST is the Messaging surface, reached
 * only through the main menu's MESSAGING category. MENU is the main-menu
 * category carousel, opened from HOME by CENTER. DISPLAY is the appearance
 * page of the menu's SETTINGS category (theme/font/menu/bar); SHORTCUTS is
 * the shortcut config page (issue #23: the four arrows + T9 1..9, each
 * opening a page or calling a contact) and its picker. CALLHIST / CONTACTS
 * are the Calls category's real pages (spec §2): the recent-calls list and
 * the contacts list. STUB is a generic leaf page for menu items whose real
 * content arrives in a later leg.
 */
#pragma once

typedef enum ui_screen_id {
    UI_SCREEN_NONE = -1,   /* inert target value — not a screen   */
    UI_SCREEN_HOME = 0,      /* home: wallpaper + widgets (ui_home.c)        */
    UI_SCREEN_CHATLIST,      /* Messaging: WhatsApp-style chat list          */
    UI_SCREEN_MENU,          /* main-menu category carousel (concept gen-09/03) */
    UI_SCREEN_DISPLAY,       /* SETTINGS category: theme/font/menu/bar (spec §14) */
    UI_SCREEN_THEME,         /* Settings > Display > Theme: the named palettes */
    UI_SCREEN_FONT,          /* Settings > Display > Font: headers/text/subtext */
    UI_SCREEN_FONT_DETAIL,   /* Font > a role: Face and Size, independent (§14.12) */
    UI_SCREEN_SHORTCUTS,     /* the one shortcut menu (#23)                      */
    UI_SCREEN_SHORTCUT_PICK, /* Shortcuts > a key: the assignment picker (#23)   */
    UI_SCREEN_CALLHIST,      /* Calls: recent calls list (spec §2)               */
    UI_SCREEN_CONTACTS,      /* Calls: contacts list (spec §2)                   */
    UI_SCREEN_STUB,          /* generic leaf page (title + "coming soon")       */
    UI_SCREEN_LOCK,          /* lock screen: keypad unlocks (spec §1)           */
    UI_SCREEN_CONV,          /* conversation: the selected chat's messages (§14.7) */
    UI_SCREEN_FIELD,         /* the shared T9 field's harness page (#34 P1b)     */
    UI_SCREEN_DIAL,          /* the dial screen: number line + contact matches (#22) */
    UI_SCREEN_STORAGE,       /* Settings > Storage: flash + SD device model (#50)   */
    UI_SCREEN_MESSAGING_SETTINGS, /* Settings > Messaging (issue #30)          */
    UI_SCREEN_MESSAGING_ABOUT,   /* Messaging sidebar > About (issue #28)     */
    UI_SCREEN_MESSAGING_GROUPS,  /* Messaging sidebar > Groups (issue #28)      */
    UI_SCREEN_MESSAGING_CALLS,    /* Messaging sidebar > Calls (issue #28)      */
    UI_SCREEN_WALLPAPER,     /* Display > Wallpaper: the selector (stage 3)     */
    UI_SCREEN_FLAVOUR_TEXT,  /* Display > Flavour text: the editor (stage 2)    */
    UI_SCREEN_WIFI,          /* Settings > Wi-Fi: scan list + status            */
    UI_SCREEN_WIFI_PASS,     /* Wi-Fi > a network: the password entry           */
    UI_SCREEN_COUNT          /* not a screen — bound for coverage checks        */
} ui_screen_id_t;
