/*
 * ui_wifi.h — the Settings > Wi-Fi pages (network list + password entry).
 *
 * Two pages, one module:
 *
 *   WIFI       a canonical menu_t: a Status row (the live link: SSID + IP,
 *              or the honest offline/failed state), Rescan and Forget
 *              actions, then one row per scanned network — lock icon when
 *              secured, "SAVED" when the credentials are in the store, the
 *              RSSI in the value column. CENTER on a network opens the
 *              password page for it.
 *
 *   PASSWORD   the shared T9 field (ui_field.c, ABC mode) in an editor
 *              page — the same surface as the flavour-text editor. OK
 *              connects (and stores the credentials for the next boot);
 *              BACK leaves without connecting.
 *
 * The page reads and writes the hal_net seam directly (like ui_storage
 * reads the device model): scan results and link state are polled — on
 * show, and by a 500 ms tick while the page is on top — because the radio
 * is async and the UI thread never waits on it.
 */
#pragma once

#include "ui_menu.h"    /* ui_screen_id_t */
#include "ui_pages.h"   /* ui_page_t      */

#ifdef __cplusplus
extern "C" {
#endif

/* The SSID the password page connects to. Set by the network row's
 * activation; "" means no network was chosen (the page says so). */
void ui_wifi_set_pending(const char *ssid);
const char *ui_wifi_pending(void);

/* The two actions the page and its options sidebar share. */
void ui_wifi_rescan(void);
void ui_wifi_forget(void);

/* Test seam: the row count the page currently renders (3 fixed + scans). */
int ui_wifi_row_count(void);

/* The self-contained page structs (ui_pages.h), built in this module. */
extern const ui_page_t ui_page_wifi;
extern const ui_page_t ui_page_wifipass;

#ifdef __cplusplus
}
#endif