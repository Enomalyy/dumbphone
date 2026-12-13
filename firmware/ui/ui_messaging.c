/*
 * ui_messaging.c — Messaging: the unified WhatsApp chat list (spec §2).
 *
 * The chat list is a PAGE reached from the main menu's MESSAGING category —
 * not HOME. Its strip is the device's chat GROUPS (stage 4a,
 * model/chat_groups.c), never one cell per chat: the catch-all cell ("All",
 * every chat), the named groups in their order, and Archived as an ordinary
 * cell. Selecting a cell fills the rows below with that cell's chats.
 * Owns: the page's menu_t + its contextual keymap, the strip's cell set, the
 * row PRESENTATION (text store, icons, "You:" prefixes), and the search box
 * (#29) that sits under the banner in the list renderer's header band. The
 * box is the shared ui_field (#34 P1b), not an editor of its own: same caret,
 * same T9/multi-tap, same ribbon; its binding is a live filter instead of a
 * send.
 * The data itself lives in the model layer (model/chat_model.c, spec
 * §16.4): the per-category slice builder resolves the target's chat source
 * into rows; this page maps each row to its menu_item_t. Exposes:
 * ui_messaging_build / ui_messaging_page / ui_messaging_keymap /
 * ui_messaging_cycle_cat / ui_messaging_cell_count / ui_messaging_unread_total
 * (ui_messaging.h). It also feeds HOME's UNREAD widget, which is the only
 * other reader of that total (issue #35 item 7). Must not touch: navigation
 * state, the screen stack, key routing — those live in ui_shell.c; appearance
 * in ui_theme.h + ui_menu.c.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"

#include "hal/hal_mem.h"   /* DP_BIG_BSS: the row pools live in PSRAM on the chip */
#include "model/chat_groups.h"   /* the strip's groups (stage 4a)                 */
#include "model/chat_model.h"
#include "model/store.h"      /* store_journal_row: a read row stays read */
#include "model/transport.h"  /* tr_mark_read: the backend sees it too    */
#include "model/contacts.h" /* the search also finds people (#29)             */
#include "model/search.h"   /* the one name matcher (#29, and #22's dial)     */
#include "ui_field.h"       /* the shared editor (#34 P1b) — the search box   */
#include "ui_theme.h"       /* UI_PANEL_W: the box spans the panel minus insets */
#include "ui_home.h"      /* ui_home_set_unread: the other reader of the total */
#include "ui_leaf.h"      /* ui_leaf_set_stub_title: the stub fallback      */
#include "ui_chat_view.h" /* ui_chatview_open: the conversation             */
#include "model/compose.h" /* Leg 3: the forward's send rides compose_send  */
#include "ui_shell.h"      /* ui_shell_push_screen: navigation              */
#include "ui_icons.h"
#include "ui_keymap.h"
#include "ui_menu.h"
#include "ui_messaging.h"
#include "ui_shell.h"       /* ui_shell_typing_sync — the strip shows the mode */
#include "ui_typing.h"      /* the phone's one T9 engine + base dictionary    */

#define CHAT_POOL_CAT   (UI_CHAT_MAX + 1)   /* slice size (ALL + New Chat) */

/* The strip is the chat GROUPS (stage 4a, model/chat_groups.c), not one cell
 * per chat: the model's catch-all ("All", the landing cell), the device's
 * named groups in their order, and the Archived cell — an ordinary cell that
 * reuses the chat model's archived count. The cells are resolved ONCE, at
 * build: the renderer creates one LVGL cell per category, so a group set that
 * changes later needs the page rebuilt (nothing on the device changes it yet;
 * 4b's importer will own that). A cell's label is its name plus the number of
 * chats it holds, so two folders are told apart at a glance; the renderer
 * ellipsizes a name too long for the cell rather than clipping it. */
static model_strip_cell_t g_cells[MENU_MAX_CATS];
static int g_cell_n;
static menu_cat_t g_group_cats[MENU_MAX_CATS];
static char g_group_names[MENU_MAX_CATS][UI_CHAT_NAME_LEN];

static const ui_chat_list_t *g_src;      /* the resolved snapshot (in g_list_scratch) */

/* Resolve the strip's cells from the model: the catch-all, the groups, then
 * Archived. Runs at build only (see the note above). */
static void build_cells(void)
{
    g_cell_n = model_groups_strip(g_src, g_cells, MENU_MAX_CATS);
    for (int i = 0; i < g_cell_n; i++) {
        snprintf(g_group_names[i], sizeof g_group_names[0], "%s %d",
                 g_cells[i].name, g_cells[i].count);
        g_group_cats[i] = (menu_cat_t){ g_group_names[i], NULL };
    }
}

/* The strip cell at `idx`, or NULL outside the built cells. */
static const model_strip_cell_t *cell_at(int idx)
{
    return (idx >= 0 && idx < g_cell_n) ? &g_cells[idx] : NULL;
}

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
static DP_BIG_BSS menu_item_t g_chat_items[CHAT_POOL_CAT];

/* The text slot behind each row (-1 = synthetic row: New Chat / Archived /
 * no data / contact hit). Filled alongside add_chat_item(). */
static DP_BIG_BSS int g_row_chat[CHAT_POOL_CAT];

/* The STABLE uid behind each chat row (F5a), or DP_CHAT_UID_NONE for a
 * synthetic row. This — not a position — is what opens the conversation:
 * the list re-sorts under the user's eyes and a position would go stale. */
static DP_BIG_BSS chat_uid_t g_row_uid[CHAT_POOL_CAT];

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
    .cats    = g_group_cats,
    .n_cats  = 0,   /* set at build time */
    .cat_style = CAT_STYLE_TEXT,
    .cat_sel = 0,
    .keys    = km_messaging,
};

/* How many rows are currently in the pool. */
static int g_chat_n;

/* Append one row, pointing at shared text slot `tidx` (-1 for synthetic
 * rows). Returns the row's index in the shared item pool, or -1 when the
 * pool is full (the source is capped anyway) — callers that restyle the
 * row they just added must check, or a full pool would repaint an
 * unrelated row. */
static int add_chat_item(const ui_chat_t *c, int tidx)
{
    int n = g_chat_n;
    if (n >= CHAT_POOL_CAT) {
        return -1;
    }
    int i = n++;
    menu_item_t *it = &g_chat_items[i];
    it->label  = g_chat_text[tidx].name;
    it->sub    = g_chat_text[tidx].prev;
    it->icon   = c ? (c->group ? I_USERS : I_USER) : I_ENVELOPE;
    it->meta   = g_chat_text[tidx].time;
    it->badge  = c ? (int)c->unread : 0;
    it->target = UI_SCREEN_NONE;   /* activation goes through the page's callback */
    g_row_chat[i] = (c && tidx < UI_CHAT_MAX) ? tidx : -1;
    g_row_uid[i] = c ? c->uid : DP_CHAT_UID_NONE;
    g_chat_n = n;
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
        g_src = &g_list_scratch;   /* the snapshot IS the live directory */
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
static void fill_chat_items(int cell_idx)
{
    g_chat_n = 0;

    /* The rows are the selected strip CELL's chats (stage 4a): the catch-all
     * cell is the whole list (the landing view never hides a chat), a named
     * group is its members only, and Archived is the chat model's archived
     * summary — the same rows the ARCHIVED category always built. The model
     * owns the slicing (model_chats_slice, spec §16.4) and the membership
     * rule (model_strip_cell_has); this page maps each row to its
     * menu_item_t — text store, icons, "You:" prefixes are presentation.
     *
     * With a query active (#29) only hits survive: a chat whose name
     * matches, and in ALL the contacts the query names (people, even
     * without a chat). Action and summary rows (New Chat, Archived) step
     * aside while filtering — a filter shows results. An empty slice gets
     * the honest "No matches" row. */
    const model_strip_cell_t *cell = cell_at(cell_idx);
    const bool group_only = cell && cell->kind == MODEL_STRIP_GROUP;
    model_chat_cat_t cat = (cell && cell->kind == MODEL_STRIP_ARCHIVED)
                               ? MODEL_CHAT_CAT_ARCHIVED
                               : MODEL_CHAT_CAT_ALL;

    int n = model_chats_slice(g_src, cat, g_rows_scratch, CHAT_POOL_CAT);
    for (int i = 0; i < n; i++) {
        switch (g_rows_scratch[i].kind) {
        case MODEL_CHAT_ROW_CHAT: {
            const ui_chat_t *ch = g_rows_scratch[i].chat;
            int tidx = (int)(ch - g_src->chats);   /* shared text slot */
            if (group_only &&
                !model_strip_cell_has(cell, model_group_of_chat(g_src, tidx))) {
                break;   /* another group's chat */
            }
            if (g_query_live && !model_search_match(ch->name, g_query)) {
                break;
            }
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
            add_chat_item(ch, tidx);
            break;
        }
        case MODEL_CHAT_ROW_NEW_CHAT:
            if (g_query_live || (cell && cell->kind != MODEL_STRIP_CATCHALL)) {
                break;   /* a new chat is not a member of a group */
            }
            snprintf(g_chat_text[SLOT_NEW_CHAT].name,
                     sizeof g_chat_text[0].name, "New Chat");
            add_chat_item(NULL, SLOT_NEW_CHAT);
            break;
        case MODEL_CHAT_ROW_ARCHIVED:
            if (g_query_live) {
                break;   /* a count summary is not a search hit */
            }
            /* F5a / decisions §34 R2: the demoted chats are ONE collapsed
             * row — "Older chats (N)". Opening the cell lists them; their
             * message data was never touched by the demotion. */
            snprintf(g_chat_text[SLOT_ARCHIVED].name,
                     sizeof g_chat_text[0].name, "Older chats");
            snprintf(g_chat_text[SLOT_ARCHIVED].prev,
                     sizeof g_chat_text[0].prev, "(%d)",
                     g_rows_scratch[i].archived_count);
            int at = add_chat_item(NULL, SLOT_ARCHIVED);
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
            int no_data = add_chat_item(NULL, SLOT_NO_DATA);
            if (no_data >= 0) {
                g_chat_items[no_data].icon = I_INBOX;
            }
            break;
        }
    }

    /* People the query names (issue #29: "search for people or for
     * chats"). Contact hits land only in the ALL slice. The row is honest
     * but inert — starting a chat is #25's flow — so its chat index stays
     * -1 and CENTER keeps today's placeholder. */
    if (g_query_live) {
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
            int at = add_chat_item(NULL, slot);
            if (at >= 0) {
                g_chat_items[at].icon = I_USER;
            }
        }
    }

    /* Nothing matched here: say so instead of an empty panel. */
    if (g_query_live && g_chat_n == 0) {
        snprintf(g_chat_text[SLOT_NO_MATCH].name,
                 sizeof g_chat_text[0].name, "No matches");
        text_copy_utf8(g_chat_text[SLOT_NO_MATCH].prev,
                       sizeof g_chat_text[0].prev, g_query);
        int at = add_chat_item(NULL, SLOT_NO_MATCH);
        if (at >= 0) {
            g_chat_items[at].icon = I_INBOX;
        }
    }

    g_chat_m.items   = g_chat_items;
    g_chat_m.n_items = (uint16_t)g_chat_n;   /* M22: was (uint8_t) — 300 chats
                                              * wrapped to 44. n_items is now
                                              * 16-bit; the renderer virtualizes
                                              * a scroll window over it. */
    g_chat_m.sel = 0;   /* a filter changes what the rows ARE */
}

/* Point the chat page at strip cell `cat`: the rows become that cell's
 * chats, the highlight moves (one code path for keys, swipes and taps).
 * Selection resets — a different cell is a different list. */
static void chat_set_cat(int cat)
{
    if (cat < 0) {
        cat = 0;
    }
    if (cat >= g_cell_n) {
        cat = g_cell_n > 0 ? g_cell_n - 1 : 0;
    }
    g_chat_m.cat_sel = (uint8_t)cat;
    fill_chat_items(cat);   /* the rows belong to the cell being selected */
    if (g_chat) {
        ui_list_set_category(g_chat, (uint8_t)cat);
    }
}

static void chat_cycle_cat(int dir)
{
    if (g_cell_n == 0) {
        return;
    }
    int c = (g_chat_m.cat_sel + dir + g_cell_n) % g_cell_n;
    chat_set_cat(c);
}

/* Horizontal swipe on the row area cycles the group strip (spec §1):
 * swipe left = next, swipe right = previous — the d-pad L/R equivalents. */
static void chat_gesture(list_page_t *p, int dir)
{
    (void)p;
    chat_cycle_cat(dir);
}

/* Tapping a strip cell selects it — the same state change the d-pad L/R
 * produces (§14.1: one code path, no second implementation). The rows below
 * become that group's chats. */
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

/* Re-filter the rows from the snapshot. The strip cell is kept — typing must
 * not yank the user elsewhere — but the selection restarts on the first hit
 * (the list it pointed into just changed). */
static void apply_search(void)
{
    if (!g_chat) {
        return;
    }
    chat_set_cat(ui_list_cat(g_chat));   /* refills that cell's rows */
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

/* UI-7: the box's height follows its contents — the ribbon opens while a
 * word is composed and collapses on a pill tap or a caret tap — and neither
 * gesture passes through a key path that would relayout. The change callback
 * (ui_field_view.c fires it whenever the measured height actually moved)
 * re-reserves the head band in the SAME frame, the wiring the compose row
 * uses (ui_compose.c on_field_change); without it the search row sat
 * ribbon-height above the list after every collapse. */
static void on_search_change(ui_field_t *f, void *user)
{
    (void)f;
    (void)user;
    search_layout();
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
    ui_field_set_change_cb(&g_search, on_search_change, NULL);
    ui_field_set_placeholder(&g_search, "Search");
    ui_field_set_focus(&g_search, false);   /* the list owns the pad first */
    ui_field_refresh(&g_search);
    search_layout();
}

/* The live search box — test seam, and any page that must measure it.
 * The box owns its height: its contents' (ribbon included). */
ui_field_t *ui_messaging_search_field(void)
{
    return &g_search;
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
    build_cells();        /* the strip's groups, from the model        */
    g_chat_m.n_cats = (uint8_t)g_cell_n;
    g_chat_m.cat_sel = 0;      /* land on the catch-all: every chat    */
    fill_chat_items(0);   /* slice that cell into the row pool         */
    g_chat = ui_list_build(parent, &g_chat_m);
    ui_list_set_gesture_cb(g_chat, chat_gesture);   /* swipes cycle the strip */
    ui_list_set_cat_cb(g_chat, chat_cat_tap);       /* tappable strip (§14.1)   */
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
    chat_cycle_cat(dir);   /* selects the cell AND its rows */
}

/* How many cells the strip has (fixed at build time). */
int ui_messaging_cell_count(void)
{
    return g_chat ? g_cell_n : 0;
}

/* Re-resolve the rows after the live store changed (a transport event was
 * applied). The current category is kept — a new message must not yank the
 * user back to ALL. */
/* Re-resolve the STRIP'S COUNTS after the live store changed — the cells
 * are built once (above) and their furniture can't grow, but their numbers
 * must never lag the store. Only the label TEXT changes; the cells, their
 * furniture and the banner are all left alone by the renderer, which
 * rewrites only the cells whose text actually changed. A group set that
 * changed (impossible on this device today) is left alone, never half-
 * re-typed. */
static void refresh_strip_labels(void)
{
    int n = model_groups_strip(g_src, g_cells, MENU_MAX_CATS);
    if (n != g_cell_n) {
        return;
    }
    for (int i = 0; i < n; i++) {
        snprintf(g_group_names[i], sizeof g_group_names[0], "%s %d",
                 g_cells[i].name, g_cells[i].count);
        g_group_cats[i].label = g_group_names[i];
    }
    ui_list_refresh_cats(g_chat);
}

void ui_messaging_refresh(void)
{
    if (!g_chat) {
        return;
    }
    /* N17: the position is not the identity — remember the SELECTED chat's
     * stable uid and re-select its row after the refill, so an incoming
     * message never yanks the selection (and the window) back to the top.
     * A synthetic row (New Chat / Archived / contact) has no uid and does
     * not survive a refill anyway: the selection restarts there. */
    chat_uid_t keep = DP_CHAT_UID_NONE;
    int sel = (int)ui_list_sel(g_chat);
    if (sel >= 0 && sel < g_chat_n) {
        keep = g_row_uid[sel];
    }
    resolve_source();
    refresh_strip_labels();
    apply_search();
    if (keep != DP_CHAT_UID_NONE) {
        for (int i = 0; i < g_chat_n; i++) {
            if (g_row_uid[i] == keep) {
                ui_list_select(g_chat, i);   /* re-windows around it */
                break;
            }
        }
    }
}

int ui_messaging_unread_total(void)
{
    return g_unread_total;
}

chat_uid_t ui_messaging_selected_chat(void)
{
    if (!g_chat) {
        return DP_CHAT_UID_NONE;
    }
    int row = ui_list_sel(g_chat);
    if (row < 0 || row >= g_chat_n) {
        return DP_CHAT_UID_NONE;
    }
    return g_row_uid[row];
}

/* ------------------------------------------------------------------ */
/* The self-contained page struct (ui_pages.h).                        */
/* ------------------------------------------------------------------ */

static lv_obj_t *chatlist_build(void)
{
    list_page_t *p = ui_messaging_build(ui_shell_content_area());
    return p ? ui_list_root(p) : NULL;
}

static menu_t *chatlist_menu(void)
{
    /* The page's menu_t is module-owned; the list renderer reads it at
     * build time. Nothing here rebuilds it. */
    return &g_chat_m;
}

static list_page_t *chatlist_list(void)
{
    return g_chat;
}

/* Open a chat conversation — the shared path for the row tap and CENTER.
 * F5a: the conversation is opened by the chat's STABLE uid; the directory's
 * recency re-sorts never invalidate it. */
static void chat_open_conversation(chat_uid_t uid, const char *name)
{
    if (name == NULL) {
        name = "";
    }
    /* Opening a chat reads it: clear the local unread count, and tell the
     * backend (fire-and-forget — tr_mark_read never blocks the UI task). */
    model_chat_clear_unread(uid);
    store_journal_row(uid);   /* a read badge stays read across a reboot */
    tr_mark_read(model_chat_id(uid));
    ui_shell_push_screen(UI_SCREEN_CONV);
    ui_chatview_open(uid, name);
}

/* ------------------------------------------------------------------ */
/* Leg 3: the forward picker. The chat view (LEFT in NAV / the OPTIONS   */
/* row) hands the list a text and the source chat, pushes this page,     */
/* and row activation becomes "send the text to the selected chat"      */
/* instead of "open it". BACK cancels: on_hide retires the mode, so a    */
/* cancelled forward never leaks into the next visit.                    */
/* ------------------------------------------------------------------ */

/* Eli #1.5: the forwarded text is the message's FULL body (up to the
 * store's spill ceiling), not the 256-byte display copy. */
static char g_fwd_text[DP_MSG_SPILL_MAX + 1];
static chat_uid_t g_fwd_src = DP_CHAT_UID_NONE;
static bool g_fwd_active = false;
/* Eli #5: the picker's banner — static so it outlives the mode. */
static const char k_fwd_banner[] = "Forward message";

void ui_messaging_forward_start(const char *text, chat_uid_t src_uid)
{
    snprintf(g_fwd_text, sizeof g_fwd_text, "%s", text ? text : "");
    g_fwd_src = src_uid;
    g_fwd_active = g_fwd_text[0] != '\0';
    /* Eli #5: while the picker is up, the banner reads "Forward message"
     * in place of the category name; the search band stays. */
    ui_list_banner_override(g_chat, g_fwd_active ? k_fwd_banner : NULL);
}

bool ui_messaging_forward_active(void)
{
    return g_fwd_active;
}

void ui_messaging_forward_cancel(void)
{
    g_fwd_active = false;
    g_fwd_src = DP_CHAT_UID_NONE;
    g_fwd_text[0] = '\0';
    ui_list_banner_override(g_chat, NULL);
}

static void chatlist_activate(void)
{
    /* Leg 3: in forward mode the row is the TARGET, not a door — send the
     * parked text there (never back into the source chat), retire the mode,
     * and land the reader in the thread they forwarded from. */
    if (g_fwd_active) {
        chat_uid_t uid = ui_messaging_selected_chat();
        char text[sizeof g_fwd_text];
        snprintf(text, sizeof text, "%s", g_fwd_text);
        bool ok = uid != DP_CHAT_UID_NONE && uid != g_fwd_src;
        ui_messaging_forward_cancel();
        if (ok) {
            char id[UI_MSG_ID_LEN];
            (void)compose_send(uid, text, id, sizeof id);
        }
        /* CONV is under the list on the stack: push_screen pops back to it
         * (its on_show lands the reader in NAV, per the two-tap rule). */
        ui_shell_push_screen(UI_SCREEN_CONV);
        return;
    }
    /* The selected chat row opens its CONVERSATION (spec §14.7): the model's
     * per-chat store was filled by the source when the list loaded. A
     * synthetic row (New Chat / Older chats) or a missing selection keeps the
     * old stub behaviour — an honest placeholder until those stages land. */
    chat_uid_t uid = ui_messaging_selected_chat();
    const char *name = ui_list_selected_label(g_chat);
    if (uid == DP_CHAT_UID_NONE || !name) {
        ui_shell_show_stub_title(name ? name : "");
        return;
    }
    chat_open_conversation(uid, name);
}

/* The search box's state belongs to the page, and a filter must never
 * outlive the screen: coming back to Messaging always starts on the whole
 * list with the keys on the rows (#29). */
static void chatlist_on_show(void)
{
    ui_messaging_clear_search();
    /* Eli #5: re-assert the picker banner if the forward was armed while
     * the page was hidden (forward_start can run before this show). */
    if (g_fwd_active) {
        ui_list_banner_override(g_chat, k_fwd_banner);
    }
}

/* Leg 3: leaving the page for ANY route ends the forward — a cancelled
 * one (BACK) must not leak into the next visit. */
static void chatlist_on_hide(void)
{
    ui_messaging_forward_cancel();
}

const ui_page_t ui_page_chatlist = {
    .name    = "chat",
    .screen  = UI_SCREEN_CHATLIST,
    .kind    = UI_PAGE_KIND_LIST,
    .build   = chatlist_build,
    .menu    = chatlist_menu,
    .list    = chatlist_list,
    .keymap  = ui_messaging_keymap,
    .activate = chatlist_activate,
    .cycle   = ui_messaging_cycle_cat,
    .options = ui_opts_chatlist,
    .on_show = chatlist_on_show,
    .on_hide = chatlist_on_hide,
    .key     = ui_messaging_key,
    .restyle = ui_messaging_restyle,
    .relayout = ui_messaging_relayout,
};
