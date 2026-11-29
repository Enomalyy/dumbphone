/*
 * ui_messaging.c — Messaging: the unified WhatsApp chat list (spec §2).
 *
 * The chat list is a PAGE reached from the main menu's MESSAGING category —
 * not HOME. Owns: the page's menu_t + its contextual keymap, the category
 * cycling, the row PRESENTATION (text store, icons, "You:" prefixes), and
 * the search box (#29) that sits under the banner in the list renderer's
 * header band. The box is the shared ui_field (#34 P1b), not an editor of
 * its own: same caret, same T9/multi-tap, same ribbon; its binding is a
 * live filter instead of a send.
 * The data itself lives in the model layer (model/chat_model.c, spec
 * §16.4): the per-category slice builder resolves the target's chat source
 * into rows; this page maps each row to its menu_item_t. Exposes:
 * ui_messaging_build / ui_messaging_page / ui_messaging_keymap /
 * ui_messaging_cycle_cat / ui_messaging_unread_total (ui_messaging.h). It
 * also feeds HOME's UNREAD widget, which is the only other reader of that
 * total (issue #35 item 7). Must not touch: navigation state, the screen
 * stack, key routing — those live in ui_shell.c; appearance in ui_theme.h +
 * ui_menu.c.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"

#include "hal/hal_mem.h"   /* DP_BIG_BSS: the row pools live in PSRAM on the chip */
#include "model/chat_model.h"
#include "model/contacts.h" /* the search also finds people (#29)             */
#include "model/search.h"   /* the one name matcher (#29, and #22's dial)     */
#include "ui_field.h"       /* the shared editor (#34 P1b) — the search box   */
#include "ui_theme.h"       /* UI_PANEL_W: the box spans the panel minus insets */
#include "ui_home.h"      /* ui_home_set_unread: the other reader of the total */
#include "ui_icons.h"
#include "ui_keymap.h"
#include "ui_menu.h"
#include "ui_messaging.h"
#include "ui_shell.h"       /* ui_shell_typing_sync — the strip shows the mode */
#include "ui_typing.h"      /* the phone's one T9 engine + base dictionary    */

#define CHAT_N_CATS     5
#define CHAT_POOL_CAT   (UI_CHAT_MAX + 1)   /* per-category slice size */

static const menu_cat_t g_chat_cats[] = {
    { "ALL",       I_INBOX   },
    { "FAMILY",    I_USERS   },
    { "UNREAD",    I_BOLT    },
    { "FAVORITES", I_HEART   },
    { "ARCHIVED",  I_ARCHIVE },
};

/* Shared row text store: one entry per chat, shared by every category
 * slice that contains it (no duplicated strings). After the chats come the
 * special rows (No chats / New Chat / Archived) and — for the search (#29) —
 * one slot per contact hit and one for the empty-search state. */
typedef struct {
    char name[64];
    char prev[136];
    char time[8];
} chat_text_t;

#define SLOT_NO_DATA      UI_CHAT_MAX
#define SLOT_NEW_CHAT     (UI_CHAT_MAX + 1)
#define SLOT_ARCHIVED     (UI_CHAT_MAX + 2)
#define SLOT_CONTACT(i)   (UI_CHAT_MAX + 3 + (i))
#define SLOT_NO_MATCH     (UI_CHAT_MAX + 3 + MODEL_CONTACTS_MAX)
#define N_TEXT_SLOTS      (UI_CHAT_MAX + 4 + MODEL_CONTACTS_MAX)

static DP_BIG_BSS chat_text_t g_chat_text[N_TEXT_SLOTS];
static DP_BIG_BSS menu_item_t g_chat_items[CHAT_N_CATS * CHAT_POOL_CAT];

static int chat_cat_off[CHAT_N_CATS];   /* pool offset per category  */
static int chat_cat_n[CHAT_N_CATS];     /* item count per category   */

/* The model chat index behind each row of each category (-1 = synthetic
 * row: New Chat / Archived / no data). Filled alongside add_chat_item(). */
static DP_BIG_BSS int g_row_chat[CHAT_N_CATS][CHAT_POOL_CAT];

/* Scratch for resolve_source()/fill_chat_items(): the snapshot this page
 * renders and one category's slice of it. File-static so the UI task's stack
 * does not carry them (issue #35 item 5). */
static DP_BIG_BSS ui_chat_list_t g_list_scratch;
static DP_BIG_BSS model_chat_row_t g_rows_scratch[CHAT_POOL_CAT];

/* The page this module owns. */
static list_page_t *g_chat;
static int g_unread_total = 0;   /* sum of unread, filled at build time */

/* The search box (#29): the shared field, its live query, and the snapshot
 * the rows are filtered from. The field is display-free state plus one view;
 * the filter runs on every keystroke against g_src, NOT a re-read of the
 * source (a JSON/relay read per key would be the wrong cost). */
#define SEARCH_INSET_X 8   /* box inset from the panel edges          */
#define SEARCH_GAP_Y   6   /* clearance between the box and the rows  */

static DP_BIG_BSS ui_field_t g_search;
static const ui_chat_list_t *g_src;      /* the resolved snapshot (in g_list_scratch) */
static char g_query[UI_FIELD_TEXT_MAX + T9_CAND_WORD + 2];
static bool g_query_live;                /* a non-empty query is filtering */

/* Messaging is a LIST page (spec §2): d-pad L/R cycles its category strip,
 * up/down moves the row selection, CENTER activates the selected row
 * (opening a conversation: later leg). No call/speed-dial actions here —
 * those live on HOME. */
static const keymap_t km_messaging = {
    .shoulder_l = ACT_OPEN_OPTIONS, /* options sidebar (spec §1)     */
    .shoulder_r = ACT_GO_BACK,     /* back to the menu — Messaging is a
                                    * page under the menu, not a root;
                                    * only HOME is root (Eli, 26/11)  */
    .center     = ACT_ACTIVATE,    /* open the selected chat          */
    .call       = ACT_NOOP,        /* CALL lives on HOME              */
    .end        = ACT_GOTO_HOME,   /* END returns to HOME from any page */
    .up         = ACT_MOVE_SEL_UP,
    .down       = ACT_MOVE_SEL_DOWN,
    .left       = ACT_CYCLE_CAT_PREV,   /* previous chat category     */
    .right      = ACT_CYCLE_CAT_NEXT,   /* next chat category         */
    .t9         = { ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP,
                    ACT_NOOP, ACT_NOOP, ACT_NOOP, ACT_NOOP,
                    ACT_NOOP, ACT_NOOP, ACT_NOOP },
};   /* T9 is unbound on this page. */

/* The chat list page: strip populated, items repointed on cycle. */
static menu_t g_chat_m = {
    .title   = "CHATS",
    .items   = NULL,      /* set by fill_chat_items()             */
    .n_items = 0,
    .sel     = 0,
    .cats    = g_chat_cats,
    .n_cats  = CHAT_N_CATS,
    .cat_sel = 0,
    .keys    = km_messaging,
};

/* Append one row to category `cat`'s slice, pointing at shared text slot
 * `tidx`. Returns the row's index in the shared item pool, or -1 when the
 * slice is full (the source is capped anyway) — callers that restyle the
 * row they just added must check, or a full slice would repaint an
 * unrelated row. */
static int add_chat_item(int cat, const ui_chat_t *c, int tidx)
{
    if (chat_cat_n[cat] >= CHAT_POOL_CAT) {
        return -1;
    }
    int i = chat_cat_off[cat] + chat_cat_n[cat]++;
    menu_item_t *it = &g_chat_items[i];
    it->label  = g_chat_text[tidx].name;
    it->sub    = g_chat_text[tidx].prev;
    it->icon   = c ? (c->group ? I_USERS : I_USER) : I_ENVELOPE;
    it->meta   = g_chat_text[tidx].time;
    it->badge  = c ? (int)c->unread : 0;
    it->target = PAGE_NONE;   /* activation goes through the page's callback */
    g_row_chat[cat][i - chat_cat_off[cat]] = (c && tidx < UI_CHAT_MAX) ? tidx : -1;
    return i;
}

/* Resolve the chat source once and keep the snapshot for the filter. The
 * LIVE store — fed by the transport seam through model/sync.c (spec §9) —
 * takes priority; the JSON source is the fallback for a run with no
 * transport data. A NULL snapshot means no data: the renderer shows its
 * honest empty state.
 *
 * The buffer is file-static, not a local (issue #35 item 5): a snapshot put
 * ~2 KB on the UI task's stack, and only that task ever runs this. Reading
 * the source costs a file/relay read, so the live filter does NOT call this:
 * it re-slices the snapshot (fill_chat_items) on every keystroke. */
static void resolve_source(void)
{
    g_src = NULL;
    if (model_chats_snapshot(&g_list_scratch) == 0) {
        g_src = &g_list_scratch;
    } else if (ui_chat_source_load(&g_list_scratch) == 0) {
        g_src = &g_list_scratch;
    }
    g_unread_total = model_chats_unread_total(g_src);   /* for HOME widget */
    /* Push it: HOME built its card from this value once and has no other
     * way to hear about a live message (issue #35 item 7). */
    ui_home_set_unread(g_unread_total);
}

/* Copy `src` into `dst` without ever splitting a UTF-8 sequence (the search
 * echoes the query into a row's second line, and a query can be longer than
 * the column). */
static void text_copy_utf8(char *dst, size_t cap, const char *src)
{
    if (!cap) {
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Does a chat already carry this name? The search must not list a contact
 * twice when their conversation is right there (#29). */
static bool a_chat_has_name(const char *name)
{
    if (!g_src) {
        return false;
    }
    for (int i = 0; i < g_src->count; i++) {
        if (g_src->chats[i].name[0] && strcmp(g_src->chats[i].name, name) == 0) {
            return true;
        }
    }
    return false;
}

/* Resolve the snapshot into per-category item slices, filtered by the live
 * query. The MODEL owns the slicing (model_chats_slice, spec §16.4): ALL
 * gets every chat plus a trailing New Chat row; ARCHIVED is one summary row;
 * no data is one honest row. This page maps each row to its menu_item_t —
 * the text store, icons and "You:" prefixes are presentation and stay here.
 *
 * With a query active (#29) only hits survive: a chat whose name matches,
 * and in ALL the contacts the query names (people, even without a chat).
 * Action and summary rows (New Chat, Archived) step aside while filtering —
 * a filter shows results. A category with no hit gets the honest "No
 * matches" row, which is the issue's second acceptance frame. */
static void fill_chat_items(void)
{
    memset(g_chat_items, 0, sizeof g_chat_items);
    for (int c = 0; c < CHAT_N_CATS; c++) {
        chat_cat_off[c] = 0;
        chat_cat_n[c] = 0;
    }

    /* Categories are filled in order, each at the running offset — the
     * slices must not overlap in the shared item pool. */
    int off = 0;
    for (int c = 0; c < CHAT_N_CATS; c++) {
        int n = model_chats_slice(g_src, (model_chat_cat_t)c, g_rows_scratch,
                                  CHAT_POOL_CAT);
        chat_cat_off[c] = off;
        for (int i = 0; i < n; i++) {
            switch (g_rows_scratch[i].kind) {
            case MODEL_CHAT_ROW_CHAT: {
                const ui_chat_t *ch = g_rows_scratch[i].chat;
                if (g_query_live && !model_search_match(ch->name, g_query)) {
                    break;
                }
                int tidx = (int)(ch - g_src->chats);   /* shared text slot */
                snprintf(g_chat_text[tidx].name, sizeof g_chat_text[0].name,
                         "%s", ch->name);
                if (ch->mine && ch->last[0]) {
                    snprintf(g_chat_text[tidx].prev,
                             sizeof g_chat_text[0].prev, "You: %s", ch->last);
                } else {
                    snprintf(g_chat_text[tidx].prev,
                             sizeof g_chat_text[0].prev, "%s", ch->last);
                }
                snprintf(g_chat_text[tidx].time, sizeof g_chat_text[0].time,
                         "%s", ch->time);
                add_chat_item(c, ch, tidx);
                break;
            }
            case MODEL_CHAT_ROW_NEW_CHAT:
                if (g_query_live) {
                    break;
                }
                snprintf(g_chat_text[SLOT_NEW_CHAT].name,
                         sizeof g_chat_text[0].name, "New Chat");
                add_chat_item(c, NULL, SLOT_NEW_CHAT);
                break;
            case MODEL_CHAT_ROW_ARCHIVED:
                if (g_query_live) {
                    break;   /* a count summary is not a search hit */
                }
                snprintf(g_chat_text[SLOT_ARCHIVED].name,
                         sizeof g_chat_text[0].name, "Archived");
                snprintf(g_chat_text[SLOT_ARCHIVED].prev,
                         sizeof g_chat_text[0].prev, "%d chats",
                         g_rows_scratch[i].archived_count);
                int at = add_chat_item(c, NULL, SLOT_ARCHIVED);
                if (at >= 0) {
                    g_chat_items[at].icon = I_ARCHIVE;
                }
                break;
            case MODEL_CHAT_ROW_NO_DATA:
            default:
                /* The source itself is missing: always the honest row. */
                snprintf(g_chat_text[SLOT_NO_DATA].name,
                         sizeof g_chat_text[0].name, "No chats");
                snprintf(g_chat_text[SLOT_NO_DATA].prev,
                         sizeof g_chat_text[0].prev, "source unavailable");
                int no_data = add_chat_item(c, NULL, SLOT_NO_DATA);
                if (no_data >= 0) {
                    g_chat_items[no_data].icon = I_INBOX;
                }
                break;
            }
        }

        /* People the query names (issue #29: "search for people or for
         * chats"). ALL is the union list, so contact hits land only there;
         * a contact whose name is already a chat row is not repeated. The
         * row is honest but inert — starting a chat is #25's flow — so its
         * chat index stays -1 and CENTER keeps today's placeholder. */
        if (g_query_live && c == MODEL_CHAT_CAT_ALL) {
            for (int ci = 0; ci < model_contacts_count(); ci++) {
                const char *nm = model_contact_name(ci);
                if (!nm[0] || !model_search_match(nm, g_query)) {
                    continue;
                }
                if (a_chat_has_name(nm)) {
                    continue;
                }
                int slot = SLOT_CONTACT(ci);
                snprintf(g_chat_text[slot].name, sizeof g_chat_text[0].name,
                         "%s", nm);
                snprintf(g_chat_text[slot].prev, sizeof g_chat_text[0].prev,
                         "%s", "Contact");
                snprintf(g_chat_text[slot].time, sizeof g_chat_text[0].time,
                         "%s", model_contact_number(ci));
                int at = add_chat_item(c, NULL, slot);
                if (at >= 0) {
                    g_chat_items[at].icon = I_USER;
                }
            }
        }

        /* Nothing matched here: say so instead of an empty panel. */
        if (g_query_live && chat_cat_n[c] == 0) {
            snprintf(g_chat_text[SLOT_NO_MATCH].name,
                     sizeof g_chat_text[0].name, "No matches");
            text_copy_utf8(g_chat_text[SLOT_NO_MATCH].prev,
                           sizeof g_chat_text[0].prev, g_query);
            int at = add_chat_item(c, NULL, SLOT_NO_MATCH);
            if (at >= 0) {
                g_chat_items[at].icon = I_INBOX;
            }
        }

        off += chat_cat_n[c];
    }

    /* Point the page at ALL (the default category) before it is built. */
    g_chat_m.items   = &g_chat_items[chat_cat_off[0]];
    g_chat_m.n_items = (uint8_t)chat_cat_n[0];
    g_chat_m.sel     = 0;
}

/* Point the chat list at category `cat`: repoint its item slice, reset the
 * selection, then refresh the strip + rows (same as the main menu). */
static void chat_set_cat(int cat)
{
    if (cat < 0) {
        cat = 0;
    }
    if (cat >= CHAT_N_CATS) {
        cat = CHAT_N_CATS - 1;
    }
    g_chat_m.items   = &g_chat_items[chat_cat_off[cat]];
    g_chat_m.n_items = (uint8_t)chat_cat_n[cat];
    g_chat_m.sel     = 0;
    ui_list_set_category(g_chat, (uint8_t)cat);
}

static void chat_cycle_cat(int dir)
{
    int c = (g_chat_m.cat_sel + dir + CHAT_N_CATS) % CHAT_N_CATS;
    chat_set_cat(c);
}

/* Horizontal swipe on the row area cycles the category strip (spec §1):
 * swipe left = next, swipe right = previous — the d-pad L/R equivalents. */
static void chat_gesture(list_page_t *p, int dir)
{
    (void)p;
    chat_cycle_cat(dir);
}

/* The strip's tap callback (spec §14.1): the tapped cell's index goes to the
 * same setter the d-pad cycle drives — one behaviour, no second path. */
static void chat_cat_tap(list_page_t *p, int idx)
{
    (void)p;
    chat_set_cat(idx);
}


/* ------------------------------------------------------------------ */
/* The search box (#29)                                                */
/* ------------------------------------------------------------------ */

/* What the box shows IS the query — committed text plus the word still
 * being composed — so the filter runs as the user types, not only when a
 * T9 candidate is accepted. Trimming matters: every committed word carries
 * its auto-space. */
static void sync_strip(void)
{
    ui_shell_typing_sync(&g_search);
}

static void search_query_sync(void)
{
    snprintf(g_query, sizeof g_query, "%s%s",
             ui_field_text(&g_search), ui_field_word(&g_search));

    char *q = g_query;
    while (*q == ' ') {
        q++;
    }
    if (q != g_query) {
        memmove(g_query, q, strlen(q) + 1);
    }
    size_t n = strlen(g_query);
    while (n > 0 && g_query[n - 1] == ' ') {
        g_query[--n] = '\0';
    }
    g_query_live = g_query[0] != '\0';
}

/* Re-filter the rows from the snapshot. The category is kept — typing must
 * not yank the user back to ALL — but the selection restarts on the first
 * hit (the list it pointed into just changed). */
static void apply_search(void)
{
    if (!g_chat) {
        return;
    }
    uint8_t cat = ui_list_cat(g_chat);
    fill_chat_items();
    chat_set_cat(cat);
}

/* Reserve exactly the band the box needs: the line alone normally, the line
 * plus the ribbon while a T9 word is being composed. The rows take the rest
 * of the panel — the issue's panel budget, with no fonts shrunk. */
static void search_layout(void)
{
    if (!g_chat || !g_search.root) {
        return;
    }
    ui_field_move(&g_search, SEARCH_INSET_X, ui_list_head_y(g_chat));
    ui_list_set_head_h(g_chat, ui_field_height(&g_search) + SEARCH_GAP_Y);
}

/* A tap on the line focuses the box — the finger's way in, the same state a
 * typing key produces (#29: touch and keys are equal citizens). */
static void on_search_tap(ui_field_t *f, void *user)
{
    (void)user;
    if (ui_field_focused(f)) {
        return;
    }
    ui_field_set_focus(f, true);
    ui_field_refresh(f);
    search_layout();
    sync_strip();
}

static void build_search(void)
{
    /* The phone's one engine (ui_typing): a word learned in the lab page is
     * a candidate here, and the language choice is shared. */
    ui_field_init(&g_search, ui_typing_engine(), ui_typing_dict());
    ui_field_set_picker_enabled(&g_search, true);   /* #48 picker (free) */
    ui_field_build(&g_search, ui_list_root(g_chat), SEARCH_INSET_X,
                   ui_list_head_y(g_chat), UI_PANEL_W - 2 * SEARCH_INSET_X);
    ui_field_set_tap_cb(&g_search, on_search_tap, NULL);
    ui_field_set_placeholder(&g_search, "Search");
    ui_field_set_focus(&g_search, false);   /* the list owns the pad first */
    ui_field_refresh(&g_search);
    search_layout();
}

/* Digit keys type; * and # are the field's modifiers. Everything else is
 * the page's or the shell's (the field says so itself). */
static bool key_types(hal_key_t key)
{
    if (key >= HAL_KEY_DIGIT_0 && key <= HAL_KEY_DIGIT_9) {
        return true;
    }
    return key == HAL_KEY_STAR || key == HAL_KEY_HASH;
}

static bool search_has_text(void)
{
    return ui_field_text(&g_search)[0] != '\0' || ui_field_word(&g_search)[0] != '\0';
}

bool ui_messaging_key(hal_key_t key, uint32_t held_ms, uint32_t now_ms)
{
    if (!g_search.root) {
        return false;
    }

    /* The D-pad stays the list's even while typing (#29): UP/DOWN move the
     * row selection, always. */
    if (key == HAL_KEY_UP || key == HAL_KEY_DOWN) {
        return false;
    }

    if (!ui_field_focused(&g_search)) {
        /* Typing is the keypad's way in; OK keeps opening the selected chat
         * and BACK keeps leaving the page. `0` is the exception (#42, Eli
         * 10:09): while the box is NOT focused, `0` is not a space yet, so it
         * belongs to the shell's quick-actions trigger and is handed back.
         * Once the box has focus, `0` types a space as usual. */
        if (!key_types(key) || key == HAL_KEY_DIGIT_0) {
            return false;
        }
        ui_field_set_focus(&g_search, true);
        ui_field_refresh(&g_search);
        search_layout();
        sync_strip();
    } else if ((key == HAL_KEY_LEFT || key == HAL_KEY_RIGHT) &&
               ui_field_ndigits(&g_search) == 0) {
        return false;   /* nothing composing: L/R still cycle categories */
    } else if (key == HAL_KEY_OK && ui_field_word(&g_search)[0] == '\0') {
        return false;   /* nothing to accept: OK opens the selected chat */
    } else if (key == HAL_KEY_BACK && !search_has_text()) {
        /* An empty box: BACK leaves the box first (the next one leaves the
         * page). */
        ui_field_set_focus(&g_search, false);
        ui_field_refresh(&g_search);
        search_layout();
        sync_strip();
        return true;
    }

    if (!ui_field_key(&g_search, key, held_ms, now_ms)) {
        return false;
    }
    ui_field_refresh(&g_search);   /* the key handler is display-free */
    search_layout();               /* the ribbon trades rows for itself */
    search_query_sync();
    apply_search();
    sync_strip();
    return true;
}

void ui_messaging_clear_search(void)
{
    if (!g_search.root || (!search_has_text() && !ui_field_focused(&g_search))) {
        return;   /* nothing filtered: leave the list exactly as it was */
    }
    ui_field_clear(&g_search);
    ui_field_set_focus(&g_search, false);
    ui_field_refresh(&g_search);
    search_layout();
    search_query_sync();
    apply_search();
    sync_strip();
}

bool ui_messaging_search_active(void)
{
    return g_query_live;
}

const char *ui_messaging_query(void)
{
    return g_query;
}

void ui_messaging_restyle(void)
{
    if (!g_search.root) {
        return;
    }
    ui_field_restyle(&g_search);
    search_layout();   /* a HEADERS size change moves the band's top edge */
}

void ui_messaging_relayout(void)
{
    if (!g_chat) {
        return;
    }
    search_layout();
    ui_field_relayout(&g_search);
}

list_page_t *ui_messaging_build(lv_obj_t *parent)
{
    resolve_source();     /* read the chat source once                 */
    fill_chat_items();    /* slice it into the category pools          */
    g_chat = ui_list_build(parent, &g_chat_m);
    ui_list_set_gesture_cb(g_chat, chat_gesture);   /* swipes cycle cats */
    ui_list_set_cat_cb(g_chat, chat_cat_tap);       /* tappable strip (§14.1) */
    build_search();       /* the box reserves its band under the banner */
    return g_chat;
}

list_page_t *ui_messaging_page(void)
{
    return g_chat;
}

const keymap_t *ui_messaging_keymap(void)
{
    return &km_messaging;
}

void ui_messaging_cycle_cat(int dir)
{
    chat_cycle_cat(dir);
}

/* Re-resolve the rows after the live store changed (a transport event was
 * applied). The current category is kept — a new message must not yank the
 * user back to ALL. */
void ui_messaging_refresh(void)
{
    if (!g_chat) {
        return;
    }
    resolve_source();
    apply_search();
}

int ui_messaging_unread_total(void)
{
    return g_unread_total;
}

int ui_messaging_selected_chat(void)
{
    if (!g_chat) {
        return -1;
    }
    int cat = ui_list_cat(g_chat);
    int row = ui_list_sel(g_chat);
    if (cat >= CHAT_N_CATS || row >= CHAT_POOL_CAT) {
        return -1;
    }
    return g_row_chat[cat][row];
}
