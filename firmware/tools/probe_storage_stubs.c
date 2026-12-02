#include <stddef.h>
/*
 * probe_storage_stubs.c — renderer test doubles for the parity probe.
 *
 * Only the renderer symbols the ui_storage page module exports (its page
 * registration points at storage_build/activate/on_show, which call the
 * shared list renderer). A probe never builds or renders a page, so these
 * never run — they exist so the probe links without LVGL. Everything they
 * are called for is a no-op returning NULL/0; the page data path under
 * test is the real ui_storage.c.
 */
#include "ui/ui_menu.h"
#include "ui/ui_options.h"

list_page_t *ui_list_build(lv_obj_t *parent, menu_t *m) { (void)parent; (void)m; return NULL; }
void ui_list_refresh(list_page_t *p) { (void)p; }
uint8_t ui_list_sel(const list_page_t *p) { (void)p; return 0; }
lv_obj_t *ui_list_root(const list_page_t *p) { (void)p; return NULL; }

/* The only page this probe drives; kept empty so no renderer runs. */
const opt_entry_t *ui_opts_storage(int *n)
{
    if (n) *n = 0;
    return NULL;
}

/* No LVGL: the probe never builds a page, so this is never called. */
lv_obj_t *ui_shell_content_area(void) { return NULL; }
