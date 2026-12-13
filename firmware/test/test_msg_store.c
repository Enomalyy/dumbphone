/* test_msg_store.c — store / messages / msg_store / sync / chat_dir and the
 * model-layer tests (chat groups, settings, sms_pdu). Split from
 * test_host.c by subsystem (local track); shared declarations live in
 * test_host_internal.h. Pure code-move. */
#include "test_host_internal.h"

/* ------------------------------------------------------------------ */
/* model_chats_slice — the per-category slice builder (spec §16.4).   */
/* The UI's chat list reads its rows from here; these checks pin the  */
/* contract: order, membership, caps, synthetic rows, empty state.    */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* model/chat_groups — the chat list's strip groups (stage 4a).        */
/* The strip is the device's chat GROUPS, not one cell per chat: the   */
/* catch-all, the named groups in order, and Archived as an ordinary   */
/* cell. These checks pin the table, the assignments (by id or name),  */
/* the strip's cell count and counts, and the store round-trip.        */
/* ------------------------------------------------------------------ */

void test_chat_groups(void)
{
    model_groups_reset();
    CHECK(model_groups_count() == 0, "groups: a fresh table is empty");

    int family = model_groups_add("Family");
    int work   = model_groups_add("Work");
    CHECK(family == 0 && work == 1, "groups: added in their stored order");
    CHECK(strcmp(model_group_name(0), "Family") == 0, "groups: name stored");
    CHECK(model_groups_add("Family") == family && model_groups_count() == 2,
          "groups: a repeated name is idempotent");
    CHECK(model_groups_add("") == -1, "groups: an empty name is refused");
    for (int i = model_groups_count(); i < MODEL_GROUPS_MAX; i++) {
        char filler[16];
        snprintf(filler, sizeof filler, "fill%d", i);
        CHECK(model_groups_add(filler) == i, "groups: filled to the cap");
    }
    CHECK(model_groups_add("one too many") == -1, "groups: the table is capped");

    /* A snapshot: two Family chats, one Work chat, two unfiled, one of them
     * SMS (the strip's groups must cover SMS chats too — stage 4's point). */
    ui_chat_list_t list;
    memset(&list, 0, sizeof list);
    snprintf(list.chats[0].name, sizeof list.chats[0].name, "Family");
    list.chats[0].unread = 3;
    snprintf(list.chats[1].name, sizeof list.chats[1].name, "Grandma");
    snprintf(list.chats[2].name, sizeof list.chats[2].name, "Dad");
    list.chats[2].unread = 2;
    snprintf(list.chats[3].name, sizeof list.chats[3].name, "Riley");
    snprintf(list.chats[4].name, sizeof list.chats[4].name, "Dentist");
    list.count = 5;
    list.archived_count = 4;

    model_groups_reset();
    family = model_groups_add("Family");
    work   = model_groups_add("Work");
    CHECK(model_group_assign(NULL, "Family", family), "groups: assign by name");
    CHECK(model_group_assign(NULL, "Grandma", family), "groups: a second member");
    CHECK(model_group_assign(NULL, "Dad", family),
          "groups: an SMS chat joins a group");
    CHECK(model_group_assign(NULL, "Riley", work), "groups: assign to Work");
    CHECK(model_group_of(NULL, "Family") == family, "groups: lookup by name");
    CHECK(model_group_of("", "Dentist") == -1, "groups: an unassigned chat is -1");
    CHECK(!model_group_assign(NULL, "Nobody", model_groups_count()),
          "groups: an out-of-range group is refused");

    /* The strip: catch-all first (the whole list — the landing view never
     * hides a chat), then the groups in order, then Archived. */
    model_strip_cell_t cells[MENU_MAX_CATS];
    int n = model_groups_strip(&list, cells, MENU_MAX_CATS);
    CHECK(n == 4, "strip: catch-all + 2 groups + Archived");
    CHECK(cells[0].kind == MODEL_STRIP_CATCHALL && strcmp(cells[0].name, "All") == 0,
          "strip: cell 0 is the catch-all");
    CHECK(cells[0].count == 5, "strip: the catch-all holds every chat");
    CHECK(cells[1].kind == MODEL_STRIP_GROUP &&
          strcmp(cells[1].name, "Family") == 0 && cells[1].count == 3,
          "strip: the Family cell counts its 3 assigned chats");
    CHECK(cells[1].unread == 5, "strip: a cell carries its chats' unread");
    CHECK(cells[2].kind == MODEL_STRIP_GROUP && cells[2].count == 1,
          "strip: the Work cell counts its 1 chat");
    CHECK(cells[3].kind == MODEL_STRIP_ARCHIVED && cells[3].count == 4,
          "strip: Archived is its own cell, carrying the archived count");

    /* Membership: a chat belongs to its own group only; the catch-all
     * keeps every chat; the Archived cell holds none of the snapshot's. */
    CHECK(model_group_of_chat(&list, 0) == family,
          "strip: chat 0 resolves to Family");
    CHECK(model_strip_cell_has(&cells[1], model_group_of_chat(&list, 0)),
          "strip: an assigned chat appears under its group");
    CHECK(!model_strip_cell_has(&cells[2], model_group_of_chat(&list, 0)),
          "strip: it does not appear under another group");
    CHECK(!model_strip_cell_has(&cells[1], model_group_of_chat(&list, 4)),
          "strip: an unassigned chat is in no named group");
    CHECK(model_strip_cell_has(&cells[0], model_group_of_chat(&list, 4)),
          "strip: but the catch-all still shows it");
    CHECK(!model_strip_cell_has(&cells[3], model_group_of_chat(&list, 0)),
          "strip: the Archived cell holds no snapshot chat");

    /* A live snapshot: the chat's ID is its key (the UI resolves a live
     * snapshot's chats by id; a name-keyed assignment is still found by
     * name, which is how a source without ids — the JSON fixture — works). */
    model_group_assign("1203630000000000@g.us", "Book Club", work);
    CHECK(model_group_of("1203630000000000@g.us", "") == work,
          "groups: an id-keyed assignment resolves by id");
    model_group_assign(NULL, "Book Club", work);
    CHECK(model_group_of("", "Book Club") == work,
          "groups: a name-keyed assignment resolves by name");

    /* Clearing an assignment (persistently) works both ways. */
    CHECK(model_group_assign(NULL, "Riley", -1), "groups: clearing is accepted");
    CHECK(model_group_of(NULL, "Riley") == -1, "groups: the chat is unassigned");
    CHECK(model_group_assign(NULL, "Riley", -1), "groups: clearing twice is harmless");

    /* The store: names, order and both kinds of key survive a wipe, and a
     * UTF-8 name is never split by the clamp. */
    model_groups_reset();
    model_groups_add("Family");
    char heb[64] = "";
    for (int i = 0; i < 20; i++) {          /* 20 x U+05D0 = 40 bytes */
        strcat(heb, "\xd7\x90");
    }
    int heb_g = model_groups_add(heb);
    CHECK(strlen(model_group_name(heb_g)) == MODEL_GROUP_NAME_LEN,
          "groups: a long UTF-8 name is clamped to the cap");
    CHECK((unsigned char)model_group_name(heb_g)[MODEL_GROUP_NAME_LEN - 2] == 0xD7 &&
          (unsigned char)model_group_name(heb_g)[MODEL_GROUP_NAME_LEN - 1] == 0x90,
          "groups: the clamp keeps whole UTF-8 sequences");
    model_group_assign(NULL, "Family", 0);
    model_group_assign("1203630000000000@g.us", NULL, 1);
    CHECK(model_groups_save() == 0, "groups: save ok");
    model_groups_reset();
    CHECK(model_groups_count() == 0, "groups: reset cleared the table");
    CHECK(model_groups_load() == 0, "groups: load ok");
    CHECK(model_groups_count() == 2, "groups: both groups came back");
    CHECK(strcmp(model_group_name(0), "Family") == 0, "groups: order kept");
    CHECK(model_group_of(NULL, "Family") == 0, "groups: a name key round-tripped");
    CHECK(model_group_of("1203630000000000@g.us", NULL) == 1,
          "groups: an id key round-tripped");

    model_group_assign(NULL, "Family", -1);
    CHECK(model_groups_save() == 0, "groups: save after clearing");
    model_groups_reset();
    model_groups_load();
    CHECK(model_group_of(NULL, "Family") == -1, "groups: the clear round-tripped");

    /* An empty store reads back as an empty table, not garbage. */
    model_groups_reset();
    CHECK(model_groups_strip(NULL, cells, MENU_MAX_CATS) == 1,
          "strip: no data still gets the catch-all cell");
    CHECK(cells[0].count == 0 && strcmp(cells[0].name, "All") == 0,
          "strip: the empty cell is honest");
}

/* Stage 4b mask API: set/get/round-trip + a sync-fed TR_EV_CHAT carrying
 * a mask. Synthetic JIDs only. */
void test_group_mask_seam(void)
{
    model_groups_reset();
    sync_reset();
    model_chats_live_reset();
    model_messages_reset();

    /* The round-trip: set, read back. */
    CHECK(model_group_set_mask("1@c.us", 3) == 0, "mask: set 0x3 -> 0");
    CHECK(model_group_mask("1@c.us") == 3, "mask: read back 0x3");

    /* Unknown chats answer 0; an empty key refuses honestly. */
    CHECK(model_group_mask("444@c.us") == 0, "mask: unknown chat is 0");
    CHECK(model_group_set_mask("", 3) < 0, "mask: empty key refused");
    CHECK(model_group_set_mask(NULL, 3) < 0, "mask: NULL key refused");

    /* A second chat is unaffected. */
    CHECK(model_group_set_mask("444@c.us", 5) == 0, "mask: second chat set");
    CHECK(model_group_mask("1@c.us") == 3, "mask: the first chat is unaffected");
    CHECK(model_group_mask("444@c.us") == 5, "mask: the second chat reads back");

    /* Full table (all 6 bits) and full clear. */
    CHECK(model_group_set_mask("1@c.us", 0x3F) == 0, "mask: set full");
    CHECK(model_group_mask("1@c.us") == 0x3F, "mask: read back full");
    CHECK(model_group_set_mask("1@c.us", 0) == 0, "mask: clear -> 0");
    CHECK(model_group_mask("1@c.us") == 0, "mask: read back cleared");

    /* Bits past the 6-bit cap are dropped, not stored. */
    CHECK(model_group_set_mask("9@g.us", 0xFF) == 0, "mask: set 0xFF");
    CHECK(model_group_mask("9@g.us") == 0x3F, "mask: capped to 6 bits");

    /* The single-group API stays consistent: low-set-bit, and replace. */
    CHECK(model_groups_add("G0") == 0, "mask: seed group 0");
    CHECK(model_groups_add("G1") == 1, "mask: seed group 1");
    CHECK(model_groups_add("G2") == 2, "mask: seed group 2");
    CHECK(model_group_assign("9@g.us", NULL, 2), "mask: single-group assign");
    CHECK(model_group_of("9@g.us", NULL) == 2, "mask: single-group view");
    CHECK(model_group_mask("9@g.us") == 0x04, "mask: assign replaced the mask");

    /* A TR_EV_CHAT carrying a mask applies through sync. */
    sync_reset();
    model_chats_live_reset();
    model_messages_reset();
    model_groups_reset();
    tr_event_t ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = TR_EV_CHAT;
    snprintf(ev.chat_id, sizeof ev.chat_id, "444@c.us");
    snprintf(ev.name, sizeof ev.name, "Sam");
    ev.gm = 3;
    sync_apply(&ev);
    CHECK(model_group_mask("444@c.us") == 3, "mask: sync applies ev->gm");

    /* Unset (gm=-1) must not apply anything. */
    model_groups_reset();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    ev.gm = -1;
    ev.name[0] = '\0';
    ev.last[0] = '\0';
    ev.time[0] = '\0';
    sync_apply(&ev);
    CHECK(model_group_mask("444@c.us") == 0, "mask: gm=-1 leaves the mask alone");

    /* A mask-only event (the server's group confirmation) applies the mask
     * for a chat ALREADY in the list — and is skipped for an unknown one. */
    model_groups_reset();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    tr_event_t m;
    memset(&m, 0, sizeof m);
    m.kind = TR_EV_CHAT;
    snprintf(m.chat_id, sizeof m.chat_id, "123@c.us");
    m.gm = 1;
    sync_apply(&m);
    CHECK(model_group_mask("123@c.us") == 0,
          "mask: mask-only event for an unknown chat is skipped");
    /* Put the chat in the list with its own snapshot, then re-apply. */
    tr_event_t snap;
    memset(&snap, 0, sizeof snap);
    snap.kind = TR_EV_CHAT;
    snprintf(snap.chat_id, sizeof snap.chat_id, "123@c.us");
    snprintf(snap.name, sizeof snap.name, "Sam");
    snap.gm = -1;
    sync_apply(&snap);
    CHECK(model_group_mask("123@c.us") == 0, "mask: snapshot with gm=-1 adds nothing");
    (void)sync_take_dirty();   /* consume the snapshot's dirty */
    sync_apply(&m);
    CHECK(model_group_mask("123@c.us") == 1, "mask: mask-only event applies to a known chat");
    CHECK(sync_take_dirty(), "mask: mask-only event marks dirty");
    /* And the row itself was not rewritten by the mask-only event. */
    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 1 &&
          strcmp(list.chats[0].name, "Sam") == 0,
          "mask: mask-only event leaves the row alone");

    model_groups_reset();
    sync_reset();
    model_chats_live_reset();
    model_messages_reset();
}

void test_model_chats(void)
{
    ui_chat_list_t list = {
        .count = 4,
        .archived_count = 5,
        .chats = {
            [0] = { .name = "A", .unread = 2, .family = true },
            [1] = { .name = "B", .favorite = true },
            [2] = { .name = "C", .unread = 1, .family = true,
                    .favorite = true },
            [3] = { .name = "D" },
        },
    };

    model_chat_row_t rows[UI_CHAT_MAX + 2];

    /* ALL: every chat in order, then the trailing New Chat row. */
    int n = model_chats_slice(&list, MODEL_CHAT_CAT_ALL, rows, UI_CHAT_MAX + 2);
    CHECK(n == 5, "slice ALL: 4 chats + New Chat");
    CHECK(rows[0].kind == MODEL_CHAT_ROW_CHAT && rows[0].chat == &list.chats[0],
          "slice ALL: row 0 is chat A");
    CHECK(rows[3].kind == MODEL_CHAT_ROW_CHAT && rows[3].chat == &list.chats[3],
          "slice ALL: row 3 is chat D");
    CHECK(rows[4].kind == MODEL_CHAT_ROW_NEW_CHAT && rows[4].chat == NULL,
          "slice ALL: trailing New Chat row");

    /* FAMILY / UNREAD / FAVORITES: membership by flag, list order kept. */
    n = model_chats_slice(&list, MODEL_CHAT_CAT_FAMILY, rows, UI_CHAT_MAX + 2);
    CHECK(n == 2 && rows[0].chat == &list.chats[0] && rows[1].chat == &list.chats[2],
          "slice FAMILY: A and C");

    n = model_chats_slice(&list, MODEL_CHAT_CAT_UNREAD, rows, UI_CHAT_MAX + 2);
    CHECK(n == 2 && rows[0].chat == &list.chats[0] && rows[1].chat == &list.chats[2],
          "slice UNREAD: A and C");

    n = model_chats_slice(&list, MODEL_CHAT_CAT_FAVORITES, rows, UI_CHAT_MAX + 2);
    CHECK(n == 2 && rows[0].chat == &list.chats[1] && rows[1].chat == &list.chats[2],
          "slice FAVORITES: B and C");

    /* ARCHIVED: one summary row carrying the count. */
    n = model_chats_slice(&list, MODEL_CHAT_CAT_ARCHIVED, rows, UI_CHAT_MAX + 2);
    CHECK(n == 1 && rows[0].kind == MODEL_CHAT_ROW_ARCHIVED,
          "slice ARCHIVED: one summary row");
    CHECK(rows[0].archived_count == 5, "slice ARCHIVED: count carried");

    /* The cap drops the overflow (and the New Chat row when full). */
    n = model_chats_slice(&list, MODEL_CHAT_CAT_ALL, rows, 3);
    CHECK(n == 3 && rows[2].kind == MODEL_CHAT_ROW_CHAT && rows[2].chat == &list.chats[2],
          "slice ALL cap=3: A B C, no New Chat");

    /* Empty list (source loaded, zero chats): ALL is just New Chat; */
    /* ARCHIVED has no summary row.                                 */
    ui_chat_list_t empty = { .count = 0, .archived_count = 0 };
    n = model_chats_slice(&empty, MODEL_CHAT_CAT_ALL, rows, UI_CHAT_MAX + 2);
    CHECK(n == 1 && rows[0].kind == MODEL_CHAT_ROW_NEW_CHAT,
          "slice ALL empty list: New Chat only");
    n = model_chats_slice(&empty, MODEL_CHAT_CAT_ARCHIVED, rows, UI_CHAT_MAX + 2);
    CHECK(n == 0, "slice ARCHIVED empty list: no rows");

    /* NULL list (source unavailable): one honest NO_DATA row. */
    n = model_chats_slice(NULL, MODEL_CHAT_CAT_ALL, rows, UI_CHAT_MAX + 2);
    CHECK(n == 1 && rows[0].kind == MODEL_CHAT_ROW_NO_DATA,
          "slice ALL null list: NO_DATA row");
    n = model_chats_slice(NULL, MODEL_CHAT_CAT_UNREAD, rows, UI_CHAT_MAX + 2);
    CHECK(n == 1 && rows[0].kind == MODEL_CHAT_ROW_NO_DATA,
          "slice UNREAD null list: NO_DATA row");

    /* Unread total feeds HOME's widget. */
    CHECK(model_chats_unread_total(&list) == 3, "unread total: 2+0+1+0 = 3");
    CHECK(model_chats_unread_total(NULL) == 0, "unread total: null -> 0");
}


/* ------------------------------------------------------------------ */
/* model settings — the HOME key-affordance line (the flavour text)    */
/* ------------------------------------------------------------------ */

/* Round-trip, clamp behavior, empty legal, default byte-preserved. */
void test_flavour_text(void)
{
    /* Factory: the exact shipped hint — the default must never drift. */
    model_settings_reset();
    CHECK(strcmp(model_settings()->flavour_text, "OK: MENU  ·  END: LOCK") == 0,
          "flavour: factory default is the shipped hint");

    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();

    /* Round-trip: set -> reset (wipe in-memory) -> load -> still there. */
    model_settings_set_flavour_text("GOOD EVENING");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(strcmp(model_settings()->flavour_text, "GOOD EVENING") == 0,
          "flavour: round-trip through storage");

    /* The length cap: a string past the cap is clamped to exactly it. */
    char long_text[120];
    memset(long_text, 'x', sizeof long_text - 1);
    long_text[sizeof long_text - 1] = '\0';
    model_settings_set_flavour_text(long_text);
    CHECK(strlen(model_settings()->flavour_text) == MODEL_SETTINGS_FLAVOUR_MAX,
          "flavour: clamped to the cap");

    /* One line: anything past the first newline is dropped. */
    model_settings_set_flavour_text("line1\nline2\rline3");
    CHECK(strcmp(model_settings()->flavour_text, "line1") == 0,
          "flavour: one line only");

    /* The cap never splits a UTF-8 sequence. 'ש' is a 2-byte lead (0xD7 0xA9). */
    char heavy[44];
    int off = 0;
    for (int i = 0; i < 20; i++) {
        heavy[off++] = (char)0xD7;
        heavy[off++] = (char)0xA9;
    }
    heavy[off] = '\0';   /* 40 bytes — exactly the cap */
    model_settings_set_flavour_text(heavy);
    CHECK(strlen(model_settings()->flavour_text) == MODEL_SETTINGS_FLAVOUR_MAX,
          "flavour: 20 full 2-byte chars fit exactly");
    int off2 = 0;
    for (int i = 0; i < 21; i++) {
        heavy[off2++] = (char)0xD7;
        heavy[off2++] = (char)0xA9;
    }
    heavy[off2] = '\0';   /* 42 bytes — 20 kept, 21st dropped whole */
    model_settings_set_flavour_text(heavy);
    const char *stored = model_settings()->flavour_text;
    CHECK(strlen(stored) == MODEL_SETTINGS_FLAVOUR_MAX &&
          (unsigned char)stored[38] == 0xD7 &&
          (unsigned char)stored[39] == 0xA9,
          "flavour: cap never splits a sequence");

    /* Empty is legal: HOME shows nothing. */
    model_settings_set_flavour_text("");
    CHECK(strcmp(model_settings()->flavour_text, "") == 0,
          "flavour: empty is legal");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(strcmp(model_settings()->flavour_text, "") == 0,
          "flavour: empty round-trips");

    /* Factory restored for the tests that follow. */
    model_settings_set_flavour_text("OK: MENU  ·  END: LOCK");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(strcmp(model_settings()->flavour_text, "OK: MENU  ·  END: LOCK") == 0,
          "flavour: factory restored");
}


/* The brightness value as it sits on the USER partition's settings file —
 * the disk side of the stroke-debounce contract, read independently of the
 * RAM the stroke just touched. */
static int disk_brightness(void)
{
    char buf[1024];
    size_t len = 0;
    if (hal_storage_read_file(HAL_STORAGE_USER, "settings", buf,
                              sizeof buf - 1, &len) != 0) {
        return -1;
    }
    buf[len] = '\0';
    const char *p = strstr(buf, "brightness=");
    return p ? atoi(p + 11) : -1;
}

void test_model_settings(void)
{
    /* The test process starts at the factory defaults. */
    model_settings_reset();
    const model_settings_t *s = model_settings();
    CHECK(s->softkeys == true, "settings: factory softkeys on");
    CHECK(s->msg_read_receipts == true, "settings: factory read receipts on");
    CHECK(s->msg_notify_preview == true, "settings: factory notify previews on");
    CHECK(s->msg_media_wifi == true, "settings: factory media-on-wifi on");
    CHECK(s->msg_keep_media == true, "settings: factory keep-media on");
    CHECK(s->msg_sound == true, "settings: factory sound on");
    CHECK(s->menu_style == MODEL_MENU_CAROUSEL, "settings: factory menu carousel");
    CHECK(s->shortcut[4].kind == MODEL_SK_CONTACT && s->shortcut[4].value == 0,
          "settings: factory T9-1 dials contact 0 (Mom)");
    CHECK(s->shortcut[0].kind == MODEL_SK_NONE,
          "settings: factory arrows are unassigned");

    /* Mutate the live state (each mutator also saves). */
    model_settings_set_menu_style(MODEL_MENU_GRID);
    model_settings_set_theme(MODEL_THEME_LIGHT);
    model_settings_set_softkeys(false);
    model_settings_set_msg_read_receipts(false);
    model_settings_set_msg_notify_preview(false);
    model_settings_set_msg_media_wifi(false);
    model_settings_set_msg_keep_media(false);
    model_settings_set_msg_sound(false);
    model_settings_set_font(0, 3, 32);   /* Headers  Jersey 32 */
    model_settings_set_font(1, 3, 20);   /* Text     Jersey 20 */
    model_settings_set_font(2, 0, 20);   /* Subtext  VT323  20 */
    /* Shortcuts (#23): a page on RIGHT, a contact on T9-8, then clear LEFT. */
    model_settings_set_shortcut(1, MODEL_SK_PAGE, MODEL_SCP_NEW_MESSAGE);
    model_settings_set_shortcut(11, MODEL_SK_CONTACT, 3);
    model_settings_set_shortcut(0, MODEL_SK_PAGE, MODEL_SCP_CONTACTS);
    model_settings_set_shortcut(0, MODEL_SK_NONE, 0);

    CHECK(model_settings_save() == 0, "settings: save ok");

    /* Wipe the in-memory state and restore it from storage. */
    model_settings_reset();
    CHECK(model_settings()->menu_style == MODEL_MENU_CAROUSEL,
          "settings: reset back to factory");
    CHECK(model_settings_load() == 0, "settings: load ok");
    s = model_settings();
    CHECK(s->menu_style == MODEL_MENU_GRID, "settings: menu style round-trip");
    CHECK(s->theme == MODEL_THEME_LIGHT, "settings: theme round-trip");
    CHECK(s->softkeys == false, "settings: softkeys round-trip");
    CHECK(s->msg_read_receipts == false, "settings: read receipts round-trip");
    CHECK(s->msg_notify_preview == false, "settings: notify previews round-trip");
    CHECK(s->msg_media_wifi == false, "settings: media-on-wifi round-trip");
    CHECK(s->msg_keep_media == false, "settings: keep-media round-trip");
    CHECK(s->msg_sound == false, "settings: sound round-trip");
    CHECK(s->fonts[0].face == 3 && s->fonts[0].px == 32,
          "settings: header font round-trip");
    CHECK(s->fonts[1].face == 3 && s->fonts[1].px == 20,
          "settings: text font round-trip");
    CHECK(s->fonts[2].face == 0 && s->fonts[2].px == 20,
          "settings: subtext font round-trip");
    CHECK(s->shortcut[1].kind == MODEL_SK_PAGE &&
          s->shortcut[1].value == MODEL_SCP_NEW_MESSAGE,
          "settings: shortcut page round-trip");
    CHECK(s->shortcut[11].kind == MODEL_SK_CONTACT &&
          s->shortcut[11].value == 3,
          "settings: shortcut contact round-trip");
    CHECK(s->shortcut[0].kind == MODEL_SK_NONE,
          "settings: cleared shortcut round-trip");
    /* Brightness (#21, re-specced 2026-12-13): the Display row strokes
     * LINEARLY — MODEL_SETTINGS_BRIGHT_STEP percent per stroke, floor 1 %,
     * ceiling 100 %, OK/tap are no-ops. The quick-actions slider (#24) is
     * the continuous path: any duty 1..100, floor never off. */
    CHECK(model_settings()->brightness == 100,
          "brightness: factory is full duty");
    model_settings_brightness_inc(-1, 1000);
    CHECK(model_settings()->brightness == 95,
          "brightness: a stroke down is 5 percent, linear");
    model_settings_brightness_inc(1, 1100);
    CHECK(model_settings()->brightness == 100,
          "brightness: a stroke up returns to the ceiling");
    model_settings_brightness_inc(1, 1200);
    CHECK(model_settings()->brightness == 100,
          "brightness: the ceiling clamps");
    model_settings_set_brightness_level(5);
    model_settings_brightness_inc(-1, 1300);
    CHECK(model_settings()->brightness == 1,
          "brightness: the stroke floor is 1 %, never off");
    model_settings_brightness_inc(-1, 1400);
    CHECK(model_settings()->brightness == 1,
          "brightness: the floor clamps");
    model_settings_set_brightness_level(63);
    CHECK(model_settings()->brightness == 63,
          "brightness: the slider accepts any duty");
    model_settings_set_brightness_level(255);
    CHECK(model_settings()->brightness == 100,
          "brightness: the slider clamps above full");
    model_settings_set_brightness_level(0);
    CHECK(model_settings()->brightness == 1,
          "brightness: the floor is 1 %, never off");
    model_settings_set_brightness_level(42);
    CHECK(model_settings()->brightness == 42,
          "brightness: off-curve duties still round-trip");
    model_settings_brightness_inc(1, 1500);
    CHECK(model_settings()->brightness == 47,
          "brightness: a stroke from mid-range lands linearly");
    model_settings_set_brightness_level(75);
    /* The debounce contract (veto, 2026-12-13): a held sweep must not fire a
     * littlefs write per stroke. Strokes are RAM-live at once; the disk write
     * coalesces to one per MODEL_SETTINGS_BRIGHT_DEBOUNCE_MS of idle after
     * the last stroke, and a forced flush (row-leave, BACK, shutdown) lands
     * whatever is pending regardless of the window. */
    model_settings_set_brightness_level(50);
    CHECK(disk_brightness() == 50, "debounce: baseline on disk");
    model_settings_brightness_inc(-1, 10000);
    model_settings_brightness_inc(-1, 10200);
    CHECK(model_settings()->brightness == 40, "debounce: RAM live per stroke");
    CHECK(disk_brightness() == 50,
          "debounce: strokes inside the window are not on disk");
    model_settings_brightness_idle_flush(10400);   /* 400 ms: in the window */
    CHECK(disk_brightness() == 50,
          "debounce: idle flush inside the window defers");
    model_settings_brightness_idle_flush(10700);   /* 700 ms: window passed */
    CHECK(disk_brightness() == 40,
          "debounce: idle flush after the window writes once");
    model_settings_brightness_inc(-1, 12000);
    CHECK(disk_brightness() == 40, "debounce: a fresh stroke is pending");
    model_settings_brightness_flush();             /* row-leave forces it */
    CHECK(disk_brightness() == 35, "row-leave: forced flush lands the stroke");
    model_settings_brightness_flush();             /* clean: no write */
    CHECK(disk_brightness() == 35, "flush: no-op when nothing is pending");
    model_settings_set_brightness_level(75);
    /* The ringer and the volume (#24): factory = full sound, 70%. */
    CHECK(model_settings()->sound == MODEL_SOUND_LOUD,
          "sound: factory is full sound");
    CHECK(model_settings()->volume == 70, "volume: factory is 70");
    model_settings_cycle_sound();
    CHECK(model_settings()->sound == MODEL_SOUND_SILENT,
          "sound: cycles to no sound first (the sketch's order)");
    model_settings_cycle_sound();
    CHECK(model_settings()->sound == MODEL_SOUND_VIBRATE,
          "sound: then vibration");
    model_settings_cycle_sound();
    CHECK(model_settings()->sound == MODEL_SOUND_LOUD,
          "sound: then full sound again");
    model_settings_set_sound(MODEL_SOUND_VIBRATE);
    model_settings_set_sound(MODEL_SOUND_COUNT);   /* out of range: ignored */
    CHECK(model_settings()->sound == MODEL_SOUND_VIBRATE,
          "sound: out-of-range mode ignored");
    model_settings_set_volume(45);
    model_settings_set_volume(200);
    CHECK(model_settings()->volume == 100, "volume: over-range clamps to full");
    model_settings_set_volume(45);
    /* Wallpaper (#31): factory NONE; round-trips through storage. */
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_NONE,
          "settings: factory wallpaper none");
    model_settings_set_wallpaper(MODEL_WALLPAPER_CITY);
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_CITY,
          "settings: wallpaper city set");
    model_settings_set_wallpaper(99);   /* refused */
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_CITY,
          "settings: out-of-range wallpaper refused");
    model_settings_set_wallpaper(3);    /* retired id refused */
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_CITY,
          "settings: retired wallpaper refused");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->wallpaper == MODEL_WALLPAPER_CITY,
          "settings: wallpaper round-trip");
    model_settings_set_wallpaper(MODEL_WALLPAPER_NONE);
    /* Animation toggle (#31): factory ON; round-trips through storage. */
    CHECK(model_settings()->wallpaper_animate == true,
          "settings: factory animation on");
    model_settings_set_wallpaper_animate(false);
    CHECK(model_settings()->wallpaper_animate == false,
          "settings: animation off set");
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->wallpaper_animate == false,
          "settings: animation round-trip");
    model_settings_set_wallpaper_animate(true);
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->sound == MODEL_SOUND_VIBRATE &&
          model_settings()->volume == 45,
          "sound/volume: round-trip");
    model_settings_set_sound(MODEL_SOUND_LOUD);
    model_settings_set_volume(70);
    model_settings_save();
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->brightness == 75, "brightness: round-trip");
    model_settings_set_brightness_level(100);

    /* Lenient parsing: unknown keys ignored, out-of-range values rejected,
     * missing keys keep their factory value. */
    const char *lenient =
        "1\n"
        "menu_style=2\n"
        "bogus_key=whatever\n"
        "theme=99\n"          /* out of range: ignored              */
        "brightness=42\n"     /* any duty is legal now (#24)        */
        "font_text=4:16\n";
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "settings", lenient,
                                 strlen(lenient)) == 0,
          "settings: wrote lenient file");
    model_settings_reset();
    model_settings_load();
    s = model_settings();
    CHECK(s->menu_style == MODEL_MENU_MOVING, "settings: lenient menu style parsed");
    CHECK(s->theme == MODEL_THEME_DARK, "settings: out-of-range theme ignored");
    CHECK(s->fonts[1].face == 4 && s->fonts[1].px == 16,
          "settings: lenient font parsed");
    CHECK(s->brightness == 42, "settings: a continuous duty loads");

    /* The load-time floor: a file persisted with 0 by the OLD quick panel
     * (which allowed it) comes up as 1 — the dial's leftmost position is
     * "dimmest", never off. */
    const char *legacy = "1\nbrightness=0\n";
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "settings", legacy,
                                 strlen(legacy)) == 0,
          "settings: wrote legacy-0 file");
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->brightness == 1,
          "brightness: a persisted 0 loads as 1");

    CHECK(s->shortcut[4].kind == MODEL_SK_CONTACT &&
          s->shortcut[4].value == 0,
          "settings: missing keys keep factory");
    model_settings_set_shortcut(0, MODEL_SK_PAGE, MODEL_SCP_COUNT);
    CHECK(model_settings()->shortcut[0].kind == MODEL_SK_NONE,
          "settings: out-of-range page refused");
    model_settings_set_shortcut(0, MODEL_SK_CONTACT, MODEL_CONTACTS_MAX);
    CHECK(model_settings()->shortcut[0].kind == MODEL_SK_NONE,
          "settings: out-of-range contact refused");
    CHECK(model_settings_shortcut_slot(HAL_KEY_LEFT) == 0 &&
          model_settings_shortcut_slot(HAL_KEY_DIGIT_1) == 4 &&
          model_settings_shortcut_slot(HAL_KEY_DIGIT_9) == 12,
          "settings: the shortcut slot table is arrows then 1..9");
    CHECK(model_settings_shortcut_slot(HAL_KEY_DIGIT_0) < 0 &&
          model_settings_shortcut_slot(HAL_KEY_STAR) < 0 &&
          model_settings_shortcut_slot(HAL_KEY_HASH) < 0 &&
          model_settings_shortcut_slot(HAL_KEY_SHOULDER_L) < 0,
          "settings: 0, *, # and the shoulders are not assignable");

    /* A bad version voids the whole file. */
    const char *badver = "2\nmenu_style=1\n";
    hal_storage_write_file(HAL_STORAGE_USER, "settings", badver,
                           strlen(badver));
    model_settings_reset();
    model_settings_load();
    CHECK(model_settings()->menu_style == MODEL_MENU_CAROUSEL,
          "settings: bad version re-seeds factory");

    /* Leave no trace: the live app must boot with the factory state. */
    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();
}

/* ------------------------------------------------------------------ */
/* The brightness dial's travel curve (Eliyahu, 2026-12-13).          */
/* The quick-panel slider moves in travel space; these checks pin the */
/* contract the generator proves and the UI relies on: floor 1 %, the */
/* low band's half-track split at 10 %, the log top, monotonicity,    */
/* coverage, both round-trips, and the key-step table's ordering.     */
/* ------------------------------------------------------------------ */

void test_brightness_curve(void)
{
    /* The ends and the band split. */
    CHECK(model_brightness_pct(0) == 1,
          "curve: the floor is 1 %, never off");
    CHECK(model_brightness_pct(MODEL_BRIGHT_TRAVEL_MAX / 2) == 10,
          "curve: mid-track is 10 %");
    CHECK(model_brightness_pct(MODEL_BRIGHT_TRAVEL_MAX) == 100,
          "curve: full travel is 100 %");
    /* Out-of-range travel clamps instead of running off the table. */
    CHECK(model_brightness_pct(-5) == 1 &&
          model_brightness_pct(MODEL_BRIGHT_TRAVEL_MAX + 5) == 100,
          "curve: travel clamps at both ends");

    /* Monotonic, and the image is exactly 1..100. */
    int prev = 0;
    int mono_ok = 1, range_ok = 1;
    int seen[101] = { 0 };
    for (int t = 0; t <= MODEL_BRIGHT_TRAVEL_MAX; t++) {
        int p = model_brightness_pct(t);
        if (p < prev) mono_ok = 0;
        if (p < 1 || p > 100) range_ok = 0;
        seen[p] = 1;
        prev = p;
    }
    CHECK(mono_ok, "curve: monotonic non-decreasing over the whole travel");
    CHECK(range_ok, "curve: every percent inside 1..100");
    int cover_ok = 1;
    for (int p = 1; p <= 100; p++) cover_ok = cover_ok && seen[p];
    CHECK(cover_ok, "curve: every percent 1..100 is on the curve");

    /* The low band takes HALF the track: percent 1..10 lives in the first
     * half of the travel (9 pp over 500 travel = granular where it
     * matters), and the log band climbs from 10 %. */
    int band_ok = 1;
    for (int t = 0; t <= MODEL_BRIGHT_TRAVEL_MAX / 2; t++) {
        band_ok = band_ok && model_brightness_pct(t) <= 10;
    }
    CHECK(band_ok, "curve: the low band never exceeds 10 %");
    CHECK(model_brightness_pct(MODEL_BRIGHT_TRAVEL_MAX * 3 / 4) >= 30 &&
          model_brightness_pct(MODEL_BRIGHT_TRAVEL_MAX * 3 / 4) <= 35,
          "curve: 75 % of the travel is ~32 % (the log curve)");

    /* Round-trips. t -> pct -> t lands within half a low-band width
     * (< 29 travel, under one key step); pct -> t -> pct is exact. */
    int rt_ok = 1;
    for (int t = 0; t <= MODEL_BRIGHT_TRAVEL_MAX; t++) {
        int t2 = model_brightness_travel(model_brightness_pct(t));
        if (t2 < t - 28 || t2 > t + 28) rt_ok = 0;
    }
    CHECK(rt_ok, "curve: t -> pct -> t within one step everywhere");
    int exact_ok = 1;
    for (int p = 1; p <= 100; p++) {
        exact_ok = exact_ok &&
                   model_brightness_pct(model_brightness_travel(p)) == p;
    }
    CHECK(exact_ok, "curve: pct -> t -> pct exact for every percent");
    /* The inverse clamps like the forward one: a request below the floor
     * lands in the 1 % preimage, one above full lands at the top. */
    CHECK(model_brightness_travel(0) <= 28 &&
          model_brightness_travel(200) >= MODEL_BRIGHT_TRAVEL_MAX - 1,
          "curve: inverse clamps at both ends");
    /* The track's ends ARE the range's ends, so a restored 100 % paints the
     * bar edge-to-edge and a restored 1 % sits at the left edge. */
    CHECK(model_brightness_travel(1) == 0 &&
          model_brightness_travel(100) == MODEL_BRIGHT_TRAVEL_MAX,
          "curve: the track's ends are the range's ends");

    /* The key-step table: the curve sampled evenly — strictly increasing,
     * spanning 1 .. 100, every member on the curve, and the low band
     * stepped 1 % at a time (fine where it matters, coarse above). */
    CHECK(MODEL_BRIGHT_LEVELS[0] == 1 &&
          MODEL_BRIGHT_LEVELS[MODEL_BRIGHT_LEVELS_N - 1] == 100,
          "levels: table spans 1 .. 100");
    int order_ok = 1;
    for (int i = 1; i < MODEL_BRIGHT_LEVELS_N; i++) {
        order_ok = order_ok && MODEL_BRIGHT_LEVELS[i] > MODEL_BRIGHT_LEVELS[i - 1];
    }
    CHECK(order_ok, "levels: strictly increasing");
    int on_curve_ok = 1;
    for (int i = 0; i < MODEL_BRIGHT_LEVELS_N; i++) {
        int p = MODEL_BRIGHT_LEVELS[i];
        on_curve_ok = on_curve_ok &&
                      model_brightness_pct(model_brightness_travel(p)) == p;
    }
    CHECK(on_curve_ok, "levels: every member is a curve percent");
    for (int p = 1; p <= 10; p++) {
        int found = 0;
        for (int i = 0; i < MODEL_BRIGHT_LEVELS_N; i++) {
            found = found || MODEL_BRIGHT_LEVELS[i] == p;
        }
        CHECK(found, "levels: fine 1 % steps through the low band");
    }
}

/* ------------------------------------------------------------------ */
/* sync — transport events applied to the live store. A fake transport  */
/* is just a sequence of tr_event_t fed to sync_apply, which is exactly */
/* what the UI thread does one level up (tr_poll -> sync_apply).        */
/* ------------------------------------------------------------------ */

void test_sync_reset(void)
{
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
}

tr_event_t ev_chat(const char *id, const char *name)
{
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_CHAT;
    snprintf(e.chat_id, sizeof e.chat_id, "%s", id);
    snprintf(e.name, sizeof e.name, "%s", name);
    return e;
}

tr_event_t ev_msg(const char *id, const char *chat, const char *body,
                         uint32_t ts, bool mine, bool fresh)
{
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_MESSAGE;
    snprintf(e.msg_id, sizeof e.msg_id, "%s", id);
    snprintf(e.chat_id, sizeof e.chat_id, "%s", chat);
    snprintf(e.body, sizeof e.body, "%s", body);
    e.ts = ts;
    e.mine = mine;
    e.fresh = fresh;
    return e;
}

void test_sync(void)
{
    /* CHAT: upsert creates the row with its full state. */
    test_sync_reset();
    tr_event_t e = ev_chat("c1", "Sam");
    snprintf(e.last, sizeof e.last, "hi");
    snprintf(e.time, sizeof e.time, "08:00");
    e.unread = 2; e.mine = false; e.favorite = true;
    CHECK(!sync_take_dirty(), "sync: clean before any event");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("c1");
    CHECK(sync_take_dirty(), "sync: CHAT marks dirty");

    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 1,
          "sync: one chat after CHAT");
    CHECK(strcmp(list.chats[0].name, "Sam") == 0, "sync: name applied");
    CHECK(list.chats[0].unread == 2, "sync: unread from the event");
    CHECK(list.chats[0].favorite, "sync: curation flag applied");
    CHECK(model_chat_uid_by_id("c1") != DP_CHAT_UID_NONE, "sync: id lookup");

    /* CHAT again for the same id: update in place, no new slot. */
    e = ev_chat("c1", "Sam W.");
    e.unread = 0;
    sync_apply(&e);
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 1,
          "sync: re-CHAT does not duplicate");
    CHECK(strcmp(list.chats[0].name, "Sam W.") == 0, "sync: name updated");
    CHECK(list.chats[0].unread == 0, "sync: unread overwritten");

    /* MESSAGE: lands in the chat's slot and drives the row. */
    e = ev_msg("m1", "c1", "hello there", ui_msg_ts_from_local(0, 9, 30),
               false, true);
    sync_apply(&e);
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "sync: message appended");
    CHECK(strcmp(msgs.msgs[0].body, "hello there") == 0, "sync: body kept");
    model_chats_snapshot(&list);
    CHECK(strcmp(list.chats[0].last, "hello there") == 0,
          "sync: row snippet from the message");
    CHECK(strcmp(list.chats[0].time, "09:30") == 0, "sync: row time from ts");
    CHECK(list.chats[0].unread == 1, "sync: fresh incoming bumps unread");

    /* Redelivery: the dedup table drops the same id. */
    sync_apply(&e);
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "sync: redelivered id dropped");

    /* History (fresh=false) never bumps unread. */
    e = ev_msg("m2", "c1", "older news", ui_msg_ts_from_local(0, 8, 0),
               false, false);
    sync_apply(&e);
    model_chats_snapshot(&list);
    CHECK(list.chats[0].unread == 1, "sync: replayed history no bump");

    /* A message for a chat that was never announced creates it. */
    e = ev_msg("m3", "c2", "surprise", ui_msg_ts_from_local(0, 10, 0),
               false, true);
    sync_apply(&e);
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 2,
          "sync: unknown chat created by its message");

    /* ACK: forward only. (m1 sorts after m2 by ts — look it up by id.) */
    const ui_message_t *m1 = NULL;
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    /* Message arrival moves chats up the list; resolve c1 afresh. */
    chat_uid_t i_ack = model_chat_uid_by_id("c1");
    CHECK(m1 != NULL && i_ack != DP_CHAT_UID_NONE, "sync: m1 found in the slot");

    tr_event_t a;
    memset(&a, 0, sizeof a);
    a.kind = TR_EV_ACK;
    snprintf(a.chat_id, sizeof a.chat_id, "c1");
    snprintf(a.msg_id, sizeof a.msg_id, "m1");
    a.ack = UI_MSG_ACK_SERVER;
    sync_apply(&a);
    ui_chat_messages_load(i_ack, &msgs);
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 && m1->ack == UI_MSG_ACK_SERVER, "sync: ack advances to SERVER");
    a.ack = UI_MSG_ACK_READ;
    sync_apply(&a);
    ui_chat_messages_load(i_ack, &msgs);
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 && m1->ack == UI_MSG_ACK_READ, "sync: ack advances to READ");
    a.ack = UI_MSG_ACK_SERVER;   /* regression attempt */
    sync_apply(&a);
    ui_chat_messages_load(i_ack, &msgs);
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 && m1->ack == UI_MSG_ACK_READ, "sync: ack never regresses");

    /* STATUS / ERROR: no store state, no dirty flag. */
    sync_take_dirty();
    tr_event_t s;
    memset(&s, 0, sizeof s);
    s.kind = TR_EV_ERROR;
    snprintf(s.status, sizeof s.status, "backend down");
    sync_apply(&s);
    CHECK(!sync_take_dirty(), "sync: ERROR leaves state untouched");
    model_chats_snapshot(&list);
    CHECK(list.count == 2, "sync: ERROR does not touch the store");

    /* Store ownership: a JSON fallback that ran first is cleared when the
     * transport's first CHAT arrives. */
    test_sync_reset();
    ui_message_t seeded;
    memset(&seeded, 0, sizeof seeded);
    snprintf(seeded.body, sizeof seeded.body, "stale json");
    model_messages_set(3, &seeded, 1);
    CHECK(ui_chat_messages_load(3, &msgs) == 0 && msgs.count == 1,
          "sync: fallback data present before transport");
    tr_event_t late = ev_chat("c9", "Late");
    sync_apply(&late);
    CHECK(ui_chat_messages_load(3, &msgs) != 0,
          "sync: first CHAT clears the fallback store");

    test_sync_reset();
}

/* sync — Phase 3 model seam: SENT_ID rekey + reset. The local id is
 * renamed to the server id in place; a following ACK must advance it. */
void test_sync_rekey_sent_id(void)
{
    test_sync_reset();

    tr_event_t chat = ev_chat("1@c.us", "Sam");
    sync_apply(&chat);
    chat_uid_t cid = model_chat_uid_by_id("1@c.us");

    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "relay-1");
    snprintf(m.body, sizeof m.body, "queued locally");
    m.ts = ui_msg_ts_from_local(0, 9, 30);
    m.mine = true;
    m.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m) == 0,
          "sync-rekey: outgoing message queued with local id");

    /* The server assigns its id: the local id is renamed, not duplicated. */
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_SENT_ID;
    snprintf(e.chat_id, sizeof e.chat_id, "1@c.us");
    snprintf(e.msg_id, sizeof e.msg_id, "relay-1");
    snprintf(e.server_id, sizeof e.server_id, "3EBF1A2C");
    sync_apply(&e);

    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "sync-rekey: still exactly one message");
    CHECK(strcmp(msgs.msgs[0].id, "3EBF1A2C") == 0,
          "sync-rekey: local id renamed to server id");

    /* A subsequent ACK arrives with the server id and advances the message. */
    tr_event_t a;
    memset(&a, 0, sizeof a);
    a.kind = TR_EV_ACK;
    snprintf(a.chat_id, sizeof a.chat_id, "1@c.us");
    snprintf(a.msg_id, sizeof a.msg_id, "3EBF1A2C");
    a.ack = UI_MSG_ACK_SERVER;
    sync_apply(&a);
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "sync-rekey: still one message after ack");
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_SERVER,
          "sync-rekey: ack advanced the renamed message");

    /* An unknown local id is a no-op: nothing added, nothing changed. */
    tr_event_t bad;
    memset(&bad, 0, sizeof bad);
    bad.kind = TR_EV_SENT_ID;
    snprintf(bad.chat_id, sizeof bad.chat_id, "1@c.us");
    snprintf(bad.msg_id, sizeof bad.msg_id, "relay-unknown");
    snprintf(bad.server_id, sizeof bad.server_id, "DEADBEEF");
    sync_apply(&bad);
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "sync-rekey: unknown local id unchanged");
    CHECK(strcmp(msgs.msgs[0].id, "3EBF1A2C") == 0,
          "sync-rekey: unknown rekey leaves the server id alone");

    test_sync_reset();
}

/* sync — Fix 1: the full send → sent → polled echo flow. The echo reuses
 * the dedup path (the server id already renamed the pending bubble): no
 * second bubble, the server id, and the bubble leaves PENDING (the echo
 * carries the server's ack). The guard path (echo lands BEFORE the SENT_ID)
 * rekeys the local-id pending bubble in place. */
void test_sync_fix1_echo(void)
{
    test_sync_reset();

    tr_event_t chat = ev_chat("1@c.us", "Sam");
    sync_apply(&chat);
    chat_uid_t cid = model_chat_uid_by_id("1@c.us");

    /* send: a pending bubble under the local id (what compose_send queues) */
    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "relay-1");
    snprintf(m.body, sizeof m.body, "hello");
    m.ts = ui_msg_ts_from_local(0, 9, 30);
    m.mine = true;
    m.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m) == 0, "fix1: outgoing message queued");

    /* sent: the server replies with its id — the local id is renamed */
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_SENT_ID;
    snprintf(e.chat_id, sizeof e.chat_id, "1@c.us");
    snprintf(e.msg_id, sizeof e.msg_id, "relay-1");
    snprintf(e.server_id, sizeof e.server_id, "3EBF1A2C");
    sync_apply(&e);

    /* polled echo: the relay's view of the same message (mine, same
     * body/ts, server id, ack SERVER) — lands after the rekey */
    tr_event_t polled;
    memset(&polled, 0, sizeof polled);
    polled.kind = TR_EV_MESSAGE;
    polled.mine = true;
    snprintf(polled.chat_id, sizeof polled.chat_id, "1@c.us");
    snprintf(polled.msg_id, sizeof polled.msg_id, "3EBF1A2C");
    snprintf(polled.body, sizeof polled.body, "hello");
    polled.ts = ui_msg_ts_from_local(0, 9, 30);
    polled.ack = UI_MSG_ACK_SERVER;
    sync_apply(&polled);

    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "fix1: exactly one bubble after send -> sent -> echo");
    CHECK(strcmp(msgs.msgs[0].id, "3EBF1A2C") == 0,
          "fix1: the bubble carries the server id");
    CHECK(msgs.msgs[0].ack != UI_MSG_ACK_PENDING,
          "fix1: the bubble is not left PENDING (ack advanced)");
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_SERVER,
          "fix1: the ack is the server's view");

    /* The reverse order — echo lands first (the race the guard covers):
     * the pending bubble is rekeyed in place, never appended twice. */
    test_sync_reset();
    tr_event_t chat2 = ev_chat("1@c.us", "Sam");
    sync_apply(&chat2);
    ui_message_t m2;
    memset(&m2, 0, sizeof m2);
    snprintf(m2.id, sizeof m2.id, "relay-2");
    snprintf(m2.body, sizeof m2.body, "hello");
    m2.ts = ui_msg_ts_from_local(0, 9, 30);
    m2.mine = true;
    m2.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m2) == 0, "fix1: queued (race)");
    tr_event_t echo;
    memset(&echo, 0, sizeof echo);
    echo.kind = TR_EV_MESSAGE;
    echo.mine = true;
    snprintf(echo.chat_id, sizeof echo.chat_id, "1@c.us");
    snprintf(echo.msg_id, sizeof echo.msg_id, "3EBF1A2C");
    snprintf(echo.body, sizeof echo.body, "hello");
    echo.ts = ui_msg_ts_from_local(0, 9, 30);
    echo.ack = UI_MSG_ACK_SERVER;
    sync_apply(&echo);
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "fix1: the race is rekeyed, not appended");
    CHECK(strcmp(msgs.msgs[0].id, "3EBF1A2C") == 0,
          "fix1: the race bubble carries the server id");
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_SERVER,
          "fix1: the race bubble advanced to the server's ack");

    test_sync_reset();
}

/* ------------------------------------------------------------------ */
/* docs/spec-messaging-and-interaction.md §1 (MSG-1..7, MSG-9) and     */
/* §2 (SYNC-1..6): one check per requirement. Synthetic JIDs only.     */
/* ------------------------------------------------------------------ */

/* MSG-1: one send draws exactly ONE bubble — the pending bubble under the
 * local id, the relay's sent frame (server id + the ack level it reported),
 * and the polled echo all describe the same message: no "relay-N" row is
 * ever left behind, and the ack leaves PENDING on the echo itself. */
void test_msg1_one_bubble(void)
{
    test_sync_reset();
    tr_event_t chat = ev_chat("1@c.us", "Sam");
    sync_apply(&chat);
    chat_uid_t cid = model_chat_uid_by_id("1@c.us");

    /* the compose path: a PENDING bubble under the local id */
    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "relay-1");
    snprintf(m.body, sizeof m.body, "hello");
    m.ts = ui_msg_ts_from_local(0, 9, 30);
    m.mine = true;
    m.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m) == 0, "msg1: outgoing queued");

    /* the sent frame: local id -> server id, carrying the ack level ("a") */
    tr_event_t sent;
    memset(&sent, 0, sizeof sent);
    sent.kind = TR_EV_SENT_ID;
    snprintf(sent.chat_id, sizeof sent.chat_id, "1@c.us");
    snprintf(sent.msg_id, sizeof sent.msg_id, "relay-1");
    snprintf(sent.server_id, sizeof sent.server_id, "3EBF1A2C");
    sent.ack = UI_MSG_ACK_SERVER;
    sync_apply(&sent);

    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "msg1: exactly one bubble after send -> sent");
    CHECK(strcmp(msgs.msgs[0].id, "3EBF1A2C") == 0,
          "msg1: the bubble carries the server id");
    for (int i = 0; i < msgs.count; i++) {
        CHECK(strcmp(msgs.msgs[i].id, "relay-1") != 0,
              "msg1: no relay-N row is left behind");
    }
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_SERVER,
          "msg1: the sent frame's ack level left PENDING");

    /* the polled echo of the same message adds nothing (and may advance) */
    tr_event_t echo = ev_msg("3EBF1A2C", "1@c.us", "hello",
                             ui_msg_ts_from_local(0, 9, 30), true, false);
    echo.ack = UI_MSG_ACK_DEVICE;
    sync_apply(&echo);
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "msg1: the echo did not append a second bubble");
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_DEVICE,
          "msg1: the echo advanced the ack, never duplicated");

    test_sync_reset();
}

/* MSG-2: the ack ladder is monotonic — it only ever advances, and the
 * local-only terminal states (FAILED, LOCAL) accept no later ack. */
void test_msg2_ack_ladder(void)
{
    test_sync_reset();
    tr_event_t chat = ev_chat("123@c.us", "Dad");
    sync_apply(&chat);
    chat_uid_t cid = model_chat_uid_by_id("123@c.us");
    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "out-1");
    snprintf(m.body, sizeof m.body, "ladder");
    m.ts = ui_msg_ts_from_local(0, 9, 30);
    m.mine = true;
    m.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m) == 0, "msg2: queued");

    CHECK(model_messages_ack(cid, "out-1", UI_MSG_ACK_SERVER) == 1,
          "msg2: PENDING -> SERVER applied");
    CHECK(model_messages_ack(cid, "out-1", UI_MSG_ACK_DEVICE) == 1,
          "msg2: SERVER -> DEVICE applied");
    CHECK(model_messages_ack(cid, "out-1", UI_MSG_ACK_SERVER) == 0,
          "msg2: an older level is refused (never regresses)");
    CHECK(model_messages_ack(cid, "out-1", UI_MSG_ACK_PENDING) == 0,
          "msg2: a message never re-enters PENDING");
    ui_chat_msgs_t msgs;
    ui_chat_messages_load(cid, &msgs);
    CHECK(msgs.count == 1 && msgs.msgs[0].ack == UI_MSG_ACK_DEVICE,
          "msg2: the store holds the highest level seen");

    /* FAILED is terminal: no later ack applies (MSG-6/MSG-7 rely on it) */
    test_sync_reset();
    tr_event_t chat2 = ev_chat("123@c.us", "Dad");
    sync_apply(&chat2);
    ui_message_t m2 = m;
    snprintf(m2.id, sizeof m2.id, "out-2");
    CHECK(model_messages_append(cid, &m2) == 0, "msg2: queued (failed)");
    CHECK(model_messages_ack(cid, "out-2", UI_MSG_ACK_FAILED) == 1,
          "msg2: FAILED applied");
    CHECK(model_messages_ack(cid, "out-2", UI_MSG_ACK_READ) == 0,
          "msg2: FAILED accepts no later ack");
    ui_chat_messages_load(cid, &msgs);
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_FAILED,
          "msg2: FAILED stands");

    /* LOCAL is terminal too */
    test_sync_reset();
    tr_event_t chat3 = ev_chat("123@c.us", "Dad");
    sync_apply(&chat3);
    ui_message_t m3 = m;
    snprintf(m3.id, sizeof m3.id, "out-3");
    CHECK(model_messages_append(cid, &m3) == 0, "msg2: queued (local)");
    CHECK(model_messages_ack(cid, "out-3", UI_MSG_ACK_LOCAL) == 1,
          "msg2: LOCAL applied");
    CHECK(model_messages_ack(cid, "out-3", UI_MSG_ACK_SERVER) == 0,
          "msg2: LOCAL accepts no later ack");

    /* an unknown id is inert */
    CHECK(model_messages_ack(cid, "no-such-id", UI_MSG_ACK_READ) == 0,
          "msg2: unknown id inert");

    test_sync_reset();
}

/* MSG-3: the mark matches the ladder. The store carries the exact ack the
 * renderer thresholds on (ui_chat_view.c: PENDING -> no tick, SERVER -> one
 * dim tick, DEVICE -> two ticks, READ/PLAYED -> two accent ticks). The
 * rendering of all four states in one thread is pinned by the golden frame
 * `conv-sam` (scenes.txt); this check pins the store side of the same
 * ladder, and that no state beyond SERVER ever renders as "sending". */
void test_msg3_ack_mark_states(void)
{
    static const uint8_t ladder[] = {
        UI_MSG_ACK_PENDING, UI_MSG_ACK_SERVER,
        UI_MSG_ACK_DEVICE,  UI_MSG_ACK_READ, UI_MSG_ACK_PLAYED,
    };
    test_sync_reset();
    tr_event_t chat = ev_chat("1@c.us", "Sam");
    sync_apply(&chat);
    chat_uid_t cid = model_chat_uid_by_id("1@c.us");
    for (size_t i = 0; i < sizeof ladder / sizeof ladder[0]; i++) {
        char id[16];
        snprintf(id, sizeof id, "mark-%d", (int)i);
        tr_event_t e = ev_msg(id, "1@c.us", "state",
                              ui_msg_ts_from_local(0, 9, 30 + (int)i),
                              true, false);
        e.ack = ladder[i];
        sync_apply(&e);
    }
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 &&
          msgs.count == (int)(sizeof ladder / sizeof ladder[0]),
          "msg3: every ack state stored");
    for (size_t i = 0; i < sizeof ladder / sizeof ladder[0]; i++) {
        CHECK(msgs.msgs[i].ack == ladder[i],
              "msg3: each state survives the store exactly (renderer reads "
              "this value; nothing beyond SERVER shows as sending)");
    }
    test_sync_reset();
}

/* MSG-5 (firmware side): however the echo of our own send arrives — before
 * the sent frame (the race), after it (the normal path), or twice in a row
 * (a burst) — the send is never drawn twice. The relay's three emission
 * paths (snapshot / poll / deferred) are covered in relay/test_relay.py. */
void test_msg5_echo_suppression(void)
{
    /* (a) the echo lands BEFORE the sent frame: rekeyed in place */
    test_sync_reset();
    tr_event_t chat = ev_chat("123@c.us", "Dad");
    sync_apply(&chat);
    chat_uid_t cid = model_chat_uid_by_id("123@c.us");
    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "relay-5");
    snprintf(m.body, sizeof m.body, "race");
    m.ts = ui_msg_ts_from_local(0, 9, 30);
    m.mine = true;
    m.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m) == 0, "msg5: queued (race)");
    tr_event_t echo = ev_msg("SRVECHO1", "123@c.us", "race",
                             ui_msg_ts_from_local(0, 9, 30), true, false);
    echo.ack = UI_MSG_ACK_SERVER;
    sync_apply(&echo);
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "msg5: the racing echo rekeyed, not appended");
    CHECK(strcmp(msgs.msgs[0].id, "SRVECHO1") == 0 &&
          msgs.msgs[0].ack == UI_MSG_ACK_SERVER,
          "msg5: the racing echo carries the server id and ack");

    /* (b) the echo lands AFTER the sent frame: deduped by id */
    test_sync_reset();
    tr_event_t chat2 = ev_chat("123@c.us", "Dad");
    sync_apply(&chat2);
    ui_message_t m2 = m;
    snprintf(m2.id, sizeof m2.id, "relay-6");
    snprintf(m2.body, sizeof m2.body, "normal");
    CHECK(model_messages_append(cid, &m2) == 0, "msg5: queued (normal)");
    tr_event_t sent;
    memset(&sent, 0, sizeof sent);
    sent.kind = TR_EV_SENT_ID;
    snprintf(sent.chat_id, sizeof sent.chat_id, "123@c.us");
    snprintf(sent.msg_id, sizeof sent.msg_id, "relay-6");
    snprintf(sent.server_id, sizeof sent.server_id, "SRVNORMAL");
    sync_apply(&sent);
    tr_event_t echo2 = ev_msg("SRVNORMAL", "123@c.us", "normal",
                              ui_msg_ts_from_local(0, 9, 30), true, false);
    echo2.ack = UI_MSG_ACK_SERVER;
    sync_apply(&echo2);
    sync_apply(&echo2);   /* and once more: a burst */
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "msg5: the post-rekey echo (and a burst of it) appended nothing");
    CHECK(strcmp(msgs.msgs[0].id, "SRVNORMAL") == 0,
          "msg5: one bubble under the server id");

    test_sync_reset();
}

/* MSG-7: bounded PENDING lifetime. The constant's authority is
 * docs/constraints.json (Rule 3); the sweep is honest about time (a future
 * ts is never expired) and only runs once a transport has taken the store
 * (a pure-JSON demo is never swept). */
static uint32_t g_sweep_clock = 0;
static uint32_t sweep_clock_fn(void)
{
    return g_sweep_clock;
}

void test_msg7_pending_timeout(void)
{
    _Static_assert(UI_MSG_PENDING_TIMEOUT_S == DP_CONSTRAINT_UI_MSG_PENDING_TIMEOUT_S,
                   "MSG-7: messages.h must mirror docs/constraints.json "
                   "(ui_msg_pending_timeout_s, Rule 3)");

    /* (1) no transport ever: the sweep is a no-op (the JSON demo's
     * fixture bubbles must not rot into FAILED). */
    test_sync_reset();
    g_sweep_clock = 1700000000u;
    ui_msg_set_clock(sweep_clock_fn);
    chat_uid_t cid = model_chat_upsert("1@c.us", "Sam", false, false);
    CHECK(cid != DP_CHAT_UID_NONE, "msg7: chat created without a transport");
    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "stuck-1");
    snprintf(m.body, sizeof m.body, "never delivered");
    m.ts = 1699999900u;               /* 100 s old: past any timeout */
    m.mine = true;
    m.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m) == 0, "msg7: queued (no transport)");
    sync_pending_sweep();
    ui_chat_msgs_t msgs;
    ui_chat_messages_load(cid, &msgs);
    CHECK(msgs.count == 1 && msgs.msgs[0].ack == UI_MSG_ACK_PENDING,
          "msg7: without a transport the sweep never fires");

    /* (2) with a transport: the sweep is honest about time. */
    test_sync_reset();
    tr_event_t chat = ev_chat("1@c.us", "Sam");
    sync_apply(&chat);                /* claims the store: transport seen */
    tr_event_t e = ev_msg("stuck-2", "1@c.us", "stuck send",
                          1699999900u, true, false);
    sync_apply(&e);
    g_sweep_clock = 1699999900u + UI_MSG_PENDING_TIMEOUT_S;   /* exactly at */
    sync_pending_sweep();
    ui_chat_messages_load(cid, &msgs);
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_PENDING,
          "msg7: not expired at the timeout boundary (older-than, not at)");
    g_sweep_clock = 1699999900u + UI_MSG_PENDING_TIMEOUT_S + 1;
    sync_pending_sweep();
    ui_chat_messages_load(cid, &msgs);
    CHECK(msgs.msgs[0].ack == UI_MSG_ACK_FAILED,
          "msg7: expired PENDING flips to FAILED");
    CHECK(strcmp(msgs.msgs[0].body, "stuck send") == 0,
          "msg7: the text is intact after the flip");
    CHECK(model_messages_ack(cid, "stuck-2", UI_MSG_ACK_READ) == 0,
          "msg7: the flipped message accepts no later ack");

    /* (3) a future ts (clock skew) is never expired. */
    tr_event_t e2 = ev_msg("future-1", "1@c.us", "from the future",
                           g_sweep_clock + 3600u, true, false);
    sync_apply(&e2);
    sync_pending_sweep();
    ui_chat_messages_load(cid, &msgs);
    CHECK(msgs.msgs[1].ack == UI_MSG_ACK_PENDING,
          "msg7: a future ts is not expired (the sweep is honest)");

    /* (4) an acked message is never swept (its ts is OLDER than the
     * expired one — the sweep must skip it by ack, not by position). */
    tr_event_t e3 = ev_msg("acked-1", "1@c.us", "acked send",
                           g_sweep_clock - 3600u, true, false);
    e3.ack = UI_MSG_ACK_SERVER;
    sync_apply(&e3);
    sync_pending_sweep();
    ui_chat_messages_load(cid, &msgs);
    int iacked = -1;
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "acked-1") == 0) {
            iacked = i;
        }
    }
    CHECK(iacked >= 0 && msgs.msgs[iacked].ack == UI_MSG_ACK_SERVER,
          "msg7: a SERVER message is never swept");

    ui_msg_set_clock(NULL);
    test_sync_reset();
}

/* MSG-9: redelivery of the same id is idempotent — the message is applied
 * once however many times it arrives, the body never changes, and a
 * duplicate carrying a NEWER ack still advances it (never regresses). */
/* MSG-8: group inbound carries the sender's name; 1:1 leaves it empty, and
 * deviceness (SMS vs WhatsApp) is a chat attribute, never inferred from the
 * id inside the bubble UI. */
void test_msg8_sender_name(void)
{
    test_sync_reset();
    tr_event_t grp = ev_chat("9@g.us", "Team");
    sync_apply(&grp);
    tr_event_t one = ev_chat("123@c.us", "Sam");
    sync_apply(&one);

    uint32_t ts = ui_msg_ts_from_local(0, 10, 0);
    tr_event_t g_in = ev_msg("g-1", "9@g.us", "in the group", ts, false, true);
    snprintf(g_in.from, sizeof g_in.from, "%s", "972508123456");
    sync_apply(&g_in);
    tr_event_t o_in = ev_msg("o-1", "123@c.us", "in 1:1", ts, false, true);
    sync_apply(&o_in);   /* the relay never fills f outside groups */

    chat_uid_t g = model_chat_uid_by_id("9@g.us");
    chat_uid_t o = model_chat_uid_by_id("123@c.us");
    ui_chat_msgs_t gm, om;
    CHECK(g >= 0 && ui_chat_messages_load(g, &gm) == 0 && gm.count == 1 &&
              strcmp(gm.msgs[0].from, "972508123456") == 0,
          "msg8: group inbound keeps the sender name");
    CHECK(o >= 0 && ui_chat_messages_load(o, &om) == 0 && om.count == 1 &&
              om.msgs[0].from[0] == '\0',
          "msg8: 1:1 leaves the sender empty");

    /* deviceness lives on the chat row: set per chat, read back through the
     * chat seam; the message struct carries no transport field at all */
    model_chat_upsert("444@c.us", "Sam sms", false, false);
    chat_uid_t s = model_chat_uid_by_id("444@c.us");
    model_chat_set_sms(s, true);
    CHECK(ui_chat_is_sms(s) && !ui_chat_is_sms(g),
          "msg8: deviceness is a chat attribute, per chat");
}

void test_msg9_duplicate_id(void)
{
    test_sync_reset();
    tr_event_t chat = ev_chat("9@g.us", "Team");
    sync_apply(&chat);
    chat_uid_t iteam = model_chat_uid_by_id("9@g.us");

    uint32_t ts = ui_msg_ts_from_local(0, 9, 30);
    tr_event_t in1 = ev_msg("dup-1", "9@g.us", "first delivery", ts,
                            false, true);
    sync_apply(&in1);
    tr_event_t in1b = ev_msg("dup-1", "9@g.us", "CHANGED body", ts,
                             false, true);
    sync_apply(&in1b);   /* redelivery: deduped by id */
    sync_apply(&in1b);   /* and again */
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(iteam, &msgs) == 0 && msgs.count == 1,
          "msg9: the id was applied once");
    CHECK(strcmp(msgs.msgs[0].body, "first delivery") == 0,
          "msg9: the body never changes on redelivery");

    /* The store's own dedup (the seen ring evicted the id): a duplicate
     * caught there still advances an outgoing ack, never regresses it. */
    test_sync_reset();
    tr_event_t chat2 = ev_chat("9@g.us", "Team");
    sync_apply(&chat2);
    tr_event_t out = ev_msg("dup-out", "9@g.us", "outgoing", ts,
                            true, false);
    sync_apply(&out);
    tr_event_t filler_chat = ev_chat("filler@c.us", "Filler");
    sync_apply(&filler_chat);
    /* Evict "dup-out" from the 1024-id seen ring: 1025 fresh ids. */
    for (int i = 0; i < 1025; i++) {
        char fid[24];
        snprintf(fid, sizeof fid, "f-%d", i);
        tr_event_t f = ev_msg(fid, "filler@c.us", "filler",
                              ts + (uint32_t)i, false, true);
        sync_apply(&f);
        if ((i % 12) == 0) {
            msg_store_service_sync();   /* F5b: worker-catchup simulation */
        }
    }
    msg_store_service_sync();
    /* Redeliver the outgoing message with a NEWER ack: the store's dedup
     * catches it and the ack advances. */
    tr_event_t redup = ev_msg("dup-out", "9@g.us", "outgoing", ts,
                              true, false);
    redup.ack = UI_MSG_ACK_DEVICE;
    sync_apply(&redup);
    chat_uid_t i9 = model_chat_uid_by_id("9@g.us");   /* NOT 0: filler moved */
    ui_chat_messages_load(i9, &msgs);
    int found = -1;
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "dup-out") == 0) {
            found = i;
        }
    }
    CHECK(found >= 0 && msgs.msgs[found].ack == UI_MSG_ACK_DEVICE,
          "msg9: a ring-evicted duplicate still advances the ack");
    /* ... and an older level on a third redelivery never regresses it. */
    tr_event_t redup2 = ev_msg("dup-out", "9@g.us", "outgoing", ts,
                               true, false);
    redup2.ack = UI_MSG_ACK_SERVER;
    sync_apply(&redup2);
    ui_chat_messages_load(i9, &msgs);
    CHECK(found >= 0 && msgs.msgs[found].ack == UI_MSG_ACK_DEVICE,
          "msg9: a stale duplicate never regresses the ack");

    test_sync_reset();
}

/* SYNC-1..4: the order derives from the NEWEST KNOWN message time, not from
 * when we learned it. Older inserts (backfill) never move a chat; a live
 * message moves its chat to the top; equal times keep the arrival order
 * (the physical position is the monotonic counter — SYNC-4). */
void test_sync_order_by_time(void)
{
    test_sync_reset();
    const char *ids[3] = { "1@c.us", "123@c.us", "444@c.us" };
    const char *nms[3] = { "Sam", "Dad", "Team" };
    for (int i = 0; i < 3; i++) {
        tr_event_t c = ev_chat(ids[i], nms[i]);
        sync_apply(&c);
    }
    ui_chat_list_t list;

    /* Live messages: Dad 09:30, then Team 10:00 — each moves its chat up. */
    tr_event_t d = ev_msg("o-1", "123@c.us", "call me",
                          ui_msg_ts_from_local(0, 9, 30), false, true);
    sync_apply(&d);
    tr_event_t t = ev_msg("o-2", "444@c.us", "standup",
                          ui_msg_ts_from_local(0, 10, 0), false, true);
    sync_apply(&t);
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 3 &&
          strcmp(list.chats[0].name, "Team") == 0 &&
          strcmp(list.chats[1].name, "Dad") == 0,
          "sync1/3: live messages order the list by newest known time");

    /* SYNC-2: an OLDER backfill into Dad (09:00 < his 09:30) must not move
     * Dad — this was the "backfill keeps shuffling chats" defect. */
    tr_event_t b = ev_msg("o-3", "123@c.us", "old history",
                          ui_msg_ts_from_local(0, 9, 0), false, false);
    sync_apply(&b);
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 3 &&
          strcmp(list.chats[0].name, "Team") == 0 &&
          strcmp(list.chats[1].name, "Dad") == 0 &&
          strcmp(list.chats[2].name, "Sam") == 0,
          "sync2: an older backfill never shuffles the list");
    /* ...and the backfill did not overwrite Dad's newer snippet. */
    chat_uid_t idad = model_chat_uid_by_id("123@c.us");
    ui_chat_msgs_t dmsgs;
    ui_chat_messages_load(idad, &dmsgs);
    CHECK(dmsgs.count == 2 && strcmp(dmsgs.msgs[1].body, "call me") == 0,
          "sync2: the backfill landed in the thread, oldest first");

    /* SYNC-4: equal times — the later arrival wins (the physical move is
     * the monotonic tie-break counter). */
    uint32_t tie = ui_msg_ts_from_local(0, 11, 0);
    tr_event_t t1 = ev_msg("o-4", "1@c.us", "tie a", tie, false, true);
    tr_event_t t2 = ev_msg("o-5", "444@c.us", "tie b", tie, false, true);
    sync_apply(&t1);
    CHECK(model_chats_snapshot(&list) == 0 &&
          strcmp(list.chats[0].name, "Sam") == 0,
          "sync4: a same-second message moves its chat up");
    sync_apply(&t2);
    CHECK(model_chats_snapshot(&list) == 0 &&
          strcmp(list.chats[0].name, "Team") == 0 &&
          strcmp(list.chats[1].name, "Sam") == 0,
          "sync4: equal times — the later arrival wins");

    test_sync_reset();
}

/* SYNC-6: pages track the open chat by stable id, never by index (Fix 2 /.
 * 0a9a5814). The model guarantee tested here: an id keeps resolving to the
 * same chat — row state AND message slot together — no matter how many
 * other chats move around it. */
void test_sync6_identity(void)
{
    ui_chat_t row;
    bool rsms;
    test_sync_reset();
    for (int i = 1; i <= 5; i++) {
        char id[16], nm[16];
        snprintf(id, sizeof id, "c%d", i);
        snprintf(nm, sizeof nm, "Chat-%d", i);
        tr_event_t c = ev_chat(id, nm);
        sync_apply(&c);
    }
    /* "open" chat 3: give it a message so it has a thread of its own. */
    tr_event_t open_msg = ev_msg("keep-3", "c3", "my thread",
                                 ui_msg_ts_from_local(0, 9, 30), false, true);
    sync_apply(&open_msg);

    /* Now three OTHER chats receive live messages — each moves. */
    const char *movers[3] = { "c1", "c5", "c2" };
    for (int i = 0; i < 3; i++) {
        char id[16], body[24];
        snprintf(id, sizeof id, "mv-%d", i);
        snprintf(body, sizeof body, "moves %d", i);
        tr_event_t e = ev_msg(id, movers[i], body,
                              ui_msg_ts_from_local(0, 10, i), false, true);
        sync_apply(&e);
    }

    /* c3 still resolves by id, with its row and its thread intact. */
    chat_uid_t i3 = model_chat_uid_by_id("c3");
    CHECK(i3 != DP_CHAT_UID_NONE,
          "sync6: the open chat's id still resolves after moves");
    ui_chat_list_t list;
    model_chats_snapshot(&list);
    (void)list;
    CHECK(model_chat_get(i3, &row, &rsms) == 0 &&
          strcmp(row.name, "Chat-3") == 0,
          "sync6: the row followed the id");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(i3, &msgs) == 0 && msgs.count == 1 &&
          strcmp(msgs.msgs[0].id, "keep-3") == 0,
          "sync6: the message slot followed the chat");
    /* And the moved chats each carry their own message, not c3's. */
    for (int i = 0; i < 3; i++) {
        chat_uid_t im = model_chat_uid_by_id(movers[i]);
        ui_chat_msgs_t mm;
        char body[24];
        snprintf(body, sizeof body, "moves %d", i);
        CHECK(im != DP_CHAT_UID_NONE && ui_chat_messages_load(im, &mm) == 0 &&
              mm.count == 1 && strcmp(mm.msgs[0].body, body) == 0,
              "sync6: every moved chat carries its own thread");
    }

    test_sync_reset();
}

/* sync — Phase 3 model seam: RESET clears the seen ring. An id applied
 * before the reset is treated as new afterwards (the stale seen state is
 * gone); the store itself still dedups, so the resnapshot never doubles. */
void test_sync_reset_clears_stale(void)
{
    test_sync_reset();

    tr_event_t chat1 = ev_chat("1@c.us", "Sam");
    sync_apply(&chat1);
    chat_uid_t isam = model_chat_uid_by_id("1@c.us");
    tr_event_t chat2 = ev_chat("123@c.us", "Alex");
    sync_apply(&chat2);

    tr_event_t e = ev_msg("m1", "1@c.us", "hi", ui_msg_ts_from_local(0, 9, 30),
                         false, true);
    sync_apply(&e);
    CHECK(ui_chat_messages_load(isam, &(ui_chat_msgs_t){0}) == 0,
          "sync-reset: message landed before RESET");

    /* Replay before RESET: the seen ring drops the duplicate. */
    sync_apply(&e);
    CHECK(ui_chat_messages_load(isam, &(ui_chat_msgs_t){0}) == 0,
          "sync-reset: redelivered id dropped before RESET");

    /* RESET: the stale seen state is dropped. */
    tr_event_t r;
    memset(&r, 0, sizeof r);
    r.kind = TR_EV_RESET;
    snprintf(r.status, sizeof r.status, "gap");
    sync_apply(&r);

    /* The same id now flows through to a different chat (the seen ring is
     * cross-chat, so this proves the ring was cleared). The store itself
     * still dedups nothing here — the message lands in the other chat. */
    tr_event_t e2 = ev_msg("m1", "123@c.us", "hi again",
                           ui_msg_ts_from_local(0, 9, 31), false, true);
    sync_apply(&e2);
    chat_uid_t i_other = model_chat_uid_by_id("123@c.us");
    ui_chat_msgs_t other;
    CHECK(i_other != DP_CHAT_UID_NONE && ui_chat_messages_load(i_other, &other) == 0 &&
          other.count == 1,
          "sync-reset: RESET lets an already-seen id flow again");
    CHECK(strcmp(other.msgs[0].body, "hi again") == 0,
          "sync-reset: replayed id applied to the other chat");
    CHECK(strcmp(other.msgs[0].id, "m1") == 0,
          "sync-reset: id preserved");

    test_sync_reset();
}

/* ------------------------------------------------------------------ */
/* model/store — the offline cache (issue #38).                        */
/*                                                                     */
/* The store journals every event sync.c applied and replays it at     */
/* boot, so a phone with no network boots to the chats it last saw.    */
/* The tests use a path of their own so they never disturb the         */
/* simulator's cache (firmware/data/user).                             */
/* ------------------------------------------------------------------ */


/* S3b/B5 (gate hermeticity): the suite must not inherit the store state a
 * PREVIOUS process left in firmware/data. msg_store_reset(true) only deletes
 * the files THIS process registered in its own g_files[], so chat pages and
 * tail mirrors left by another full-suite run (e.g. `just check`'s test-asan
 * leg, or an interrupted run) survive — and because a chat's page name is the
 * hash of its id, a later test that reuses a common id reads the stale page
 * and sees phantom messages. Wipe the residue by directory enumeration before
 * the first test, exactly as the stress harness does for the same reason. */
void test_host_wipe_store_residue(void)
{
    const char *root = storage_device_root();
    if (!root || !root[0]) {
        return;
    }
    char dir[512];
    char full[800];          /* > 512 + NAME_MAX (255) + NUL */
    struct dirent *de;
    DIR *d;

    /* SD chat pages + body spill: <root>/sd/wa */
    snprintf(dir, sizeof dir, "%s/sd/wa", root);
    if ((d = opendir(dir)) != NULL) {
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') {
                continue;
            }
            snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
            remove(full);
        }
        closedir(d);
    }
    /* Flash tail mirrors: <root>/user/tail_<uid>.dat */
    snprintf(dir, sizeof dir, "%s/user", root);
    if ((d = opendir(dir)) != NULL) {
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "tail_", 5) != 0) {
                continue;
            }
            snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
            remove(full);
        }
        closedir(d);
    }
}

void store_test_reset(void)
{
    hal_storage_remove(HAL_STORAGE_USER, TEST_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_USER, "store_test.tmp");
    /* B2: the journal (WAL) lives on the flash (USER) tier now; the
     * SYSTEM removals below stay for leftovers from the old routing. */
    hal_storage_remove(HAL_STORAGE_USER, TEST_STORE_PATH ".repair");
    hal_storage_remove(HAL_STORAGE_USER, MSG_STORE_WAL_PATH);
    hal_storage_remove(HAL_STORAGE_USER, MSG_STORE_WAL_PATH ".repair");
    /* F5b: the journal IS the WAL (flash partition) and the messages
     * live on SD chat pages — a full reset owns both. */
    hal_storage_remove(HAL_STORAGE_SYSTEM, TEST_STORE_PATH);
    hal_storage_remove(HAL_STORAGE_SYSTEM, TEST_STORE_PATH ".repair");
    /* F5b hermeticity: the io worker can flush the WAL at the DEFAULT
     * path between set_path calls; a stale default log would resurrect
     * phantom records at the next recovery. */
    hal_storage_remove(HAL_STORAGE_SYSTEM, MSG_STORE_WAL_PATH);
    hal_storage_remove(HAL_STORAGE_SYSTEM, MSG_STORE_WAL_PATH ".repair");
    msg_store_reset(true);
    test_sync_reset();
    model_chats_live_reset();
    sync_reset();
    store_set_journaling(true);   /* each test owns its own flag state */
}

/* The raw power cut: RAM gone, no service. Fault-injection tests that
 * manage the WAL file themselves use this — a serviced reboot would
 * repair the very torn slot they are testing. */
static void store_test_reboot_raw(void)
{
    msg_store_reset(false);
    model_chats_live_reset();
    sync_reset();
    store_init();
}

/* Simulate a power cycle: RAM is gone, the journal is not. F5b: the
 * worker owns the flash writes, so the "power cut" first services the
 * store once (the WAL mirror drains, staged pages seal, tails mirror) —
 * the tests have no worker thread, so this is the only drain point. */
void store_test_reboot(void)
{
    msg_store_service_sync();
    store_test_reboot_raw();
}

static uint32_t g_pinned_msg_clock = 0;
static uint32_t pinned_msg_clock_fn(void)
{
    return g_pinned_msg_clock;
}

/* #57 / audit finding 12:
 *  (a) newest-first backfill of 15 historical messages never overwrites a
 *      newer chat preview/timestamp;
 *  (b) redelivering the same message neither bumps unread nor writes a
 *      second journal record (both via g_seen[] and via store -2 dedup);
 *  (c) delivering 1100 distinct ids and then a duplicate of the first
 *      neither double-counts unread nor double-appends to offline.log;
 *  (d) S3/D3 carryovers: MESSAGE before first CHAT survives CHAT + reboot,
 *      tearing the second append of a live incoming message keeps the
 *      message on disk (no phantom badge), and post-reboot local_id() in
 *      compose never collides with replayed ids. */
void test_sync_finding12(void)
{
    ui_chat_list_t list;
    ui_chat_msgs_t msgs;
    ui_chat_t row;
    bool rsms;

    /* (a) Newest-first backfill of 15 messages into a chat that already has
     *     a newer message: preview keeps the newest text and time. */
    test_sync_reset();
    tr_event_t c = ev_chat("c1", "Dana");
    sync_apply(&c);
    chat_uid_t ic1 = model_chat_uid_by_id("c1");

    tr_event_t newest = ev_msg("m-top", "c1", "newest live",
                               ui_msg_ts_from_local(0, 15, 0), false, true);
    sync_apply(&newest);
    CHECK(model_chats_snapshot(&list) == 0 &&
          model_chat_get(ic1, &row, &rsms) == 0 &&
          strcmp(row.last, "newest live") == 0 &&
          strcmp(row.time, "15:00") == 0,
          "f12-a: chat starts with the newer message preview");

    for (int j = 14; j >= 0; j--) {
        char id[UI_MSG_ID_LEN];
        char body[UI_MSG_BODY_LEN];
        snprintf(id, sizeof id, "bf-%d", j);
        snprintf(body, sizeof body, "backfill %d", j);
        tr_event_t bf = ev_msg(id, "c1", body,
                               ui_msg_ts_from_local(0, 14, 1 + j),
                               false, false);
        sync_apply(&bf);
    }
    CHECK(model_chats_snapshot(&list) == 0, "f12-a: snapshot after backfill");
    CHECK(model_chat_get(ic1, &row, &rsms) == 0 &&
          strcmp(row.last, "newest live") == 0,
          "f12-a: backfill does not overwrite newer preview text");
    CHECK(model_chat_get(ic1, &row, &rsms) == 0 &&
          strcmp(row.time, "15:00") == 0,
          "f12-a: backfill does not overwrite newer preview time");
    CHECK(ui_chat_messages_load(ic1, &msgs) == 0 && msgs.count == 16 &&
          strcmp(msgs.msgs[15].body, "newest live") == 0 &&
          strcmp(msgs.msgs[0].body, "backfill 0") == 0,
          "f12-a: all 15 backfill messages ordered oldest-first before newest");

    /* Pure WAHA initial_pull() order (CHAT, then 15 messages newest-first
     * with no pre-existing message): preview keeps the 1st (newest), not
     * the 15th-oldest. */
    c = ev_chat("c2", "Eli");
    sync_apply(&c);
    for (int j = 14; j >= 0; j--) {
        char id[UI_MSG_ID_LEN];
        char body[UI_MSG_BODY_LEN];
        snprintf(id, sizeof id, "waha-%d", j);
        snprintf(body, sizeof body, "waha msg %d", j);
        tr_event_t bf = ev_msg(id, "c2", body,
                               ui_msg_ts_from_local(0, 13, 1 + j),
                               false, false);
        sync_apply(&bf);
    }
    model_chats_snapshot(&list);
    chat_uid_t ic2 = model_chat_uid_by_id("c2");
    CHECK(model_chat_get(ic2, &row, &rsms) == 0 &&
          strcmp(row.last, "waha msg 14") == 0 &&
          strcmp(row.time, "13:15") == 0,
          "f12-a: WAHA newest-first pull keeps 1st/newest preview, not 15th");

    /* (b) Deliver the same message twice: no unread bump and one journal
     *     record (tested through g_seen[] and through store -2 backstop). */
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    int f12b_rc = store_init();
    CHECK(f12b_rc == 0, "f12-b: fresh store");

    c = ev_chat("c1", "Dana");
    sync_apply(&c);
    msg_store_service_sync();   /* F5b: drain the WAL so the size is observable */
    size_t sz_after_chat = 0;
    store_log_size(&sz_after_chat);

    tr_event_t d1 = ev_msg("dup-1", "c1", "only once",
                           ui_msg_ts_from_local(0, 10, 5), false, true);
    sync_apply(&d1);
    msg_store_service_sync();   /* F5b: drain before measuring the journal */
    size_t sz_after_first = 0;
    store_log_size(&sz_after_first);
    model_chats_snapshot(&list);
    CHECK(model_chat_get(ic1, &row, &rsms) == 0 && row.unread == 1 &&
          sz_after_first > sz_after_chat,
          "f12-b: first delivery bumps unread and journals");

    sync_take_dirty();
    sync_apply(&d1);
    msg_store_service_sync();
    size_t sz_after_dup = 0;
    store_log_size(&sz_after_dup);
    model_chats_snapshot(&list);
    CHECK(model_chat_get(ic1, &row, &rsms) == 0 && row.unread == 1,
          "f12-b: second delivery does not bump unread");
    CHECK(sz_after_dup == sz_after_first,
          "f12-b: second delivery writes no extra journal record");
    CHECK(!sync_take_dirty(),
          "f12-b: duplicate does not mark store dirty");

    /* Clear only g_seen[] (keeping g_chat_seen via a dummy CHAT update? No:
     * exercise the >1024 eviction path directly in (c) below so g_chat_seen
     * stays realistic). */

    /* (c) Deliver 1100 distinct ids, then a duplicate of the first: assert
     *     no double count and no extra journal record.
     *     Case 1: first id stays in c0's message slot while 1099 distinct
     *     ids in c1 wrap the 1024-entry g_seen[] ring — store dedup (-2) is
     *     the backstop. Also redeliver id #1099 to prove the ring wrapped
     *     and kept recording past 1024. */
    store_test_reset();
    CHECK(store_init() == 0, "f12-c: fresh store");
    c = ev_chat("c0", "First");
    sync_apply(&c);
    c = ev_chat("c1", "Stream");
    sync_apply(&c);

    tr_event_t first_ev = ev_msg("id-0", "c0", "very first", 1000, false, true);
    sync_apply(&first_ev);
    for (int i = 1; i < 1100; i++) {
        char id[UI_MSG_ID_LEN];
        snprintf(id, sizeof id, "id-%d", i);
        tr_event_t m = ev_msg(id, "c1", "stream", 1000 + (uint32_t)i,
                              false, true);
        sync_apply(&m);
        /* F5b: the staging tier holds two pages per chat between flushes;
         * the production worker drains within 500 ms of bus idle, so the
         * test simulates the worker catching up. */
        if ((i % 12) == 0) {
            msg_store_service_sync();
        }
    }
    msg_store_service_sync();
    model_chats_snapshot(&list);
    chat_uid_t i0 = model_chat_uid_by_id("c0");
    chat_uid_t i1 = model_chat_uid_by_id("c1");
    CHECK(model_chat_get(i0, &row, &rsms) == 0 && row.unread == 1 &&
          model_chat_get(i1, &row, &rsms) == 0 && row.unread == 1099,
          "f12-c: 1100 distinct live messages counted once each");

    size_t sz_1100 = 0;
    store_log_size(&sz_1100);
    sync_take_dirty();

    /* Duplicate of the first (evicted from 1024-slot g_seen[], caught by
     * model_messages_append == -2). */
    sync_apply(&first_ev);
    msg_store_service_sync();
    size_t sz_after_first_dup = 0;
    store_log_size(&sz_after_first_dup);
    model_chats_snapshot(&list);
    CHECK(model_chat_get(i0, &row, &rsms) == 0 && row.unread == 1,
          "f12-c: duplicate of id-0 after 1100 ids does not double-count unread");
    CHECK(sz_after_first_dup == sz_1100,
          "f12-c: duplicate of id-0 after 1100 ids writes nothing to journal");
    CHECK(!sync_take_dirty(),
          "f12-c: duplicate of id-0 leaves dirty false");

    /* Duplicate of id-1099 (past the old 1024 linear cutoff, caught by ring). */
    tr_event_t tail_dup = ev_msg("id-1099", "c1", "stream", 2099, false, true);
    sync_apply(&tail_dup);
    msg_store_service_sync();
    size_t sz_after_tail_dup = 0;
    store_log_size(&sz_after_tail_dup);
    model_chats_snapshot(&list);
    CHECK(model_chat_get(i1, &row, &rsms) == 0 && row.unread == 1099 &&
          sz_after_tail_dup == sz_1100,
          "f12-c: g_seen ring catches redeliveries past 1024 ids");

    /* Case 2: 1100 distinct ids with ascending ts all into the SAME chat,
     * then duplicate of the first (older than the 24 retained messages). */
    c = ev_chat("c2", "SingleChat");
    sync_apply(&c);
    for (int i = 0; i < 1100; i++) {
        char id[UI_MSG_ID_LEN];
        snprintf(id, sizeof id, "sc-%d", i);
        tr_event_t m = ev_msg(id, "c2", "burst", 5000 + (uint32_t)i,
                              false, true);
        sync_apply(&m);
        if ((i % 12) == 0) {
            msg_store_service_sync();   /* F5b: worker-catchup simulation */
        }
    }
    msg_store_service_sync();
    chat_uid_t i2 = model_chat_uid_by_id("c2");
    model_chats_snapshot(&list);
    size_t sz_sc = 0;
    store_log_size(&sz_sc);
    CHECK(model_chat_get(i2, &row, &rsms) == 0 && row.unread == 1100,
          "f12-c2: 1100 messages in one chat counted");

    tr_event_t sc0_dup = ev_msg("sc-0", "c2", "burst", 5000, false, true);
    sync_apply(&sc0_dup);
    msg_store_service_sync();
    size_t sz_sc_after = 0;
    store_log_size(&sz_sc_after);
    model_chats_snapshot(&list);
    CHECK(model_chat_get(i2, &row, &rsms) == 0 && row.unread == 1100 &&
          sz_sc_after == sz_sc,
          "f12-c2: duplicate of sc-0 in same chat does not double-count or journal");

    /* (d1) S3 carryover: TR_EV_MESSAGE before first TR_EV_CHAT is not wiped
     *      when TR_EV_CHAT arrives (live or during offline.log replay). */
    store_test_reset();
    CHECK(store_init() == 0, "f12-d1: fresh store");
    tr_event_t early = ev_msg("early-1", "sms-early", "OTP 9988",
                              ui_msg_ts_from_local(0, 8, 15), false, true);
    sync_apply(&early);
    c = ev_chat("other-chat", "Bob");
    sync_apply(&c);
    chat_uid_t iearly = model_chat_uid_by_id("sms-early");
    CHECK(iearly != DP_CHAT_UID_NONE && ui_chat_messages_load(iearly, &msgs) == 0 &&
          msgs.count == 1 && strcmp(msgs.msgs[0].body, "OTP 9988") == 0,
          "f12-d1: first CHAT does not wipe earlier MESSAGE");
    store_test_reboot();
    iearly = model_chat_uid_by_id("sms-early");
    CHECK(iearly != DP_CHAT_UID_NONE && ui_chat_messages_load(iearly, &msgs) == 0 &&
          msgs.count == 1 && strcmp(msgs.msgs[0].body, "OTP 9988") == 0,
          "f12-d1: MESSAGE journalled before first CHAT survives reboot replay");

    /* (d2) D3 carryover: the message record is journalled BEFORE the row
     *      record that carries the badge, so a power cut inside the row
     *      append leaves the message in the thread rather than a phantom
     *      badge with no message. F5b: the journal is the WAL — the cut
     *      tears the trailing ROW slot mid-payload. */
    store_test_reset();
    CHECK(store_init() == 0, "f12-d2: fresh store");
    c = ev_chat("c-cut", "CutTest");
    sync_apply(&c);
    tr_event_t live_in = ev_msg("cut-m1", "c-cut", "arrived",
                                ui_msg_ts_from_local(0, 11, 0), false, true);
    sync_apply(&live_in);
    msg_store_service_sync();   /* F5b: drain — all three slots on disk */
    size_t full_len = 0;
    store_log_size(&full_len);
    static uint8_t jbuf[64 * 1024];
    size_t got = 0;
    /* store_set_path(TEST_STORE_PATH) above names the WAL: it lives at
     * TEST_STORE_PATH on the flash (USER) tier. */
    CHECK(full_len > 20 && full_len < sizeof jbuf &&
          hal_storage_read_file(HAL_STORAGE_USER, TEST_STORE_PATH, jbuf,
                                sizeof jbuf, &got) == 0 && got == full_len,
          "f12-d2: journal read for tail cut");
    /* Tear the trailing row record: truncate inside the last 512 B slot
     * (any amount in 17..511 breaks its payload CRC, the earlier slots
     * stay whole). */
    /* Cut into the last slot's payload: header (16 B) + 8 B leaves the
     * CRC unable to check out whatever the payload length. */
    CHECK(full_len > 512 + 24 &&
          hal_storage_write_file(HAL_STORAGE_USER, TEST_STORE_PATH,
                                 jbuf, full_len - 512 + 24) == 0,
          "f12-d2: tore the trailing row record");
    store_test_reboot();
    chat_uid_t icut = model_chat_uid_by_id("c-cut");
    model_chats_snapshot(&list);
    CHECK(icut != DP_CHAT_UID_NONE && ui_chat_messages_load(icut, &msgs) == 0 &&
          msgs.count == 1 && strcmp(msgs.msgs[0].body, "arrived") == 0,
          "f12-d2: message record landed first and survives a torn row update");
    CHECK(model_chat_get(icut, &row, &rsms) == 0 && row.unread == 0,
          "f12-d2: no phantom unread badge when trailing row record was torn");

    /* (d3) S3 carryover: post-reboot compose_send_voice / failed compose_send
     *      local_id() never collides with replayed ids (even if the clock has
     *      not advanced and the next sequence id is already in offline.log). */
    store_test_reset();
    CHECK(store_init() == 0, "f12-d3: fresh store");
    c = ev_chat("c-vn", "VoicePeer");
    sync_apply(&c);
    chat_uid_t ivn = model_chat_uid_by_id("c-vn");

    g_pinned_msg_clock = 1700000100u;
    ui_msg_set_clock(pinned_msg_clock_fn);

    char vn1[UI_MSG_ID_LEN];
    CHECK(compose_send_voice(ivn, 3, vn1, sizeof vn1) == 0,
          "f12-d3: session 1 voice note sent");
    /* Also pre-seed the exact next seq id at the same timestamp in offline.log
     * to simulate a cold reboot where both g_local_seq and clock repeat. */
    unsigned seq_num = 0;
    if (sscanf(vn1, "lvn-%*x-%x", &seq_num) == 1) {
        char collide_id[UI_MSG_ID_LEN];
        snprintf(collide_id, sizeof collide_id, "lvn-%x-%x",
                 (unsigned)g_pinned_msg_clock, seq_num + 1u);
        tr_event_t pre = ev_msg(collide_id, "c-vn", "Voice note (9s)",
                                g_pinned_msg_clock, true, false);
        pre.ack = UI_MSG_ACK_LOCAL;
        sync_apply(&pre);
    }

    store_test_reboot();
    ivn = model_chat_uid_by_id("c-vn");
    char vn2[UI_MSG_ID_LEN];
    CHECK(compose_send_voice(ivn, 7, vn2, sizeof vn2) == 0,
          "f12-d3: session 2 voice note sent after reboot");
    CHECK(strcmp(vn1, vn2) != 0,
          "f12-d3: post-reboot local_id is distinct");
    CHECK(ui_chat_messages_load(ivn, &msgs) == 0 && msgs.count == 3 &&
          strcmp(msgs.msgs[2].body, "Voice note (7s)") == 0,
          "f12-d3: post-reboot voice note appended (not dropped as duplicate)");

    ui_msg_set_clock(NULL);
    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* SYNC-5: a restart reproduces the order and the unread state of the live
 * session — the journal's record order IS the order (the physical position
 * is the counter), and the ROW records restore the badges the replay never
 * re-bumps (f12-d2: replay must not invent badges). */
void test_sync5_restart_order(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    CHECK(store_init() == 0, "sync5: fresh store");

    const char *ids[3] = { "1@c.us", "123@c.us", "444@c.us" };
    const char *nms[3] = { "Sam", "Dad", "Team" };
    for (int i = 0; i < 3; i++) {
        tr_event_t c = ev_chat(ids[i], nms[i]);
        sync_apply(&c);
    }
    /* Live session: Dad 09:30, Team 10:00, then an older backfill into
     * Sam (08:00, not fresh) that must not move anything. */
    tr_event_t d = ev_msg("s5-1", "123@c.us", "call me",
                          ui_msg_ts_from_local(0, 9, 30), false, true);
    sync_apply(&d);
    tr_event_t t = ev_msg("s5-2", "444@c.us", "standup",
                          ui_msg_ts_from_local(0, 10, 0), false, true);
    sync_apply(&t);
    tr_event_t b = ev_msg("s5-3", "1@c.us", "old history",
                          ui_msg_ts_from_local(0, 8, 0), false, false);
    sync_apply(&b);

    ui_chat_list_t live;
    CHECK(model_chats_snapshot(&live) == 0 && live.count == 3 &&
          strcmp(live.chats[0].name, "Team") == 0 &&
          strcmp(live.chats[1].name, "Dad") == 0 &&
          strcmp(live.chats[2].name, "Sam") == 0,
          "sync5: the live order is Team, Dad, Sam");
    char live_ids[3][UI_CHAT_ID_LEN];
    for (int i = 0; i < 3; i++) {
        snprintf(live_ids[i], sizeof live_ids[i], "%s", model_chat_id(chat_dir_uid_at_view(i)));
    }

    /* Reboot: the journal replays on top of the restored store. */
    store_test_reboot();
    ui_chat_list_t after;
    CHECK(model_chats_snapshot(&after) == 0 && after.count == 3,
          "sync5: all three chats restored");
    for (int i = 0; i < 3; i++) {
        CHECK(strcmp(live_ids[i], model_chat_id(chat_dir_uid_at_view(i))) == 0,
              "sync5: the order survived the restart exactly");
    }
    /* The badges came back from the ROW records — the replay did not
     * re-bump them (it would double) and did not drop them either. Sam
     * only ever got a non-fresh backfill: his badge stays 0. */
    CHECK(after.chats[0].unread == 1 && after.chats[1].unread == 1 &&
          after.chats[2].unread == 0,
          "sync5: unread restored once per chat (ROW records, not replay)");
    /* And the threads: Sam's backfill is in his slot, oldest first. */
    chat_uid_t isam = model_chat_uid_by_id("1@c.us");
    ui_chat_msgs_t smsgs;
    CHECK(isam >= 0 && ui_chat_messages_load(isam, &smsgs) == 0 &&
          smsgs.count == 1 && strcmp(smsgs.msgs[0].id, "s5-3") == 0,
          "sync5: Sam's thread restored");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* ------------------------------------------------------------------ */
/* §4 notifications (NOTIF-1…6): the unread badge lifecycle. The model  */
/* layer owns the count; sync.c owns when it rises; the HAL seam owns   */
/* the request to make noise. The list's rendering and the open-page    */
/* behaviour are tested where those live (see the view tests below).    */
/* ------------------------------------------------------------------ */

/* NOTIF-1: a fresh incoming message for a chat that is NOT open raises
 * that chat's unread count — the number the list renders as a badge — and
 * moves the chat to the top. The open-chat exemption is NOTIF-3 below. */
void test_notif1_unread_badge(void)
{
    test_sync_reset();
    hal_notify_clear_log();
    tr_event_t sam = ev_chat("1@c.us", "Sam");
    sync_apply(&sam);
    tr_event_t dad = ev_chat("123@c.us", "Dad");
    sync_apply(&dad);

    /* Dad is not the open chat: two fresh messages badge him twice. */
    tr_event_t m1 = ev_msg("n1-1", "123@c.us", "call me",
                           ui_msg_ts_from_local(0, 9, 30), false, true);
    sync_apply(&m1);
    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 2,
          "notif1: two chats");
    CHECK(strcmp(list.chats[0].name, "Dad") == 0,
          "notif1: the badged chat moves to the top");
    CHECK(list.chats[0].unread == 1, "notif1: the badge rises on arrival");
    CHECK(list.chats[1].unread == 0, "notif1: the other chat stays clean");

    tr_event_t m2 = ev_msg("n1-2", "123@c.us", "you there?",
                           ui_msg_ts_from_local(0, 9, 31), false, true);
    sync_apply(&m2);
    CHECK(model_chats_unread_total_live() == 2,
          "notif1: the live total counts every unseen message");

    /* A fresh CHAT row from the backend carries its own unread — the count
     * is the backend's number, not a separate counter. */
    tr_event_t row = ev_chat("1@c.us", "Sam");
    row.unread = 4;
    sync_apply(&row);
    CHECK(model_chats_unread_total_live() == 6,
          "notif1: a CHAT row's unread replaces the local count");

    /* Reading is the only way down: the open path clears, and the total
     * follows. */
    chat_uid_t isam = model_chat_uid_by_id("1@c.us");
    model_chat_clear_unread(isam);
    CHECK(model_chats_unread_total_live() == 2,
          "notif1: clearing a chat drops the total with it");
}

/* NOTIF-2: reading a chat clears its badge, and the persisted store must
 * agree — a restart must not resurrect it. The clear is journaled as a ROW
 * record, the same path chat_open_conversation() takes, so the replay lands
 * on zero, not on the pre-read count. The second chat is the contrast that
 * proves the clear is what zeroes Dad, not the reboot. */
void test_notif2_clear_persists(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    CHECK(store_init() == 0, "notif2: fresh store");

    tr_event_t dad = ev_chat("123@c.us", "Dad");
    sync_apply(&dad);
    tr_event_t m = ev_msg("n2-1", "123@c.us", "call me",
                          ui_msg_ts_from_local(0, 9, 30), false, true);
    sync_apply(&m);
    tr_event_t sam = ev_chat("1@c.us", "Sam");
    sync_apply(&sam);
    tr_event_t m2 = ev_msg("n2-2", "1@c.us", "hi",
                           ui_msg_ts_from_local(0, 9, 31), false, true);
    sync_apply(&m2);

    /* The open path: clear + journal the row (chat_open_conversation). */
    chat_uid_t idad = model_chat_uid_by_id("123@c.us");
    model_chat_clear_unread(idad);
    CHECK(store_journal_row(idad) == 0, "notif2: the read is journaled");

    store_test_reboot();
    ui_chat_list_t after;
    CHECK(model_chats_snapshot(&after) == 0, "notif2: store restored");
    int fdad = -1, fsam = -1;
    for (int i = 0; i < after.count; i++) {
        if (strcmp(after.chats[i].name, "Dad") == 0) fdad = i;
        if (strcmp(after.chats[i].name, "Sam") == 0) fsam = i;
    }
    CHECK(fdad >= 0 && after.chats[fdad].unread == 0,
          "notif2: the read badge does NOT resurrect on restart");
    CHECK(fsam >= 0 && after.chats[fsam].unread == 1,
          "notif2: the unread chat's badge survives the restart");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* NOTIF-3: a fresh message in the OPEN chat must not badge its own chat —
 * the user is reading it. The chat still moves to the top and its preview
 * still updates; the exemption ends when the page hides
 * (model_chats_set_open(NULL), which chatview_on_hide calls). */
void test_notif3_open_chat_no_badge(void)
{
    test_sync_reset();
    hal_notify_clear_log();
    tr_event_t sam = ev_chat("1@c.us", "Sam");
    sync_apply(&sam);
    tr_event_t dad = ev_chat("123@c.us", "Dad");
    sync_apply(&dad);

    model_chats_set_open("1@c.us");   /* the conversation page is open */
    CHECK(model_chat_is_open("1@c.us"), "notif3: Sam is the open chat");
    CHECK(!model_chat_is_open("123@c.us"), "notif3: Dad is not");

    tr_event_t m = ev_msg("n3-1", "1@c.us", "reading this",
                          ui_msg_ts_from_local(0, 9, 30), false, true);
    sync_apply(&m);
    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 2,
          "notif3: two chats");
    CHECK(strcmp(list.chats[0].name, "Sam") == 0,
          "notif3: the open chat still moves to the top");
    CHECK(list.chats[0].unread == 0,
          "notif3: the open chat is NEVER badged");
    CHECK(strcmp(list.chats[0].last, "reading this") == 0,
          "notif3: the open chat's preview still updates");
    CHECK(model_chats_unread_total_live() == 0,
          "notif3: no unseen anywhere");
    /* The reading chat makes no sound: nothing unseen happened. */
    CHECK(hal_notify_log_count() == 0,
          "notif3: an open-chat message is silent");

    /* Dad — not open — badges like any other chat. */
    tr_event_t d = ev_msg("n3-2", "123@c.us", "hey",
                          ui_msg_ts_from_local(0, 9, 31), false, true);
    sync_apply(&d);
    CHECK(model_chats_unread_total_live() == 1,
          "notif3: a closed chat still badges");
    CHECK(hal_notify_log_count() == 2,
          "notif3: the closed chat's message notifies");

    /* The exemption ends when the page hides. */
    model_chats_set_open(NULL);
    CHECK(!model_chat_is_open("1@c.us"), "notif3: nothing open after hide");
    tr_event_t m2 = ev_msg("n3-3", "1@c.us", "after the hide",
                           ui_msg_ts_from_local(0, 9, 32), false, true);
    sync_apply(&m2);
    chat_uid_t isam = model_chat_uid_by_id("1@c.us");
    ui_chat_t row;
    bool sms;
    CHECK(isam >= 0 && model_chat_get(isam, &row, &sms) == 0 &&
          row.unread == 1,
          "notif3: after the page hides, the chat badges again");

    /* A live reset clears the open state too. */
    model_chats_set_open("1@c.us");
    test_sync_reset();
    CHECK(!model_chat_is_open("1@c.us"),
          "notif3: a rebuilt store has no open chat");
}

/* NOTIF-5 + NOTIF-6 (spec §4): a badging arrival requests sound and
 * vibration through the HAL seam — the simulator records the requests. A
 * muted chat keeps NOTIF-1 (the badge) but suppresses the requests. */
void test_notif5_6_notify_and_mute(void)
{
    test_sync_reset();
    hal_notify_clear_log();
    tr_event_t sam = ev_chat("1@c.us", "Sam");
    sync_apply(&sam);
    tr_event_t dad = ev_chat("123@c.us", "Dad");
    sync_apply(&dad);

    /* Unmuted: sound + vibration, in that order. */
    tr_event_t m = ev_msg("n5-1", "1@c.us", "hello",
                          ui_msg_ts_from_local(0, 9, 30), false, true);
    sync_apply(&m);
    CHECK(hal_notify_log_count() == 2,
          "notif5: a badging message requests sound + vibration");
    CHECK(hal_notify_log_at(0) == HAL_NOTIFY_SOUND &&
          hal_notify_log_at(1) == HAL_NOTIFY_VIBRATE,
          "notif5: sound first, then vibration");

    /* Mute Dad: the badge still rises (NOTIF-1 stands), the seam is quiet. */
    chat_uid_t idad = model_chat_uid_by_id("123@c.us");
    model_chat_set_muted(idad, true);
    CHECK(model_chat_is_muted(idad), "notif6: Dad is muted");
    hal_notify_clear_log();
    tr_event_t d = ev_msg("n5-2", "123@c.us", "hey",
                          ui_msg_ts_from_local(0, 9, 31), false, true);
    sync_apply(&d);
    chat_uid_t fdad = model_chat_uid_by_id("123@c.us");
    ui_chat_t row;
    bool sms;
    CHECK(fdad >= 0 && model_chat_get(fdad, &row, &sms) == 0 &&
          row.unread == 1,
          "notif6: a muted chat still badges");
    CHECK(hal_notify_log_count() == 0,
          "notif6: a muted chat makes no sound");

    /* The other chat is unaffected. */
    hal_notify_clear_log();
    tr_event_t m2 = ev_msg("n5-3", "1@c.us", "again",
                           ui_msg_ts_from_local(0, 9, 32), false, true);
    sync_apply(&m2);
    CHECK(hal_notify_log_count() == 2,
          "notif6: an unmuted chat still notifies");

    /* Our own messages never badge and never notify. */
    hal_notify_clear_log();
    tr_event_t sent = ev_msg("n5-4", "1@c.us", "me too",
                             ui_msg_ts_from_local(0, 9, 33), true, true);
    sync_apply(&sent);
    CHECK(hal_notify_log_count() == 0,
          "notif5: an outgoing message is silent");
}

/* NOTIF-6 across a restart: the mute flag is row state — it rides the CHAT
 * event and the ROW record like the curation flags, so a reboot restores
 * it instead of silently re-arming the chat's ringer. */
void test_notif6_mute_persists(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    CHECK(store_init() == 0, "notif6r: fresh store");

    tr_event_t dad = ev_chat("123@c.us", "Dad");
    sync_apply(&dad);
    /* The backend announces the mute as row state (a CHAT event). */
    tr_event_t mute = ev_chat("123@c.us", "Dad");
    mute.muted = true;
    sync_apply(&mute);
    chat_uid_t idad = model_chat_uid_by_id("123@c.us");
    CHECK(model_chat_is_muted(idad), "notif6r: the mute applied");

    store_test_reboot();
    idad = model_chat_uid_by_id("123@c.us");
    CHECK(idad >= 0 && model_chat_is_muted(idad),
          "notif6r: the mute survived the restart");

    /* The ROW record carries it too: a local mute round-trips. */
    model_chat_set_muted(idad, false);
    CHECK(store_journal_row(idad) == 0, "notif6r: the unmute journaled");
    store_test_reboot();
    idad = model_chat_uid_by_id("123@c.us");
    CHECK(idad >= 0 && !model_chat_is_muted(idad),
          "notif6r: the unmute survived the restart");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

void test_store_replay(void)
{
    ui_chat_t row;
    bool rsms;
    store_set_path(TEST_STORE_PATH);
    store_test_reset();

    CHECK(store_init() == 0, "store: a fresh device restores nothing");
    CHECK(store_ready(), "store: ready after init");

    /* A WhatsApp chat and an SMS chat: the journalled events are the same
     * kind, which is the issue's point ("a message is a message"). */
    tr_event_t e = ev_chat("c1", "Sam");
    snprintf(e.last, sizeof e.last, "see you");
    snprintf(e.time, sizeof e.time, "09:30");
    e.unread = 2;
    e.favorite = true;
    sync_apply(&e);

    tr_event_t sms = ev_chat("sms1", "+972501234567");
    sms.sms = true;
    sync_apply(&sms);

    e = ev_msg("m1", "c1", "hello there", ui_msg_ts_from_local(0, 9, 30),
               false, true);
    sync_apply(&e);
    e = ev_msg("m2", "c1", "mine", ui_msg_ts_from_local(0, 9, 31), true, false);
    sync_apply(&e);
    e = ev_msg("s1", "sms1", "code 4411", ui_msg_ts_from_local(0, 9, 40),
               false, true);
    sync_apply(&e);

    tr_event_t a;
    memset(&a, 0, sizeof a);
    a.kind = TR_EV_ACK;
    snprintf(a.chat_id, sizeof a.chat_id, "c1");
    snprintf(a.msg_id, sizeof a.msg_id, "m2");
    a.ack = UI_MSG_ACK_DEVICE;
    sync_apply(&a);

    size_t before = 0;
    msg_store_service_sync();   /* drain the WAL mirror to the file */
    CHECK(store_log_size(&before) == 0 && before > 0,
          "store: events reach the journal");
    CHECK(store_errors() == 0, "store: no journal errors");

    /* Reboot with no transport at all. */
    store_test_reboot();

    CHECK(model_chats_live_count() == 2, "store: both chats restored");
    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 2,
          "store: list renders from the cache");
    chat_uid_t i1 = model_chat_uid_by_id("c1");
    chat_uid_t isms = model_chat_uid_by_id("sms1");
    CHECK(i1 != DP_CHAT_UID_NONE && isms != DP_CHAT_UID_NONE, "store: ids restored");
    CHECK(model_chat_get(i1, &row, &rsms) == 0 && strcmp(row.name, "Sam") == 0,
          "store: name restored");
    /* CHAT said 2, then the fresh incoming m1 raised it to 3. */
    CHECK(model_chat_get(i1, &row, &rsms) == 0 && row.unread == 3,
          "store: unread restored (row state)");
    CHECK(model_chat_get(i1, &row, &rsms) == 0 && row.favorite,
          "store: curation flags restored");
    CHECK(model_chat_get(i1, &row, &rsms) == 0 && strcmp(row.last, "mine") == 0,
          "store: snippet restored");
    CHECK(ui_chat_is_sms(isms), "store: the SMS flag survives a reboot");

    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(i1, &msgs) == 0 && msgs.count == 2,
          "store: messages restored");
    CHECK(strcmp(msgs.msgs[0].body, "hello there") == 0,
          "store: message body restored");
    CHECK(msgs.msgs[1].mine && msgs.msgs[1].ack == UI_MSG_ACK_DEVICE,
          "store: mine + ack restored");

    /* The live unread bump (not the CHAT count) is reproduced too: open a
     * chat, let a fresh message raise it, reboot, and the badge is back. */
    model_chat_clear_unread(i1);
    e = ev_msg("m3", "c1", "one more", ui_msg_ts_from_local(0, 9, 50),
               false, true);
    sync_apply(&e);
    model_chats_snapshot(&list);
    CHECK(model_chat_get(i1, &row, &rsms) == 0 && row.unread == 1,
          "store: live message bumps unread");
    store_test_reboot();
    model_chats_snapshot(&list);
    i1 = model_chat_uid_by_id("c1");
    CHECK(model_chat_get(i1, &row, &rsms) == 0 && row.unread == 1,
          "store: the bump survives a reboot");

    /* Replay must not journal itself: the log does not grow on boot. */
    size_t after_boot = 0, after_second = 0;
    store_log_size(&after_boot);
    store_test_reboot();
    store_log_size(&after_second);
    CHECK(after_boot == after_second, "store: replay does not re-journal");

    /* F5b: no compaction — the paged store never rewrites history. The
     * list order is the directory's (F5a), stable under every path. */
    CHECK(ui_chat_messages_load(model_chat_uid_by_id("c1"), &msgs) == 0 &&
          msgs.count == 3, "store: compaction keeps the history");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* The fixture path (demo/golden/web) must never cache invented chats into
 * the user journal. A live transport keeps journaling. */
void test_store_fixture_journal_disabled(void)
{
    /* Live behaviour first: events journal. */
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    CHECK(store_init() == 0, "store: fixture-disabled: fresh store (live)");
    tr_event_t c0 = ev_chat("c0", "Dana");
    sync_apply(&c0);
    /* F5b: the journal is the WAL; the worker (here: the test's service
     * point) drains it within 500 ms of bus idle. */
    msg_store_service_sync();
    size_t live_size = 0;
    store_log_size(&live_size);
    CHECK(live_size > 0, "store: fixture-disabled: live journaling works");

    /* The fixture path: journaling off, the invented chat applies to RAM only. */
    store_test_reset();
    store_set_journaling(false);
    CHECK(store_init() == 0, "store: fixture-disabled: fresh store (fixture)");
    tr_event_t f = ev_chat("fx0", "Family");
    snprintf(f.last, sizeof f.last, "Dinner at 7, bring bread");
    snprintf(f.time, sizeof f.time, "20:31");
    sync_apply(&f);
    tr_event_t fm = ev_msg("fx0-0", "fx0", "dinner at 7",
                           ui_msg_ts_from_local(0, 20, 31), false, true);
    sync_apply(&fm);
    msg_store_service_sync();
    size_t fixture_size = 0;
    store_log_size(&fixture_size);
    CHECK(fixture_size == 0,
          "store: fixture-disabled: invented chats are not cached");
    /* The model still holds the fixture state — only the journal is off. */
    CHECK(model_chat_uid_by_id("fx0") >= 0,
          "store: fixture-disabled: fixture chats still show in RAM");

    /* store_journal_row is off too (row-only changes: badge bumps). */
    CHECK(store_journal_row(model_chat_uid_by_id("fx0")) == 1,
          "store: fixture-disabled: row journaling is off too");

    /* Re-enabling restores the live path. */
    store_set_journaling(true);
    tr_event_t c2 = ev_chat("c2", "Sam");
    sync_apply(&c2);
    msg_store_service_sync();
    size_t re_size = 0;
    store_log_size(&re_size);
    CHECK(re_size > 0, "store: fixture-disabled: re-enabled journaling works");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* Option B, second half: a journal an OLDER build wrote already holds the
 * fixture's invented chats (fx0..fx10 + their messages). Replay must not
 * resurrect them as live conversations, and one boot must scrub the file so
 * they never come back. Real records in the same journal must survive. */
void test_store_drops_fixture_era_records(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_set_journaling(true);
    CHECK(store_init() == 0, "store-foreign: fresh store");

    /* A real chat, then a fixture chat — exactly what the polluted journal
     * looked like (which is why the demo showed Family/Sam as live chats). */
    tr_event_t e = ev_chat("9725081234@c.us", "9725081234");
    sync_apply(&e);
    e = ev_msg("real-m1", "9725081234@c.us", "e2e probe",
               ui_msg_ts_from_local(0, 12, 25), false, true);
    sync_apply(&e);

    tr_event_t f = ev_chat("fx4", "Family");
    snprintf(f.last, sizeof f.last, "Dinner at 7, bring bread");
    snprintf(f.time, sizeof f.time, "20:31");
    f.unread = 3;
    sync_apply(&f);
    f = ev_msg("fx4-3", "fx4", "Dinner at 7, bring bread",
               ui_msg_ts_from_local(0, 20, 31), false, true);
    sync_apply(&f);
    /* fx4-3 looks like a fixture id too ("fx" + digits + "-" + digits). */
    f = ev_msg("fx4", "fx4", "bare fixture id", ui_msg_ts_from_local(0, 20, 32),
               false, true);
    sync_apply(&f);

    msg_store_service_sync();   /* F5b: drain the WAL so it is on disk */
    size_t polluted = 0;
    store_log_size(&polluted);
    CHECK(polluted > 0 && store_foreign_records() == 0,
          "store-foreign: the polluted journal is on disk");

    /* Reboot: the fixture rows are refused, the real ones replay, and the
     * file is rewritten without the invented records. */
    store_test_reboot();
    CHECK(store_foreign_records() >= 3,
          "store-foreign: every fixture-era record is counted and dropped");
    CHECK(model_chat_uid_by_id("fx4") == DP_CHAT_UID_NONE,
          "store-foreign: the invented chat is not restored");
    CHECK(model_chat_uid_by_id("9725081234@c.us") != DP_CHAT_UID_NONE,
          "store-foreign: the real chat still replays");
    ui_chat_msgs_t msgs;
    chat_uid_t ri = model_chat_uid_by_id("9725081234@c.us");
    CHECK(ui_chat_messages_load(ri, &msgs) == 0 && msgs.count == 1 &&
          strcmp(msgs.msgs[0].body, "e2e probe") == 0,
          "store-foreign: the real message still replays");

    /* The scrub is on disk, not just in RAM: the recovery rewrite (the
     * WAL's torn-tail repair, extended to fixture refusals) zeroed the
     * rejected slots, so no fixture id survives in the file. The WAL is
     * a fixed-size circular image, so the size no longer shrinks. */
    static uint8_t buf[64 * 1024];
    size_t got = 0, now = 0;
    store_log_size(&now);
    CHECK(now > 0 &&
          hal_storage_read_file(HAL_STORAGE_USER, TEST_STORE_PATH, buf,
                                sizeof buf, &got) == 0 && got == now,
          "store-foreign: the journal was scrubbed");
    bool saw_fx = false;
    for (size_t i = 0; i + 3 <= got; i++) {
        if (buf[i] == 'f' && buf[i + 1] == 'x' &&
            buf[i + 2] >= '0' && buf[i + 2] <= '9') {
            saw_fx = true;
            break;
        }
    }
    CHECK(!saw_fx, "store-foreign: no fixture id survives in the journal");

    /* A second boot is clean: nothing is dropped, nothing changes. */
    store_test_reboot();
    CHECK(store_foreign_records() == 0, "store-foreign: the second boot is clean");
    CHECK(model_chat_uid_by_id("fx4") == DP_CHAT_UID_NONE,
          "store-foreign: and the invented chat stays gone");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* Host fault-injection seams (host/src/hal_stubs.c), #41 B7: cut a write in
 * half, make a short read an error, and report a replaceable-size limit. */
void hal_storage_test_cut_writes(int n);
void hal_storage_test_strict_read(int on);
void hal_storage_test_set_capacity(size_t bytes);

/* F5b: the WAL is circular, so a power cut leaves ONE slot half-written
 * and the slots after it may be OLDER records — "stop at the first bad
 * slot" is wrong. Every slot carries its own CRC; a torn slot is skipped,
 * never guessed at, and the rename-atomic repair zeroes it so the next
 * append lands on a clean boundary. */
void test_store_torn_tail(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("c1");
    e = ev_msg("m1", "c1", "first", ui_msg_ts_from_local(0, 8, 0), false, true);
    sync_apply(&e);
    /* m1's record and page are durable. */
    msg_store_service_sync();

    e = ev_msg("m2", "c1", "second", ui_msg_ts_from_local(0, 8, 1), false, true);
    sync_apply(&e);
    /* Power cut in the middle of m2's WAL slot: the next write (the
     * drain of m2's slot) lands half-written. */
    hal_storage_test_cut_writes(1);
    msg_store_service_sync();
    hal_storage_test_cut_writes(0);

    /* Raw reboot — a serviced one would repair the very slot under test.
     * m1 survives (whole slot, page on SD); m2's torn slot is skipped. */
    store_test_reboot_raw();
    CHECK(model_chats_live_count() == 1,
          "store: the chat survives a torn WAL slot");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "store: only the checksummed records are replayed");
    CHECK(msgs.count == 1 && strcmp(msgs.msgs[0].body, "first") == 0,
          "store: the torn (newest) record is dropped");

    /* The repair (wal.log.repair + rename) zeroed the torn slot, so the
     * next append lands on a boundary and a second reboot sees it. */
    e = ev_msg("m9", "c1", "after the cut", ui_msg_ts_from_local(0, 8, 5),
               false, true);
    sync_apply(&e);
    msg_store_service_sync();
    store_test_reboot_raw();
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 2,
          "store: appends after a repaired WAL replay too");
    CHECK(msgs.count == 2 && strcmp(msgs.msgs[1].body, "after the cut") == 0,
          "store: the post-repair append is the newest");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* Host fault-injection seams (host/src/hal_stubs.c), #41 B7: cut a write in
 * half, make a short read an error, and report a replaceable-size limit. */
void hal_storage_test_cut_writes(int n);
void hal_storage_test_strict_read(int on);
void hal_storage_test_set_capacity(size_t bytes);

/* #41 B7 defect 1: repairing a torn WAL must never truncate the only
 * copy. The recovery's repair writes under wal.log.repair and renames it
 * in — a cut DURING the repair leaves the old log intact, so the next
 * boot repairs again and nothing is lost. */
void test_store_repair_atomic(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("c1");
    e = ev_msg("m1", "c1", "first", ui_msg_ts_from_local(0, 8, 0), false, true);
    sync_apply(&e);
    msg_store_service_sync();   /* m1's slot + page on disk */

    e = ev_msg("m2", "c1", "second", ui_msg_ts_from_local(0, 8, 1), false, true);
    sync_apply(&e);
    hal_storage_test_cut_writes(1);   /* tear m2's WAL slot */
    msg_store_service_sync();
    hal_storage_test_cut_writes(0);

    /* Boot with the repair's own write cut in half. */
    hal_storage_test_cut_writes(1);
    store_test_reboot_raw();
    hal_storage_test_cut_writes(0);

    /* The failed repair left the old WAL untouched: m1 still replays
     * (whole slot; the torn m2 slot is skipped by CRC). */
    CHECK(model_chats_live_count() == 1,
          "store-repair: replay is unaffected by the failed repair");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 1,
          "store-repair: the intact record survives a failed repair");
    CHECK(msgs.count == 1 && strcmp(msgs.msgs[0].body, "first") == 0,
          "store-repair: the surviving record is right");

    /* The next boot, uninterrupted, repairs for real: the torn slot is
     * zeroed, and the store appends cleanly afterwards. */
    store_test_reboot_raw();
    e = ev_msg("m3", "c1", "third", ui_msg_ts_from_local(0, 8, 2), false, true);
    sync_apply(&e);
    msg_store_service_sync();
    store_test_reboot_raw();
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 2,
          "store-repair: the repaired WAL appends and replays");

    size_t junk = 1;
    CHECK(hal_storage_size(HAL_STORAGE_USER, TEST_STORE_PATH ".repair",
                           &junk) != 0,
          "store-repair: no stale .repair survives");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* #41 B7 defect 3: NVS is a key-value store, not a filesystem (64 KB partition,
 * ~60 KB per value, and a replace needs two copies). The store asks the backend
 * how large a file it can hold and replace, and refuses when the answer cannot
 * hold the journal — instead of failing appends halfway through the day. */

/* #41 B7's second half, on the paged store: the SD card goes away
 * mid-flight. The WAL (Tier 0 flash) keeps landing; the sealed-page
 * write fails and STAYS QUEUED — a failed page write never drops the
 * page. The reinserted card drains the queue, and a reboot serves the
 * full history. Nothing is lost, nothing is fabricated. */
void test_store_mid_write_eject_keeps_records(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("c1", "Sam");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("c1");
    /* 12 messages fill page 0; the 13th seals it (SEAL_QUEUED) and
     * starts page 1. */
    for (int i = 0; i < 13; i++) {
        char id[8], body[16];
        snprintf(id, sizeof id, "m%d", i);
        snprintf(body, sizeof body, "msg %d", i);
        e = ev_msg(id, "c1", body, ui_msg_ts_from_local(0, 8, i), false, true);
        sync_apply(&e);
    }

    /* The card goes away, then the worker runs: the WAL slots land on
     * flash, the sealed page 0 write fails and stays queued. */
    storage_device_sd_eject();
    msg_store_service_sync();

    /* m12 and the whole page-0 seal queue are not lost: staging + the
     * WAL mirror still hold them, and the facade serves from RAM. */
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 13,
          "mid-eject: the unflushed history is still served from RAM");

    /* The card comes back: the next flush seals page 0 for real, and a
     * reboot sees all 13 (the WAL carries m12 either way). */
    storage_device_set_config(0, 0, 1, 0, NULL);
    msg_store_service_sync();
    store_test_reboot_raw();
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 13,
          "mid-eject: the reinserted card serves the full history");
    bool ordered = true;
    for (int i = 1; i < msgs.count; i++) {
        if (msgs.msgs[i - 1].ts > msgs.msgs[i].ts) {
            ordered = false;
        }
    }
    CHECK(ordered && msgs.count == 13 &&
          strcmp(msgs.msgs[0].body, "msg 0") == 0 &&
          strcmp(msgs.msgs[12].body, "msg 12") == 0,
          "mid-eject: order and bodies survive the eject");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}
/* sortable, local-rendered, no day clamp.                              */
/* ------------------------------------------------------------------ */

void test_message_ts(void)
{
    ui_message_t m[3];
    memset(m, 0, sizeof m);
    /* Deliberately out of order: yesterday first, then two today. */
    m[0].ts = ui_msg_ts_from_local(1, 18, 5);
    m[0].body[0] = 'a';
    m[1].ts = ui_msg_ts_from_local(0, 9, 12);
    m[1].body[0] = 'b';
    m[2].ts = ui_msg_ts_from_local(0, 9, 30);
    m[2].body[0] = 'c';
    CHECK(m[0].ts < m[1].ts && m[1].ts < m[2].ts,
          "ts: a day apart is a real gap (no day*1440 folding)");

    model_messages_reset();
    chat_uid_t cid = chat_uid_synthetic(0);
    model_messages_set(cid, m, 3);
    ui_chat_msgs_t out;
    CHECK(ui_chat_messages_load(cid, &out) == 0 && out.count == 3,
          "ts: three messages stored");
    CHECK(out.msgs[0].ts == m[0].ts && out.msgs[1].ts == m[1].ts &&
          out.msgs[2].ts == m[2].ts,
          "ts: store order is oldest -> newest");

    /* Display: today is bare HH:MM, yesterday says so, older counts days. */
    char buf[24];
    ui_msg_time_fmt(ui_msg_ts_from_local(0, 9, 30), buf, sizeof buf);
    CHECK(strcmp(buf, "09:30") == 0, "ts: today formats HH:MM");
    ui_msg_time_fmt(ui_msg_ts_from_local(1, 18, 5), buf, sizeof buf);
    CHECK(strcmp(buf, "yest 18:05") == 0, "ts: yesterday formats yest HH:MM");
    ui_msg_time_fmt(ui_msg_ts_from_local(3, 7, 0), buf, sizeof buf);
    CHECK(strcmp(buf, "3 d 07:00") == 0, "ts: older formats N d HH:MM");
    /* The old uint16 scale capped at 44 days; 400 days must still read. */
    ui_msg_time_fmt(ui_msg_ts_from_local(400, 12, 0), buf, sizeof buf);
    CHECK(strncmp(buf, "400 d 12:00", 11) == 0, "ts: no 44-day clamp");

    /* Divider: a day change, a >10 min gap, and neither. */
    ui_message_t a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.ts = ui_msg_ts_from_local(0, 9, 12);
    b.ts = ui_msg_ts_from_local(0, 9, 15);
    CHECK(!ui_msg_needs_divider(&a, &b), "ts: 3 min apart -> no divider");
    b.ts = ui_msg_ts_from_local(0, 9, 30);
    CHECK(ui_msg_needs_divider(&a, &b), "ts: 18 min gap -> divider");
    b.ts = ui_msg_ts_from_local(0, 9, 12);
    CHECK(!ui_msg_needs_divider(&a, &b), "ts: same instant -> no divider");
    /* Midnight: 4 minutes apart, but a different local day. */
    a.ts = ui_msg_ts_from_local(1, 23, 58);
    b.ts = ui_msg_ts_from_local(0, 0, 2);
    CHECK(ui_msg_needs_divider(&a, &b), "ts: day change -> divider");

    model_messages_reset();
}

/* ------------------------------------------------------------------ */
/* model/messages — out-of-order append into a FULL chat (#41 B1).       */
/* Before the fix this overflowed msgs[] by one element (304 B),        */
/* smashing s->count and the neighbouring slot; under ASan it is a      */
/* global-buffer-overflow abort.                                         */
/* F5b: the ring is gone — no cap, no eviction. 24 messages are two full
 * pages; the store grows, the window serves the newest slice, and the
 * read contract is chronological (ts, then arrival seq for ties). The
 * old test's eviction assertions are replaced by their honest opposites:
 * nothing is ever dropped, and the oldest message stays addressable
 * through a before_seq window. */
void test_messages_append_full(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    msg_store_init();
    chat_uid_t cidA = chat_uid_synthetic(0);
    chat_uid_t cidB = chat_uid_synthetic(1);

    ui_message_t seed[24];
    for (int i = 0; i < 24; i++) {
        memset(&seed[i], 0, sizeof seed[i]);
        seed[i].ts = 1000 + (uint32_t)i * 60;
        snprintf(seed[i].id, sizeof seed[i].id, "m%d", i);
        snprintf(seed[i].body, sizeof seed[i].body, "msg %d", i);
    }
    model_messages_set(cidA, seed, 24);
    /* The production worker flushes the sealed page within 500 ms of
     * bus idle; the test simulates "the worker caught up" so the next
     * append has seal headroom (24 records of staging per chat is the
     * burst ceiling between flushes — by design, not a leak). */
    msg_store_service_sync();

    ui_message_t other;
    memset(&other, 0, sizeof other);
    other.ts = 2000;
    snprintf(other.id, sizeof other.id, "o1");
    snprintf(other.body, sizeof other.body, "neighbour");
    model_messages_set(cidB, &other, 1);

    ui_chat_msgs_t out;

    /* 1) The fresh store: 24 messages, chronological, two pages. */
    CHECK(ui_chat_messages_load(cidA, &out) == 0 && out.count == 24,
          "append-full: 24 messages load");
    CHECK(out.count == 24 && strcmp(out.msgs[0].id, "m0") == 0 &&
          strcmp(out.msgs[23].id, "m23") == 0,
          "append-full: the window spans both pages, in order");

    /* 2) A mid-ts arrival sorts into place; the newest-24 window now
     * holds m1..m23 + late (m0 aged out of the WINDOW, not the store). */
    ui_message_t late;
    memset(&late, 0, sizeof late);
    late.ts = 1000 + 4 * 60 + 30;
    snprintf(late.id, sizeof late.id, "late");
    snprintf(late.body, sizeof late.body, "late arrival");
    CHECK(model_messages_append(cidA, &late) == 0,
          "append-full: mid insert returns 0");
    CHECK(ui_chat_messages_load(cidA, &out) == 0, "append-full: load ok");
    CHECK(out.count == 24, "append-full: the window is the newest 24");
    CHECK(out.count == 24 && strcmp(out.msgs[0].id, "m1") == 0,
          "append-full: m1 is the oldest in the window");
    CHECK(out.count == 24 && strcmp(out.msgs[4].id, "late") == 0,
          "append-full: the newcomer sorts by ts into place");
    CHECK(out.count == 24 && strcmp(out.msgs[5].id, "m5") == 0,
          "append-full: m5 follows the insert");
    CHECK(out.count == 24 && strcmp(out.msgs[23].id, "m23") == 0,
          "append-full: newest intact");

    /* 3) m0 is still addressable — a before_seq window walks back. */
    dp_msg_window_t w;
    CHECK(test_acquire_window(cidA, 2, 24, &w) == DP_WIN_OK,
          "append-full: the oldest window opens");
    CHECK(w.count == 1 && strcmp(w.recs[0].id, "m0") == 0,
          "append-full: m0 survived — nothing was evicted");
    msg_store_release_window(&w);

    /* 4) Older than everything: appended (never dropped), sorts to the
     * front of the chronological window. */
    ui_message_t ancient;
    memset(&ancient, 0, sizeof ancient);
    ancient.ts = 500;
    snprintf(ancient.id, sizeof ancient.id, "ancient");
    CHECK(model_messages_append(cidA, &ancient) == 0,
          "append-full: oldest insert returns 0");
    CHECK(ui_chat_messages_load(cidA, &out) == 0 && out.count == 24,
          "append-full: load ok 2");
    CHECK(out.count == 24 && strcmp(out.msgs[0].id, "ancient") == 0,
          "append-full: the ancient message sorts to the front");

    /* 5) Newer than the newest: at the tail of the chronological order. */
    ui_message_t newer;
    memset(&newer, 0, sizeof newer);
    newer.ts = 1000 + 24 * 60;
    snprintf(newer.id, sizeof newer.id, "newer");
    CHECK(model_messages_append(cidA, &newer) == 0,
          "append-full: tail insert returns 0");
    CHECK(ui_chat_messages_load(cidA, &out) == 0 && out.count == 24,
          "append-full: load ok 3");
    CHECK(out.count == 24 && strcmp(out.msgs[23].id, "newer") == 0,
          "append-full: newer at the tail");

    /* 6) The neighbouring chat survived every append. */
    ui_chat_msgs_t nout;
    CHECK(ui_chat_messages_load(cidB, &nout) == 0 && nout.count == 1,
          "append-full: neighbouring chat intact");
    CHECK(nout.count == 1 && strcmp(nout.msgs[0].id, "o1") == 0,
          "append-full: neighbour's message untouched");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* ------------------------------------------------------------------ */
/* F5b — the paged message store: record/page freeze, 5,000-message    */
/* windows across page boundaries, Hebrew body spill, the 16-chat      */
/* tail mirror, and the flush discipline.                              */
/* ------------------------------------------------------------------ */

/* The frozen record (dp_msg_rec.h): 340 B, CRC-protected. A record
 * whose CRC does not check out is DROPPED, never guessed at. */
void test_msg_rec_freeze(void)
{
    dp_msg_rec_t r;
    memset(&r, 0, sizeof r);
    r.ts = 1730000000u;
    r.msg_seq = 7;
    snprintf(r.id, sizeof r.id, "REC1234567890ABCDEFGH");
    snprintf(r.reply_to_id, sizeof r.reply_to_id, "REPLY1234567890ABCDEF");
    snprintf(r.reply_preview, sizeof r.reply_preview, "the quoted text");
    snprintf(r.from, sizeof r.from, "Dana");
    snprintf(r.body, sizeof r.body, "hello \xc3\xa9\xc3\xa0 world");
    r.ack = UI_MSG_ACK_FAILED;
    r.flags = DP_MSG_FLAG_MINE;
    r.media_dur_sec = 0;
    r.media_size_bytes = 0;
    dp_msg_rec_seal(&r);
    CHECK(dp_msg_rec_ok(&r), "rec: a sealed record checks out");

    /* Every byte is CRC-covered: one flipped bit anywhere drops it. */
    dp_msg_rec_t bad;
    memcpy(&bad, &r, sizeof r);
    bad.body[3] ^= 0x01u;
    CHECK(!dp_msg_rec_ok(&bad), "rec: a corrupted body is rejected");
    memcpy(&bad, &r, sizeof r);
    bad.id[5] ^= 0x80u;
    CHECK(!dp_msg_rec_ok(&bad), "rec: a corrupted id is rejected");
    memcpy(&bad, &r, sizeof r);
    bad.ts ^= 0x00000100u;
    CHECK(!dp_msg_rec_ok(&bad), "rec: a corrupted ts is rejected");
    memcpy(&bad, &r, sizeof r);
    bad.media_size_bytes = 400;
    CHECK(!dp_msg_rec_ok(&bad), "rec: a corrupted media size is rejected");
    memcpy(&bad, &r, sizeof r);
    bad.ack = 1;
    CHECK(!dp_msg_rec_ok(&bad), "rec: a corrupted ack is rejected");

    /* A never-written (zeroed) slot is never mistaken for data: its
     * CRC field alone is zero, the computed one is not. */
    dp_msg_rec_t zero;
    memset(&zero, 0, sizeof zero);
    CHECK(!dp_msg_rec_ok(&zero), "rec: a zeroed slot fails its CRC");

    /* The LOCAL ack scale (254/255) survives the record byte as-is —
     * the roadmap's 1-bit field was widened to a full byte (the report
     * flags this deviation). */
    dp_msg_rec_t a;
    memset(&a, 0, sizeof a);
    a.ack = UI_MSG_ACK_LOCAL;
    dp_msg_rec_seal(&a);
    CHECK(dp_msg_rec_ok(&a) && a.ack == 254, "rec: the LOCAL ack scale");
    a.ack = UI_MSG_ACK_FAILED;
    CHECK(a.ack == 255, "rec: the FAILED ack scale");

    /* The page: 16 B header + 12 x 340 B. Records travel through
     * memcpy — the buffer may carry any alignment (ASan/UBSan rule). */
    static DP_BIG_BSS uint8_t page[DP_MSG_PAGE_BYTES];
    memset(page, 0, sizeof page);
    for (uint16_t i = 0; i < DP_MSG_REC_PER_PAGE; i++) {
        dp_msg_rec_t rec;
        memset(&rec, 0, sizeof rec);
        rec.ts = 1730000000u + i;
        rec.msg_seq = i + 1;
        snprintf(rec.id, sizeof rec.id, "PGREC%04u", (unsigned)i);
        snprintf(rec.body, sizeof rec.body, "page record %u", (unsigned)i);
        dp_msg_rec_seal(&rec);
        memcpy(page + DP_MSG_PAGE_HDR + (size_t)i * sizeof rec, &rec,
               sizeof rec);
    }
    dp_chat_page_seal(page, 3, DP_MSG_REC_PER_PAGE);
    dp_chat_page_hdr_t h;
    memcpy(&h, page, sizeof h);
    CHECK(h.magic == DP_MSG_PAGE_MAGIC && h.page_no == 3 &&
          h.version == DP_MSG_PAGE_VERSION && h.count == DP_MSG_REC_PER_PAGE,
          "page: the header carries magic, number, version, count");
    CHECK(h.crc32 == dp_chat_page_crc(page), "page: the CRC covers the area");

    bool all_ok = true;
    for (uint16_t i = 0; i < DP_MSG_REC_PER_PAGE; i++) {
        dp_msg_rec_t rec;
        memcpy(&rec, page + DP_MSG_PAGE_HDR + (size_t)i * sizeof rec,
               sizeof rec);
        if (!dp_msg_rec_ok(&rec) || rec.msg_seq != i + 1) {
            all_ok = false;
            break;
        }
    }
    CHECK(all_ok, "page: every record round-trips through memcpy");

    /* One flipped record byte breaks the page CRC. */
    page[DP_MSG_PAGE_HDR + 100] ^= 0x01u;
    dp_chat_page_hdr_t h2;
    memcpy(&h2, page, sizeof h2);
    CHECK(h2.crc32 != dp_chat_page_crc(page),
          "page: a corruption breaks the page CRC");

    /* A partially filled page seals with its real count. */
    memset(page, 0, sizeof page);
    dp_chat_page_seal(page, 0, 5);
    dp_chat_page_hdr_t h3;
    memcpy(&h3, page, sizeof h3);
    CHECK(h3.count == 5 && h3.crc32 == dp_chat_page_crc(page),
          "page: a partial page seals with its count");
}

/* Walk every window of a chat backwards, newest first, and verify the
 * read contract: each window chronological, msg_seq contiguous, bodies
 * intact. Returns the number of records walked; the flags say whether
 * anything broke. */
static int walk_windows(chat_uid_t cid, uint32_t total, bool *order_ok,
                        bool *seq_ok, bool *body_ok)
{
    static DP_BIG_BSS dp_msg_window_t w;
    *order_ok = true;
    *seq_ok = true;
    *body_ok = true;
    uint32_t hi = 0;             /* 0 = the newest window (before_seq is
                                  * exclusive: hi=total would skip seq
                                  * `total` itself) */
    int walked = 0;
    for (int guard = 0; guard < 400; guard++) {
        /* S6/M20a: resolve each window through the worker (the walk is
         * the production read path's retry loop, driven here). */
        dp_win_status_t s = test_acquire_window(cid, hi,
                                                DP_MSG_WINDOW_MAX, &w);
        if (s == DP_WIN_EMPTY || w.count == 0) {
            msg_store_release_window(&w);
            break;                /* reached the bottom */
        }
        if (s != DP_WIN_OK) {
            msg_store_release_window(&w);
            return -walked - 1;   /* MEDIA_ABSENT / unresolved: incomplete */
        }
        for (int i = 0; i < w.count; i++) {
            if (w.recs[i].msg_seq == 0) {
                *seq_ok = false;
                break;
            }
            if (i > 0) {
                if (w.recs[i].ts < w.recs[i - 1].ts) {
                    *order_ok = false;
                }
                if (w.recs[i].msg_seq != w.recs[i - 1].msg_seq + 1) {
                    *seq_ok = false;
                }
            }
            char want[32];
            snprintf(want, sizeof want, "message %u",
                     (unsigned)(w.recs[i].msg_seq - 1));
            if (strcmp(w.recs[i].body, want) != 0) {
                *body_ok = false;
            }
        }
        if (w.first_seq != w.recs[0].msg_seq ||
            w.last_seq != w.recs[w.count - 1].msg_seq) {
            *seq_ok = false;
        }
        walked += w.count;
        uint32_t first = w.first_seq;   /* read before the release */
        msg_store_release_window(&w);
        if (first == 1) {
            break;
        }
        hi = first;
    }
    return walked;
}

/* 5,000 messages in ONE chat: the store pages them (417 pages), the
 * window API serves them across page boundaries in order, a power
 * cycle keeps every record, and not one storage write happens on the
 * calling thread — the UI-thread worst case is a memcpy. */
void test_msg_store_5k(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("big", "Big chat");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("big");
    CHECK(cid != 0, "5k: the chat exists");

    /* Phase 1 — the calling-thread proof: 24 appends fill a chat's
     * whole staging tier (two pages) and touch NO storage. The device
     * wear counter proves it directly: zero writes reached the medium. */
    msg_store_reset_stats();
    uint64_t wear0 = storage_device_wear_writes();
    for (int i = 0; i < 24; i++) {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        char id[DP_MSG_ID_LEN], body[32];
        snprintf(id, sizeof id, "b5k-%04d", i);
        snprintf(body, sizeof body, "message %d", i);
        in.ts = 1730000000u + (uint32_t)i * 7u;
        snprintf(in.id, sizeof in.id, "%s", id);
        in.body = body;
        in.ack = UI_MSG_ACK_READ;
        uint32_t seq = 0;
        CHECK(msg_store_append(cid, &in, &seq) == 0 && seq == (uint32_t)i + 1,
              "5k: the burst append lands");
    }
    msg_store_stats_t st;
    msg_store_stats(&st);
    CHECK(st.worker_writes == 0 && st.ui_thread_writes == 0,
          "5k: 24 appends, zero storage writes on the calling thread");
    CHECK(storage_device_wear_writes() == wear0,
          "5k: the burst wrote nothing to the storage device");

    /* Phase 2 — the remaining 4,976: the staging tier drains every
     * 12 records (the worker "catches up" via the sync seam). */
    for (int i = 24; i < 5000; i++) {
        if ((i % 12) == 0) {
            msg_store_service_sync();
        }
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        char id[DP_MSG_ID_LEN], body[32];
        snprintf(id, sizeof id, "b5k-%04d", i);
        snprintf(body, sizeof body, "message %d", i);
        in.ts = 1730000000u + (uint32_t)i * 7u;
        snprintf(in.id, sizeof in.id, "%s", id);
        in.body = body;
        in.ack = UI_MSG_ACK_READ;
        uint32_t seq = 0;
        int rc = msg_store_append(cid, &in, &seq);
        if (rc != 0) {
            msg_store_service_sync();   /* the worker caught up */
            rc = msg_store_append(cid, &in, &seq);
        }
        if (rc != 0 || seq != (uint32_t)i + 1) {
            CHECK(false, "5k: append lands");
            break;
        }
    }
    msg_store_service_sync();

    /* The full backwards walk, before the power cycle. */
    bool order_ok, seq_ok, body_ok;
    int walked = walk_windows(cid, 5000, &order_ok, &seq_ok, &body_ok);
    CHECK(walked == 5000, "5k: the walk covers all 5,000 records");
    CHECK(order_ok, "5k: every window is chronological");
    CHECK(seq_ok, "5k: msg_seq is contiguous in every window");
    CHECK(body_ok, "5k: every body survives intact");

    /* A window that straddles a page boundary: seq 12|13 sits on
     * pages 0/1 — both pages load into one window. */
    static DP_BIG_BSS dp_msg_window_t w;
    memset(&w, 0, sizeof w);
    dp_win_status_t s = test_acquire_window(cid, 14, 2, &w);
    CHECK(s == DP_WIN_OK && w.count == 2, "5k: a straddling window loads");
    CHECK(w.count == 2 && w.recs[0].msg_seq == 12 &&
          w.recs[1].msg_seq == 13, "5k: the straddle carries seq 12 and 13");
    CHECK(w.n_pages == 2, "5k: the straddling window touched two pages");
    msg_store_release_window(&w);

    msg_store_stats(&st);
    CHECK(st.ui_thread_writes == 0,
          "5k: not one storage write happened on the calling thread");
    CHECK(st.worker_writes > 0 && st.page_flushes >= 400,
          "5k: the worker did the paging (~417 page flushes)");

    /* Re-journal the CHAT row so the reboot's recovery can restore
     * the row (the 5,000 MSG records wrapped the WAL ring). */
    e = ev_chat("big", "Big chat");
    sync_apply(&e);
    msg_store_service_sync();

    /* Power cycle: every record must survive. */
    store_test_reboot();
    CHECK(msg_store_last_seq(cid) == 5000,
          "5k: last_seq survives the reboot");

    walked = walk_windows(cid, 5000, &order_ok, &seq_ok, &body_ok);
    CHECK(walked == 5000, "5k: after the reboot the walk still covers 5,000");
    CHECK(order_ok && seq_ok && body_ok,
          "5k: after the reboot every window is intact");

    /* The newest window after the reboot. */
    memset(&w, 0, sizeof w);
    s = test_acquire_window(cid, 0, DP_MSG_WINDOW_MAX, &w);
    CHECK(s == DP_WIN_OK && w.count == 24 && w.first_seq == 4977 &&
          w.last_seq == 5000, "5k: the newest window after reboot");
    CHECK(w.count == 24 &&
          strcmp(w.recs[23].body, "message 4999") == 0,
          "5k: the newest body after reboot");
    msg_store_release_window(&w);

    /* The facade serves the newest window to the chat view. */
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 24,
          "5k: the facade loads 24 after reboot");
    CHECK(msgs.count == 24 && msgs.msgs[0].ts <= msgs.msgs[23].ts,
          "5k: the facade window is chronological");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* Body spill (§34 R3): a ~400-byte Hebrew text spills to a side
 * object; the record carries a UTF-8-safe prefix + the FULL length;
 * the round-trip is exact; with the SD ejected the caller gets the
 * prefix + an explicit truncation marker — never a silent cut. */
void test_msg_body_spill(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    /* ~200 Hebrew characters (~400 UTF-8 bytes) — the 3-part SMS the
     * roadmap asks for. Built from a repeated base phrase. */
    static char heb[1200];
    size_t n = 0;
    /* "שלוש עשרה דרכים לבדוק את המסלול " (32 chars, 58 UTF-8 bytes)
     * repeated: ~203 chars / ~406 bytes — the 3-part SMS of §34 R3. */
    const char *base =
        "\xd7\xa9\xd7\x9c\xd7\x95\xd7\xa9\x20\xd7\xa2\xd7\xa9\xd7\xa8\xd7\x94"
        "\x20\xd7\x93\xd7\xa8\xd7\x9b\xd7\x99\xd7\x9d\x20\xd7\x9c\xd7\x91"
        "\xd7\x93\xd7\x95\xd7\xa7\x20\xd7\x90\xd7\xaa\x20\xd7\x94\xd7\x9e"
        "\xd7\xa1\xd7\x9c\xd7\x95\xd7\x9c\x20";
    while (n + strlen(base) < sizeof heb - 1 && n < 360) {
        memcpy(heb + n, base, strlen(base));
        n += strlen(base);
    }
    heb[n] = '\0';
    size_t blen = strlen(heb);
    CHECK(blen > 215 && blen <= 420, "spill: the text is ~400 UTF-8 bytes");

    tr_event_t e = ev_chat("he", "Hebrew");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("he");
    CHECK(cid != 0, "spill: the chat exists");

    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = 1730000500u;
    snprintf(in.id, sizeof in.id, "spill-1");
    in.body = heb;
    in.ack = UI_MSG_ACK_READ;
    uint32_t seq = 0;
    CHECK(msg_store_append(cid, &in, &seq) == 0 && seq == 1,
          "spill: the long append lands");

    /* A 1,025-byte body is refused honestly — never cut. */
    static char big[1100];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    dp_msg_in_t in2;
    memset(&in2, 0, sizeof in2);
    in2.ts = 1730000501u;
    snprintf(in2.id, sizeof in2.id, "spill-big");
    in2.body = big;
    in2.ack = UI_MSG_ACK_READ;
    uint32_t seq2 = 0;
    CHECK(msg_store_append(cid, &in2, &seq2) == DP_MSG_ENOROOM,
          "spill: an over-max body is refused, never cut");

    /* A 100-byte body stays inline. */
    static char small[128];
    memset(small, 'y', 100);
    small[100] = '\0';
    dp_msg_in_t in3;
    memset(&in3, 0, sizeof in3);
    in3.ts = 1730000502u;
    snprintf(in3.id, sizeof in3.id, "spill-small");
    in3.body = small;
    in3.ack = UI_MSG_ACK_READ;
    uint32_t seq3 = 0;
    CHECK(msg_store_append(cid, &in3, &seq3) == 0 && seq3 == 2,
          "spill: the short append lands");

    msg_store_service_sync();   /* the side object reaches the SD */

    /* The record: SPILL flag + FULL length + a safe prefix. */
    static DP_BIG_BSS dp_msg_window_t w;
    memset(&w, 0, sizeof w);
    dp_win_status_t s = msg_store_acquire_window(cid, 0, 4, &w);
    CHECK(s == DP_WIN_OK && w.count == 2, "spill: the window serves both");
    if (s == DP_WIN_OK && w.count == 2) {
        const dp_msg_rec_t *r = &w.recs[0];
        CHECK(r->msg_seq == 1 && (r->flags & DP_MSG_FLAG_BODY_SPILL) != 0,
              "spill: the record carries the SPILL flag");
        CHECK(r->media_size_bytes == blen,
              "spill: media_size_bytes is the FULL body length");
        size_t plen = strlen(r->body);
        CHECK(plen > 0 && plen <= DP_MSG_BODY_INLINE - 1,
              "spill: the inline prefix fits the record");
        CHECK(plen < blen &&
              ((unsigned char)heb[plen] & 0xC0u) != 0x80u,
              "spill: the cut lands on a code-point boundary");
        const dp_msg_rec_t *r2 = &w.recs[1];
        CHECK((r2->flags & DP_MSG_FLAG_BODY_SPILL) == 0 &&
              strcmp(r2->body, small) == 0,
              "spill: the short body stays inline");
    }
    msg_store_release_window(&w);

    /* The side object exists on the SD at the documented path. */
    char path[64];
    snprintf(path, sizeof path, "wa/body_%08x_1.txt", cid);
    size_t sz = 0;
    CHECK(hal_storage_size(HAL_STORAGE_SD, path, &sz) == 0 && sz == blen,
          "spill: the side object holds the full text");

    /* Exact round-trip. */
    static char out[1200];
    bool trunc = true;
    int got = msg_store_read_body(cid, 1, out, sizeof out, &trunc);
    CHECK(got == (int)blen && !trunc && strcmp(out, heb) == 0,
          "spill: the round-trip is exact");

    /* SD ejected: the prefix is all there is — say so explicitly. */
    storage_device_sd_eject();
    msg_store_stats_t st;
    msg_store_stats(&st);
    uint32_t absent0 = st.spill_absent;
    trunc = false;
    got = msg_store_read_body(cid, 1, out, sizeof out, &trunc);
    storage_device_sd_insert();
    CHECK(trunc && got > 0, "spill: SD-absent marks the cut explicitly");
    CHECK(got == (int)strlen(out) && out[0] == heb[0],
          "spill: SD-absent serves the inline prefix");
    msg_store_stats(&st);
    CHECK(st.spill_absent == absent0 + 1,
          "spill: the absence is counted, never silent");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* The hot tail: the newest 12 messages of the 16 most recently active
 * chats live in /flash/tail_<uid8>.dat. The 17th chat evicts the LRU
 * chat's mirror (the file goes away); with the SD gone the tail still
 * serves the newest messages, and an evicted chat's older history is
 * honestly unavailable — never fabricated (Rule D4). */
void test_msg_tail_mirror(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid[18];
    for (int k = 1; k <= 17; k++) {
        char cid[8], mid[16], body[16];
        snprintf(cid, sizeof cid, "tm%d", k);
        tr_event_t e = ev_chat(cid, cid);
        sync_apply(&e);
        uid[k] = model_chat_uid_by_id(cid);
        CHECK(uid[k] != 0, "tail: the chat exists");
        snprintf(mid, sizeof mid, "tm%d-1", k);
        snprintf(body, sizeof body, "hello %d", k);
        e = ev_msg(mid, cid, body, 1730001000u + (uint32_t)k * 10u,
                   false, true);
        sync_apply(&e);
        msg_store_service_sync();   /* the tail mirror lands per chat */
    }

    /* The 17th chat evicted chat 1's mirror (the LRU). */
    msg_store_stats_t st;
    msg_store_stats(&st);
    CHECK(st.tail_evictions == 1, "tail: the 17th chat evicted one mirror");

    uint32_t listed[24];
    int n_listed = msg_store_tail_list(listed, 24);
    CHECK(n_listed == 16, "tail: 16 mirrors live in staging");
    bool has17 = false, has1 = false;
    for (int i = 0; i < n_listed; i++) {
        if (listed[i] == uid[17]) has17 = true;
        if (listed[i] == uid[1]) has1 = true;
    }
    CHECK(has17, "tail: the newest chat is in the list");
    CHECK(!has1, "tail: the evicted chat is not");

    /* The mirror FILES: 16 present at one page each, the evicted one
     * gone; the newest chat's mirror carries its record. */
    char tp[48];
    int present = 0;
    for (int k = 1; k <= 17; k++) {
        snprintf(tp, sizeof tp, "tail_%08x.dat", uid[k]);
        size_t sz = 0;
        int rc = hal_storage_size(HAL_STORAGE_USER, tp, &sz);
        if (k == 1) {
            CHECK(rc != 0 || sz == 0, "tail: the evicted mirror is gone");
        } else if (rc == 0 && sz == DP_MSG_PAGE_BYTES) {
            present++;
        } else {
            CHECK(false, "tail: a mirror file is missing");
            break;
        }
    }
    CHECK(present == 16, "tail: 16 mirror files on the flash");

    snprintf(tp, sizeof tp, "tail_%08x.dat", uid[17]);
    static uint8_t buf[DP_MSG_PAGE_BYTES];
    size_t got = 0;
    CHECK(hal_storage_read_at(HAL_STORAGE_USER, tp, 0, buf, sizeof buf,
                              &got) == 0 &&
          got == DP_MSG_PAGE_BYTES,
          "tail: the newest mirror reads back");
    dp_chat_page_hdr_t h;
    memcpy(&h, buf, sizeof h);
    CHECK(h.magic == DP_MSG_PAGE_MAGIC && h.count == 1,
          "tail: the mirror is a sealed page");
    dp_msg_rec_t r;
    memcpy(&r, buf + DP_MSG_PAGE_HDR, sizeof r);
    CHECK(dp_msg_rec_ok(&r) && r.msg_seq == 1 &&
          strcmp(r.id, "tm17-1") == 0,
          "tail: the mirror carries the newest record");

    /* SD gone + RAM staging gone: the tail still serves the newest
     * message of the surviving chat... */
    storage_device_sd_eject();
    msg_store_clear_staging();
    static DP_BIG_BSS dp_msg_window_t w;
    memset(&w, 0, sizeof w);
    dp_win_status_t s = msg_store_acquire_window(uid[17], 0, 12, &w);
    CHECK(s == DP_WIN_OK && w.count == 1 && w.recs[0].msg_seq == 1 &&
          strcmp(w.recs[0].id, "tm17-1") == 0,
          "tail: the SD-absent window serves from the mirror");
    msg_store_release_window(&w);

    /* ...while the evicted chat's older history is honestly
     * unavailable — never fabricated. */
    memset(&w, 0, sizeof w);
    s = msg_store_acquire_window(uid[1], 0, 12, &w);
    CHECK(s == DP_WIN_EMPTY && w.count == 0,
          "tail: the evicted chat fabricates nothing");
    storage_device_sd_insert();

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* The flush discipline: bus-quiet debounce (>= 500 ms), the 10 s
 * periodic cap, and the forced (screen-lock) bypass — and the proof
 * that no storage write ever happened on the UI thread. */
void test_msg_flush_discipline(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("fd", "Flush");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("fd");

    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = 1730000600u;
    snprintf(in.id, sizeof in.id, "fd-1");
    in.body = "one";
    in.ack = UI_MSG_ACK_READ;
    uint32_t seq = 0;
    CHECK(msg_store_append(cid, &in, &seq) == 0 && seq == 1,
          "flush: the append lands");

    msg_store_reset_stats();

    /* Below the idle threshold: nothing is written. */
    msg_store_worker_step(0);
    msg_store_stats_t st;
    msg_store_stats(&st);
    CHECK(st.worker_writes == 0,
          "flush: a step below the idle threshold writes nothing");

    /* Idle >= 500 ms and no recent write: the periodic class lands. */
    msg_store_worker_step(500);
    msg_store_stats(&st);
    CHECK(st.worker_writes > 0, "flush: the debounced step writes");
    uint32_t after_first = st.worker_writes;

    /* The 10 s cap holds the second write (periodic class). */
    dp_msg_in_t in2;
    memset(&in2, 0, sizeof in2);
    in2.ts = 1730000601u;
    snprintf(in2.id, sizeof in2.id, "fd-2");
    in2.body = "two";
    in2.ack = UI_MSG_ACK_READ;
    CHECK(msg_store_append(cid, &in2, &seq) == 0 && seq == 2,
          "flush: the second append lands");
    msg_store_worker_step(500);
    msg_store_stats(&st);
    CHECK(st.worker_writes == after_first,
          "flush: the 10 s cap holds the second write");

    /* A forced flush (the screen-lock hook) bypasses cap and idle. */
    msg_store_flush_request();
    msg_store_worker_step(0);
    msg_store_stats(&st);
    CHECK(st.worker_writes > after_first,
          "flush: the screen-lock flush bypasses the cap");

    /* The discipline proof: the UI thread never wrote storage. */
    CHECK(st.ui_thread_writes == 0,
          "flush: no storage write ever happened on the UI thread");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

void test_sms_pdu_deliver(void)
{
    sms_deliver_t d;
    sms_report_t r;

    /* 1. GSM 7-bit, no UDH, international sender. */
    CHECK(sms_pdu_decode_deliver(
              "00040C917952143254760000621192400221800AE8329BFD4697D9EC37",
              &d) == SMS_PDU_OK, "sms: a plain deliver PDU decodes");
    CHECK(strcmp(d.number, "+972541234567") == 0, "sms: sender is +972541234567");
    CHECK(strcmp(d.text, "hellohello") == 0, "sms: 7-bit text unpacks to hellohello");
    CHECK(d.text_len == 10, "sms: text_len counts bytes");
    CHECK(d.alphabet == SMS_PDU_GSM7, "sms: DCS 0x00 selects GSM-7");
    CHECK(!d.udh && !d.concat, "sms: no UDH means no concat");
    CHECK(d.total == 1 && d.seq == 1, "sms: a lone message is 1 of 1");
    CHECK(d.ts_valid && d.ts == 1795918812u,
          "sms: SCTS decodes to unix seconds with its +02:00 offset");
    CHECK(sms_pdu_decode_deliver(
              "00040c917952143254760000621192400221800ae8329bfd4697d9ec37",
              &d) == SMS_PDU_OK && strcmp(d.text, "hellohello") == 0,
          "sms: lower-case hex is accepted");

    /* 2. UCS2, one part of a two-part message (concat IE 0x00). */
    CHECK(sms_pdu_decode_deliver(
              "00440C917952143254760008621192400221800E0500032A020105E905DC05D505DD",
              &d) == SMS_PDU_OK, "sms: a UCS2 concat part decodes");
    CHECK(d.alphabet == SMS_PDU_UCS2, "sms: DCS 0x08 selects UCS2");
    CHECK(strcmp(d.text, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d") == 0,
          "sms: UCS2 hebrew becomes UTF-8");
    CHECK(d.concat && d.ref == 42 && d.total == 2 && d.seq == 1,
          "sms: the concat IE reports part 1 of 2, reference 42");
    CHECK(d.ts == 1795918812u, "sms: a UCS2 part keeps its timestamp");

    /* 3. GSM 7-bit + UDH: 6 header octets are 48 bits, so one fill bit puts
     * the text at bit 49. Getting this wrong shifts the message by a
     * character, which reads as a corrupt SMS rather than a bug. */
    CHECK(sms_pdu_decode_deliver(
              "00440C91795214325476000062119240022180090500030102019069",
              &d) == SMS_PDU_OK, "sms: a 7-bit part with a UDH decodes");
    CHECK(strcmp(d.text, "Hi") == 0,
          "sms: the fill bit is skipped, so the text starts at 'H'");
    CHECK(d.ref == 1 && d.total == 2 && d.seq == 1 && d.udh,
          "sms: the UDH is reported, not swallowed");

    /* 4. Extension characters: escape + septet. */
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600006211924002218003B14D19", &d) == SMS_PDU_OK &&
          strcmp(d.text, "1\xe2\x82\xac") == 0,
          "sms: the extension table decodes euro sign");

    /* 5. 8-bit data: decoded as Latin-1, never as garbage bytes. */
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600046211924002218003E920E8", &d) == SMS_PDU_OK,
          "sms: an 8-bit DCS decodes");
    CHECK(d.alphabet == SMS_PDU_8BIT && strcmp(d.text, "\xc3\xa9 \xc3\xa8") == 0,
          "sms: 8-bit data becomes UTF-8 Latin-1");

    /* 6. Alphanumeric sender (TON 5) and a longer 7-bit body. */
    CHECK(sms_pdu_decode_deliver(
              "00040ED049B7F93D6D4E430000621192400221800CC8F71D14969741F977FD07",
              &d) == SMS_PDU_OK, "sms: an alphanumeric-sender PDU decodes");
    CHECK(strcmp(d.number, "InfoSMS!") == 0,
          "sms: TON 5 sender is unpacked as GSM-7 text");
    CHECK(strcmp(d.text, "How are you?") == 0, "sms: its body decodes too");

    /* 6b. #41 B6: the septet count comes from the ADDRESS LENGTH (useful
     * semi-octets), not from the octet count. 7 chars = 49 bits -> ndigits
     * 13 -> 7 septets; the old (nbytes*8)/7 read 8 and appended the padding
     * septet GSM-7 0x00 = '@' to every 7-character sender name. */
    CHECK(sms_pdu_decode_deliver(
              "00000DD0C3329B3D7EB70100006211924002218002C834",
              &d) == SMS_PDU_OK, "sms: a 7-char alphanumeric sender decodes");
    CHECK(strcmp(d.number, "Cellcom") == 0,
          "sms: 7 chars stay 7 chars (no padding '@')");
    CHECK(strcmp(d.text, "Hi") == 0 && d.ts == 1795918812u,
          "sms: and the body still starts where it should");

    /* 6c. #41 B6: Address-Length 0 still carries its Type-of-Address octet
     * (TS 23.040 §9.1.2.5), so two octets are consumed, not one. Skipping one
     * shifts PID/DCS/SCTS/UDL/UD by a byte and breaks the whole PDU. */
    CHECK(sms_pdu_decode_deliver(
              "0000000000006211924002218002C834",
              &d) == SMS_PDU_OK, "sms: an empty sender address decodes");
    CHECK(d.number[0] == '\0', "sms: an empty address is empty, not garbage");
    CHECK(strcmp(d.text, "Hi") == 0 && d.ts == 1795918812u,
          "sms: the empty address does not shift the rest of the PDU");

    /* 7. TP-STATUS-REPORT: the ack side of the store's scale. */
    CHECK(sms_pdu_decode_report(
              "0002070C91795214325476621192400221806211924002218000",
              &r) == SMS_PDU_OK, "sms: a status report decodes");
    CHECK(r.mr == 7, "sms: the report carries the submit reference");
    CHECK(strcmp(r.number, "+972541234567") == 0, "sms: the report names the recipient");
    CHECK(r.st == 0 && r.ts == 1795918812u,
          "sms: TP-ST 0 is delivered, timestamp is the SMSC's");
    CHECK(sms_pdu_decode_report(
              "00040C917952143254760000621192400221800AE8329BFD4697D9EC37",
              &r) == SMS_PDU_ETYPE, "sms: a deliver PDU is not read as a report");

    /* 8. The largest deliver there is: 153 septets + a 7-septet UDH is a full
     * 140-octet TP-UD. Stitched from the encoder's own part so both sides of
     * the codec are checked against each other. */
    {   char text[1024];
        char deliver[SMS_PDU_HEX_MAX + 16];
        sms_pdu_part_t parts[SMS_PDU_MAX_PARTS];
        memset(text, 'a', 200);
        text[200] = '\0';
        CHECK(sms_pdu_encode_submit("+972541234567", text, 0x42, 0, parts,
                                    SMS_PDU_MAX_PARTS) == 2,
              "sms: 200 septets split into two parts");
        snprintf(deliver, sizeof deliver, "0044%.16s%.4s62119240022180%s",
                 parts[0].pdu + 6, parts[0].pdu + 22, parts[0].pdu + 26);
        CHECK(sms_pdu_decode_deliver(deliver, &d) == SMS_PDU_OK,
              "sms: a full 140-octet UD deliver decodes");
        CHECK(d.text_len == 153 && d.concat && d.ref == 0x42 && d.seq == 1,
              "sms: the big part carries 153 septets and its header");
        bool all_a = true;
        for (int i = 0; i < d.text_len; i++) {
            if (d.text[i] != 'a') {
                all_a = false;
            }
        }
        CHECK(all_a, "sms: every decoded septet is the 'a' that was encoded");
    }

    /* 9. Refusals: a PDU we cannot read is an error code, never a guess. */
    CHECK(sms_pdu_decode_deliver("000", &d) == SMS_PDU_EHEX,
          "sms: an odd hex length is refused");
    CHECK(sms_pdu_decode_deliver("00ZZ", &d) == SMS_PDU_EHEX,
          "sms: a non-hex character is refused");
    CHECK(sms_pdu_decode_deliver("", &d) == SMS_PDU_EHEX,
          "sms: an empty string is refused");
    CHECK(sms_pdu_decode_deliver(NULL, &d) == SMS_PDU_EARG,
          "sms: NULL is refused");
    CHECK(sms_pdu_decode_deliver("00040B91", &d) == SMS_PDU_ELEN,
          "sms: a truncated PDU is refused");
    CHECK(sms_pdu_decode_deliver(
              "0021000C9179521432547600000AE8329BFD4697D9EC37", &d) == SMS_PDU_ETYPE,
          "sms: a submit PDU is not decoded as a deliver");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600246211924002218000", &d) == SMS_PDU_EDCS,
          "sms: a compressed DCS is refused, not guessed");
    CHECK(sms_pdu_decode_deliver(
              "00040C91795214325476000C6211924002218000", &d) == SMS_PDU_EDCS,
          "sms: a reserved alphabet code is refused");

    /* 10. TP-DCS coding groups above 0xBF (TS 23.038 §4). Before the fix the
     * MWI store-7-bit group (0xD0-0xDF, what carriers send for voicemail) was
     * refused outright and the class group read bits 3..2 as the alphabet, so
     * the 7-bit class 2/3 codes came out as UCS2 mojibake. Pin each group. */
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600D062119240022180" "02C834", &d) == SMS_PDU_OK,
          "sms: DCS 0xD0 (MWI store, GSM-7) is not refused");
    CHECK(d.alphabet == SMS_PDU_GSM7 && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xD0 decodes its text as GSM-7");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600C862119240022180" "02C834", &d) == SMS_PDU_OK &&
          d.alphabet == SMS_PDU_GSM7 && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xC8 (MWI discard, other) is GSM-7");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600E062119240022180" "0400480069", &d) == SMS_PDU_OK,
          "sms: DCS 0xE0 (MWI store, UCS2) decodes");
    CHECK(d.alphabet == SMS_PDU_UCS2 && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xE0 decodes its text as UCS2, not as GSM-7");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600F262119240022180" "02C834", &d) == SMS_PDU_OK,
          "sms: DCS 0xF2 (data coding, class 2, GSM-7) decodes");
    CHECK(d.alphabet == SMS_PDU_GSM7 && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xF2 reads bit 2, not bits 3..2, so it is GSM-7");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600F662119240022180" "024869", &d) == SMS_PDU_OK &&
          d.alphabet == SMS_PDU_8BIT && strcmp(d.text, "Hi") == 0,
          "sms: DCS 0xF6 (class 2, 8-bit data) decodes as 8-bit");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600F862119240022180" "02C834", &d) == SMS_PDU_EDCS,
          "sms: DCS 0xF8 sets the reserved bit 3 and is refused");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600086211924002218003E920E9", &d) == SMS_PDU_EENCODING,
          "sms: odd-length UCS2 is refused");
    CHECK(sms_pdu_decode_deliver(
              "00040C9179521432547600086211924002218002D800", &d) == SMS_PDU_EENCODING,
          "sms: a lone surrogate is refused");
    CHECK(sms_pdu_decode_deliver(
              "00440C91795214325476000062119240022180090500030100019069",
              &d) == SMS_PDU_ELEN, "sms: a concat with total 0 is malformed");
    CHECK(strcmp(sms_pdu_strerror(SMS_PDU_EDCS), "unsupported data coding scheme") == 0 &&
          strcmp(sms_pdu_strerror(SMS_PDU_OK), "ok") == 0,
          "sms: strerror names each code");
}

void test_sms_pdu_encode(void)
{
    sms_pdu_part_t parts[SMS_PDU_MAX_PARTS];
    sms_pdu_part_t other[SMS_PDU_MAX_PARTS];
    static char text[1200];
    sms_deliver_t d;

    /* The canonical 7-bit packing of "hellohello" (E8 32 9B FD 46 97 D9 EC
     * 37) — the same bytes the reference vectors use, so an error here points
     * at the packer, not at this test. */
    CHECK(sms_pdu_encode_submit("+972 54-123 4567", "hellohello", 0, 0,
                                parts, SMS_PDU_MAX_PARTS) == 1,
          "sms: hellohello is one part");
    CHECK(strcmp(parts[0].pdu, "0021000C9179521432547600000AE8329BFD4697D9EC37") == 0,
          "sms: the submit PDU matches the canonical packing");
    CHECK(parts[0].tpdu_len == 22, "sms: tpdu_len is the AT+CMGS argument");

    CHECK(sms_pdu_encode_submit("00972541234567", "hellohello", 0, 0, other, 4) == 1 &&
          strcmp(other[0].pdu, parts[0].pdu) == 0,
          "sms: a 00-prefix number is the same international number");
    CHECK(sms_pdu_encode_submit("972541234567", "hellohello", 0, 0, other, 4) == 1 &&
          strcmp(other[0].pdu, "0021000C8179521432547600000AE8329BFD4697D9EC37") == 0,
          "sms: a bare number is national, TON 0x81");

    /* One character outside GSM 03.38 switches the whole message to UCS2. */
    CHECK(sms_pdu_encode_submit("+972541234567", "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d",
                                0, 0, parts, 4) == 1,
          "sms: hebrew encodes as one part");
    CHECK(strcmp(parts[0].pdu, "0021000C9179521432547600080805E905DC05D505DD") == 0,
          "sms: hebrew is UCS2 with an 8-octet UDL");

    /* Encoder and decoder agree: the UCS2 part, reconstructed as a deliver. */
    {   char deliver[SMS_PDU_HEX_MAX];
        snprintf(deliver, sizeof deliver, "0004%.16s%.4s62119240022180%s",
                 parts[0].pdu + 6, parts[0].pdu + 22, parts[0].pdu + 26);
        CHECK(sms_pdu_decode_deliver(deliver, &d) == SMS_PDU_OK &&
              strcmp(d.text, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d") == 0,
              "sms: what the encoder wrote, the decoder reads back");
    }

    /* Extension character on its own: escape + septet, 2 septets. */
    CHECK(sms_pdu_encode_submit("+972541234567", "\xe2\x82\xac", 0, 0, parts, 4) == 1 &&
          strcmp(parts[0].pdu, "0021000C917952143254760000029B32") == 0,
          "sms: euro costs two septets (escape + 0x65)");

    /* Part sizing: 160 septets fits one part exactly, one more needs two. */
    memset(text, 'a', 160);
    text[160] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0, 0, parts, 4) == 1 &&
          parts[0].tpdu_len == 153,
          "sms: 160 septets is one full part (140 UD octets)");
    memset(text, 'a', 161);
    text[161] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 1, 0, parts, 4) == 2,
          "sms: one more character needs a second part");
    CHECK(strncmp(parts[1].pdu + 26, "0F", 2) == 0,
          "sms: the tail part's UDL is 7 header septets + 8 characters");

    /* Concatenation headers and the per-part caps. */
    memset(text, 'a', 200);
    text[200] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0x42, 0, parts, 4) == 2,
          "sms: 200 septets is two parts");
    CHECK(strstr(parts[0].pdu, "050003420201") != NULL &&
          strstr(parts[1].pdu, "050003420202") != NULL,
          "sms: both parts carry the same 8-bit reference and 1/2, 2/2");
    CHECK(parts[0].tpdu_len == 153 && parts[1].tpdu_len == 61,
          "sms: part sizes follow 153 septets per part");
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0x42, 0, parts, 2) == 2,
          "sms: two parts fit a two-part cap");
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0x42, 0, parts, 1) == SMS_PDU_ETEXT,
          "sms: a text that needs two parts is refused by a one-part cap");

    /* 4 parts is 612 septets; beyond that the send path must say so. */
    memset(text, 'a', 500);
    text[500] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0, 0, parts, 4) == 4,
          "sms: 500 septets is four parts");
    memset(text, 'a', 1000);
    text[1000] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 0, 0, parts, 4) == SMS_PDU_ETEXT,
          "sms: 1000 septets exceeds the part cap instead of truncating");

    /* UCS2 parts are 67 units: 80 hebrew letters need two. */
    for (int i = 0; i < 80; i++) {
        memcpy(text + i * 2, "\xd7\x90", 2);
    }
    text[160] = '\0';
    CHECK(sms_pdu_encode_submit("+972541234567", text, 7, 0, parts, 4) == 2,
          "sms: 80 UCS2 units split into two parts");
    CHECK(strstr(parts[0].pdu, "050003070201") != NULL,
          "sms: the UCS2 parts carry the UDH too");

    /* Arguments. */
    CHECK(sms_pdu_encode_submit(NULL, "hi", 0, 0, parts, 4) == SMS_PDU_EARG,
          "sms: a NULL number is refused");
    CHECK(sms_pdu_encode_submit("+972541234567", "", 0, 0, parts, 4) == SMS_PDU_EARG,
          "sms: an empty body is refused");
    CHECK(sms_pdu_encode_submit("abc", "hi", 0, 0, parts, 4) == SMS_PDU_EARG,
          "sms: a number with no digits is refused");
    CHECK(sms_pdu_encode_submit("+", "hi", 0, 0, parts, 4) == SMS_PDU_EARG,
          "sms: a lone plus is not a number");
    CHECK(sms_pdu_encode_submit("+972541234567", "hi", 0, 0, parts, 0) == SMS_PDU_EARG,
          "sms: a zero part cap is refused");
}
/* ==================================================================== */
/* F5a — stable chat identity (chat_uid_t = fnv1a-32 of the chat id) and  */
/* the partitioned 512 WhatsApp + 64 SMS directory. These are the first   */
/* direct tests of model/chat_dir.c.                                      */
/* ==================================================================== */

/* (a) 512 WhatsApp + 64 SMS inserts leave both partitions intact — no     */
/* borrowing across the boundary — and the shared view order sorts the two */
/* partitions together by recency (ts, then seq).                          */
void test_chat_dir_partitions(void)
{
    chat_dir_init();
    model_messages_reset();

    char id[32];
    for (int i = 0; i < UI_CHAT_MAX_WA; i++) {
        snprintf(id, sizeof id, "wa%03d@c.us", i);
        CHECK(chat_dir_upsert(id, "w", false, false) != DP_CHAT_UID_NONE,
              "part: every WhatsApp insert lands");
    }
    for (int i = 0; i < UI_CHAT_MAX_SMS; i++) {
        snprintf(id, sizeof id, "sms%03d", i);
        CHECK(chat_dir_upsert(id, "s", false, true) != DP_CHAT_UID_NONE,
              "part: every SMS insert lands");
    }
    CHECK(chat_dir_live_count() == UI_CHAT_MAX, "part: 576 chats live");

    /* The partitions hold their ground: WhatsApp in [0,512), SMS in
     * [512,576). Neither borrows a single slot from the other. */
    static uint16_t view[UI_CHAT_MAX];
    int n = chat_dir_view(view);
    CHECK(n == UI_CHAT_MAX, "part: the view holds all 576 slots");
    int wa = 0, sms = 0;
    for (int i = 0; i < n; i++) {
        if (view[i] < UI_CHAT_SMS_BASE) { wa++; } else { sms++; }
    }
    CHECK(wa == UI_CHAT_MAX_WA, "part: exactly 512 WhatsApp slots, none borrowed");
    CHECK(sms == UI_CHAT_MAX_SMS, "part: exactly 64 SMS slots, none borrowed");

    /* Ordering ACROSS the partitions: with every ts==0 the view keeps
     * insertion order, so the WhatsApp block (inserted first) precedes the
     * SMS block and the boundary sits exactly at 512. */
    bool wa_block_first = true;
    for (int i = 0; i < UI_CHAT_MAX_WA; i++) {
        if (view[i] >= UI_CHAT_SMS_BASE) { wa_block_first = false; break; }
    }
    CHECK(wa_block_first, "part: ts==0 keeps the WhatsApp block ahead of SMS");

    /* Recency crosses the boundary: a touched WhatsApp chat and a touched
     * SMS chat sort together by ts, above the untouched tail. */
    chat_uid_t wa0 = chat_dir_find("wa000@c.us");
    chat_uid_t sm0 = chat_dir_find("sms000");
    chat_dir_touch(wa0, 9000);
    chat_dir_touch(sm0, 8000);
    CHECK(chat_dir_uid_at_view(0) == wa0, "part: the newest WhatsApp tops the view");
    CHECK(chat_dir_uid_at_view(1) == sm0, "part: the next SMS sorts right below it");
    CHECK(chat_dir_ts(chat_dir_uid_at_view(2)) == 0,
          "part: the untouched tail follows, sorted below");
}

/* (b) The 513th WhatsApp chat demotes exactly one — the LRU non-pinned
 * chat. A pinned LRU is skipped. The demoted chat lands in the archive (the
 * collapsed "Older chats" row counts it) and its messages are never moved. */
void test_chat_dir_demotion(void)
{
    chat_dir_init();
    model_messages_reset();

    char id[32];
    for (int i = 0; i < UI_CHAT_MAX_WA; i++) {
        snprintf(id, sizeof id, "wa%03d@c.us", i);
        chat_dir_upsert(id, "w", false, false);
    }
    CHECK(chat_dir_live_count() == UI_CHAT_MAX_WA, "demo: 512 WhatsApp live");
    CHECK(chat_dir_archived_count() == 0, "demo: nothing archived to start");

    /* wa000 is the staleest (earliest inserted, ts==0). Pin it so the
     * demotion must skip it, leaving wa001 as the LRU non-pinned victim. */
    chat_uid_t pinned = chat_dir_find("wa000@c.us");
    chat_dir_set_flag(pinned, DP_CHAT_FLAG_PINNED, true);

    /* Give the victim a message. model_messages_append touches only the
     * ring, never the directory recency, so wa001 stays the victim. */
    chat_uid_t victim = chat_dir_find("wa001@c.us");
    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "vmid1");
    snprintf(m.body, sizeof m.body, "the victim's message");
    m.ts = 5000;
    CHECK(model_messages_append(victim, &m) == 0, "demo: the victim gets a message");

    /* The 513th WhatsApp chat: the partition is full, so exactly one chat
     * demotes to make room. */
    CHECK(chat_dir_upsert("wa512@c.us", "w512", false, false) != DP_CHAT_UID_NONE,
          "demo: the 513th chat inserts");
    CHECK(chat_dir_live_count() == UI_CHAT_MAX_WA,
          "demo: still 512 live — one out, one in");
    CHECK(chat_dir_demotions() == 1, "demo: exactly one demotion");
    CHECK(chat_dir_archived_count() == 1, "demo: the collapsed row counts one");

    /* The victim is wa001 (LRU non-pinned), NOT wa000 (the pinned LRU). */
    CHECK(chat_dir_is_archived(victim), "demo: the LRU non-pinned chat demoted");
    CHECK(!chat_dir_is_archived(pinned), "demo: the pinned LRU was skipped");
    CHECK(chat_dir_find("wa000@c.us") == pinned,
          "demo: the pinned chat is still live and found by id");
    CHECK(chat_dir_find("wa001@c.us") == DP_CHAT_UID_NONE,
          "demo: the demoted chat is no longer found by id");

    /* archive.idx gained exactly it. */
    chat_uid_t arch[8];
    int an = chat_dir_archive_list(arch, 8);
    CHECK(an == 1 && arch[0] == victim, "demo: the archive lists the demoted uid");

    /* Messages untouched: the demoted chat's message is still addressable by
     * its stable uid — demotion archives the header, never the ring. */
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(victim, &msgs) == 0 && msgs.count == 1 &&
          strcmp(msgs.msgs[0].body, "the victim's message") == 0,
          "demo: the demoted chat's messages survive");
}

/* (c) Promoting by send is stable. Sending to an archived chat (the upsert
 * path) brings it back with the SAME uid and its messages, and demotes the
 * then-LRU non-pinned chat to make room. */
void test_chat_dir_promote(void)
{
    chat_dir_init();
    model_messages_reset();

    char id[32];
    for (int i = 0; i < UI_CHAT_MAX_WA; i++) {
        snprintf(id, sizeof id, "wa%03d@c.us", i);
        chat_dir_upsert(id, "w", false, false);
    }
    chat_dir_set_flag(chat_dir_find("wa000@c.us"), DP_CHAT_FLAG_PINNED, true);
    chat_uid_t victim = chat_dir_find("wa001@c.us");
    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "pmid1");
    snprintf(m.body, sizeof m.body, "promote me");
    m.ts = 5000;
    model_messages_append(victim, &m);
    chat_dir_upsert("wa512@c.us", "w512", false, false);   /* demotes wa001 */
    CHECK(chat_dir_is_archived(victim), "promo: wa001 starts archived");

    /* The then-LRU non-pinned at promotion time is wa002 (wa000 is pinned). */
    chat_uid_t next_lru = chat_dir_find("wa002@c.us");

    /* "Send" to the archived chat: the upsert path promotes it back. */
    chat_uid_t back = chat_dir_upsert("wa001@c.us", "wa001", false, false);
    CHECK(back == victim, "promo: the uid is stable across demote+promote");
    CHECK(chat_dir_find("wa001@c.us") == victim, "promo: found by id again");
    CHECK(!chat_dir_is_archived(victim), "promo: no longer archived");
    CHECK(chat_dir_is_archived(next_lru),
          "promo: the then-LRU non-pinned was demoted to make room");

    /* wa001's message survived the whole round-trip. */
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(victim, &msgs) == 0 && msgs.count == 1 &&
          strcmp(msgs.msgs[0].body, "promote me") == 0,
          "promo: the message survived demotion+promotion");
}

/* B9: hal_storage_init() defers the SD mount two seconds after boot, so
 * chat_dir_load() and the WAL recovery at startup always run with the card
 * absent — the archive index (which lives on the SD) comes up empty and,
 * until now, nothing reloaded it when the card arrived. The SDMMC up-hook
 * calls store_sd_reconcile() the moment the mount succeeds; this drives that
 * path directly (the host has no deferred mount to wait for). */
void test_b9_sd_mount_reconciles_archive(void)
{
    chat_dir_set_paths(NULL, NULL);   /* hermetic: the default paths */
    chat_dir_init();

    /* A demotion left a one-entry archive on the SD: "DPA1" magic, the
     * count, then the header — byte for byte what archive_write_file()
     * writes. */
    uint8_t arch[8 + sizeof(dp_chat_hdr_t)];
    arch[0] = 'D'; arch[1] = 'P'; arch[2] = 'A'; arch[3] = '1'; /* CHAT_ARCH_MAGIC, LE */
    arch[4] = 1;   arch[5] = 0;   arch[6] = 0;   arch[7] = 0;   /* count = 1 */
    dp_chat_hdr_t *e = (dp_chat_hdr_t *)(arch + 8);
    memset(e, 0, sizeof *e);
    e->uid = 0x0000ABCD;
    e->flags = DP_CHAT_FLAG_ARCHIVED;
    snprintf(e->id, sizeof e->id, "archived-b9@c.us");
    CHECK(hal_storage_write_file(HAL_STORAGE_SD, CHAT_DIR_ARCHIVE_PATH,
                                 arch, sizeof arch) == 0,
          "B9: a demotion left archive.idx on the SD");

    /* The card is absent during boot recovery: the archive chat_dir_load
     * reaches for is not there, so the directory comes up empty. */
    storage_device_sd_eject();
    (void)chat_dir_load();
    CHECK(chat_dir_archived_count() == 0,
          "B9: SD absent at boot leaves the archive empty");

    /* Two seconds later the deferred mount lands and fires the up-hook —
     * store_sd_reconcile(). The archive must come back with the card. */
    storage_device_sd_insert();
    store_sd_reconcile();
    CHECK(chat_dir_archived_count() == 1,
          "B9: the SD-mount reconcile reloads the archive");

    chat_uid_t ids[4];
    int an = chat_dir_archive_list(ids, 4);
    CHECK(an == 1 && ids[0] == 0x0000ABCD,
          "B9: the reconciled archive lists the demoted uid");

    /* teardown: the archive is test state, not fixture state. */
    hal_storage_remove(HAL_STORAGE_SD, CHAT_DIR_ARCHIVE_PATH);
    chat_dir_init();
}

/* (d) The uid collision policy. Two ids that hash to the same fnv1a-32 must
 * never silently merge: the first insert keeps the hashed uid, the second
 * resolves by linear probe to the next free uid, and both stay separately
 * addressable by id and by uid. */
void test_chat_dir_collision(void)
{
    chat_dir_init();
    model_messages_reset();

    /* A real fnv1a-32 collision pair: both ids hash to 3189514062. */
    const char *ida = "e5b4a1ae@g.us";
    const char *idb = "8378ede6@g.us";
    uint32_t h = chat_uid_of(ida);
    CHECK(chat_uid_of(idb) == h, "coll: the pair really collides under fnv1a-32");

    chat_uid_t ua = chat_dir_upsert(ida, "Group A", true, false);
    chat_uid_t ub = chat_dir_upsert(idb, "Group B", true, false);
    CHECK(ua != DP_CHAT_UID_NONE && ub != DP_CHAT_UID_NONE,
          "coll: both inserts land");
    CHECK(ua != ub, "coll: the colliding chats get distinct uids — no silent merge");
    CHECK(chat_dir_live_count() == 2, "coll: both chats are live");

    /* The first insert keeps the hashed uid; the second probes to h+1. */
    CHECK(ua == h, "coll: the first insert keeps the hashed uid");
    CHECK(ub == h + 1, "coll: the second resolved to the next free uid");

    /* Addressable by id (the id string is authoritative) ... */
    CHECK(chat_dir_find(ida) == ua, "coll: A is found by its id");
    CHECK(chat_dir_find(idb) == ub, "coll: B is found by its id");

    /* ... and by uid (each uid maps back to its own id). */
    CHECK(strcmp(chat_dir_id(ua), ida) == 0, "coll: ua maps back to A's id");
    CHECK(strcmp(chat_dir_id(ub), idb) == 0, "coll: ub maps back to B's id");
}

/* ------------------------------------------------------------------ */
/* S4a/M17 — directory + archive correctness (one test per audit item)  */
/* ------------------------------------------------------------------ */

/* M17a: demotion must PRESERVE the SMS partition identity. The old
 * demote_slot() cleared DP_CHAT_FLAG_SMS, so every demoted SMS chat
 * promoted back into the WhatsApp partition. */
void test_m17a_demoted_sms_stays_sms(void)
{
    chat_dir_init();
    char id[32];
    for (int i = 0; i < UI_CHAT_MAX_SMS; i++) {
        snprintf(id, sizeof id, "m17a%03d@s", i);
        chat_dir_upsert(id, "s", false, true);
    }
    chat_uid_t victim = chat_dir_find("m17a000@s");   /* the LRU SMS chat */
    CHECK(victim != DP_CHAT_UID_NONE, "m17a: the SMS chat exists");
    /* One more SMS upsert fills the partition and demotes the LRU. */
    chat_dir_upsert("m17a-trigger@s", "t", false, true);
    CHECK(chat_dir_is_archived(victim), "m17a: the LRU SMS chat was demoted");
    bool ok = chat_dir_promote(victim);
    CHECK(ok, "m17a: promotion succeeds");
    ui_chat_t row;
    bool sms = false;
    CHECK(model_chat_get(victim, &row, &sms) == 0 && sms,
          "m17a: the demoted SMS chat promotes back into the SMS partition");
    chat_dir_init();
}

/* M17b: promotion must KEEP the archived (collision-resolved) uid. The old
 * code overwrote it with the un-probed hash, which collides with the first
 * chat of a fnv1a pair — two live chats end up on one uid. */
void test_m17b_promote_keeps_resolved_uid(void)
{
    chat_dir_init();
    const char *ida = "e5b4a1ae@g.us";
    const char *idb = "8378ede6@g.us";   /* same fnv1a-32 hash */
    uint32_t h = chat_uid_of(ida);
    chat_uid_t ua = chat_dir_upsert(ida, "A", true, false);   /* == h */
    chat_dir_set_flag(ua, DP_CHAT_FLAG_PINNED, true);          /* pin A */
    chat_uid_t ub = chat_dir_upsert(idb, "B", true, false);   /* == h+1 */
    CHECK(ua == h && ub == h + 1, "m17b: collision-resolved uids");
    /* Fill WA so re-upserting idb demotes B (the oldest non-pinned). */
    char id[32];
    for (int i = 0; i < UI_CHAT_MAX_WA - 2; i++) {
        snprintf(id, sizeof id, "m17bf%03d@c.us", i);
        chat_dir_upsert(id, "f", false, false);
    }
    chat_dir_upsert("m17b-trigger@c.us", "t", false, false);  /* demotes B */
    CHECK(chat_dir_is_archived(ub), "m17b: B was demoted");
    chat_uid_t back = chat_dir_upsert(idb, "B", true, false); /* promotes B */
    CHECK(back == ub, "m17b: promotion keeps the collision-resolved uid");
    CHECK(chat_dir_find(idb) == ub,
          "m17b: B is found by id at the resolved uid");
    CHECK(chat_dir_find(ida) == ua, "m17b: A keeps its uid — no duplicate");
    chat_dir_init();
}

/* M17c: resolve_uid must treat an ARCHIVED chat's uid as taken, or a fresh
 * chat resolves onto it and the two chats' message files merge. */
void test_m17c_new_chat_avoids_archived_uid(void)
{
    chat_dir_init();
    const char *ida = "e5b4a1ae@g.us";
    const char *idb = "8378ede6@g.us";   /* same hash as ida */
    uint32_t h = chat_uid_of(ida);
    chat_uid_t ua = chat_dir_upsert(ida, "A", true, false);   /* == h */
    CHECK(ua == h, "m17c: A has the hashed uid");
    /* Fill WA so the next upsert demotes A (the oldest, seq 1). */
    char id[32];
    for (int i = 0; i < UI_CHAT_MAX_WA - 1; i++) {
        snprintf(id, sizeof id, "m17cf%03d@c.us", i);
        chat_dir_upsert(id, "f", false, false);
    }
    chat_dir_upsert("m17c-trigger@c.us", "t", false, false);  /* demotes A */
    CHECK(chat_dir_is_archived(ua), "m17c: A was demoted");
    /* A fresh chat whose hash is h must NOT resolve onto A's archived uid. */
    chat_uid_t uc = chat_dir_upsert(idb, "C", true, false);
    CHECK(uc != h, "m17c: the fresh chat did not steal the archived uid");
    CHECK(uc != DP_CHAT_UID_NONE, "m17c: the fresh chat landed");
    chat_dir_init();
}

/* M17e: chat_dir_promote() must not remove the archive record before it
 * confirms a demotion victim exists — a refused promotion (every slot
 * pinned) used to LOSE the archived chat entirely. */
void test_m17e_promote_refusal_keeps_archive_record(void)
{
    chat_dir_init();
    char id[32];
    for (int i = 0; i < UI_CHAT_MAX_WA; i++) {
        snprintf(id, sizeof id, "m17e%03d@c.us", i);
        chat_dir_upsert(id, "w", false, false);
    }
    chat_uid_t victim = chat_dir_find("m17e000@c.us");
    chat_dir_upsert("m17e-trigger@c.us", "t", false, false);  /* demotes it */
    CHECK(chat_dir_is_archived(victim), "m17e: the LRU chat was demoted");
    /* Pin every live WA chat so demotion_victim() returns -1. */
    for (int i = 1; i < UI_CHAT_MAX_WA; i++) {
        snprintf(id, sizeof id, "m17e%03d@c.us", i);
        chat_dir_set_flag(chat_dir_find(id), DP_CHAT_FLAG_PINNED, true);
    }
    chat_dir_set_flag(chat_dir_find("m17e-trigger@c.us"),
                      DP_CHAT_FLAG_PINNED, true);
    bool ok = chat_dir_promote(victim);
    CHECK(!ok, "m17e: the promotion is refused (every slot pinned)");
    CHECK(chat_dir_is_archived(victim),
          "m17e: the refused promotion did NOT lose the archive record");
    chat_dir_init();
}

/* (e) chats.idx round-trips the directory across a reboot. A torn or corrupt
 * file degrades to an empty directory — the load is rejected and nothing else
 * is wiped; the directory stays usable and re-flushes cleanly. */
void test_chat_dir_persistence(void)
{
    storage_device_set_config(512 * 1024, 0, 1, 0, "data-device-test-dir");
    storage_device_reset_stats();
    mkdir("data-device-test-dir", 0755);
    mkdir("data-device-test-dir/user", 0755);   /* HAL_STORAGE_USER carries chats.idx */
    mkdir("data-device-test-dir/system", 0755);

    chat_dir_set_paths("f5a_chats.idx", "f5a_archive.idx");

    /* Build a directory with varied state, then flush it to the file. */
    chat_dir_init();
    chat_dir_upsert("f5a-alice", "Alice", false, false);
    chat_dir_upsert("f5a-team", "Team", true, false);
    chat_uid_t pal = chat_dir_upsert("f5a-smspalsms", "SMS Pal", false, true);
    chat_dir_set_flag(pal, DP_CHAT_FLAG_PINNED, true);
    chat_dir_touch(chat_dir_find("f5a-alice"), 12345);
    CHECK(chat_dir_flush() == 0, "persist: the flush writes chats.idx");

    /* "Reboot": clear RAM, then reload from the file. */
    chat_dir_init();
    CHECK(chat_dir_live_count() == 0, "persist: RAM starts empty after init");
    CHECK(chat_dir_load() == 0, "persist: the written file loads cleanly");
    CHECK(chat_dir_live_count() == 3, "persist: all three chats came back");

    chat_uid_t alice = chat_dir_find("f5a-alice");
    ui_chat_t row;
    bool sms = false;
    CHECK(model_chat_get(alice, &row, &sms) == 0 &&
          strcmp(row.name, "Alice") == 0 && !sms && !row.group,
          "persist: name and WhatsApp partition survived");
    CHECK(chat_dir_ts(alice) == 12345, "persist: the recency ts survived");
    CHECK(model_chat_get(pal, &row, &sms) == 0 && sms && row.favorite &&
          !row.group,
          "persist: the SMS flag and the pin survived");

    /* Corruption: clobber the file. The load must reject it and degrade to
     * an empty directory — without wiping the rest of storage. */
    uint8_t junk[64];
    memset(junk, 0xAB, sizeof junk);
    hal_storage_write_at(HAL_STORAGE_USER, "f5a_chats.idx", 0, junk, sizeof junk);
    chat_dir_init();
    CHECK(chat_dir_load() == -1, "persist: a corrupt file is rejected");
    CHECK(chat_dir_live_count() == 0, "persist: degrades to an empty directory");

    /* The degraded directory is still usable and re-flushes cleanly. */
    CHECK(chat_dir_upsert("f5a-after", "After", false, false) != DP_CHAT_UID_NONE,
          "persist: usable after degradation");
    CHECK(chat_dir_flush() == 0, "persist: a fresh flush rewrites the file");
    chat_dir_init();
    CHECK(chat_dir_load() == 0, "persist: the rewritten file loads cleanly");

    /* Teardown: remove the files and restore the default storage config. */
    hal_storage_remove(HAL_STORAGE_USER, "f5a_chats.idx");
    hal_storage_remove(HAL_STORAGE_USER, "f5a_chats.idx.tmp");
    storage_device_set_config(0, 0, 1, 0, NULL);
    chat_dir_set_paths(NULL, NULL);
    rmdir("data-device-test-dir/user");
    rmdir("data-device-test-dir/system");
    rmdir("data-device-test-dir");
}

/* ==================================================================== */
/* S3b — msg_store ownership + degradation honesty (audit 2026-12-04).  */
/*                                                                     */
/* Each test below is the audit's reproduce recipe verbatim: it fails  */
/* on the unmodified tree (the evidence the fix report cites) and must */
/* pass once the ownership/degradation fixes land.                     */
/* ==================================================================== */

/* Seed a chat through the sync layer and append `n` records straight to
 * the store (the transport seam is irrelevant to these findings). The
 * append retries on EBUSY the way every production caller does. */
static chat_uid_t s3b_chat(const char *id, int n, const char *idbase)
{
    tr_event_t e = ev_chat(id, id);
    sync_apply(&e);
    chat_uid_t uid = model_chat_uid_by_id(id);
    CHECK(uid != 0, "s3b: the chat exists");
    for (int i = 0; i < n; i++) {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        char mid[32];
        snprintf(mid, sizeof mid, "%s-%03d", idbase, i);
        in.ts = 1730000000u + (uint32_t)i;
        snprintf(in.id, sizeof in.id, "%s", mid);
        in.body = "s3b";
        in.ack = UI_MSG_ACK_PENDING;
        uint32_t seq = 0;
        int rc = msg_store_append(uid, &in, &seq);
        if (rc != 0) {
            msg_store_service_sync();
            rc = msg_store_append(uid, &in, &seq);
        }
        CHECK(rc == 0, "s3b: the append lands");
    }
    return uid;
}

/* Push `count` filler chats through staging so the victim chat is the
 * LRU eviction (16 staging slots: victim + 15 fillers fill them, the
 * 16th filler evicts the victim). No worker pass runs in between. */
static void s3b_evict_under(const char *tag)
{
    for (int f = 0; f < 16; f++) {
        char id[24];
        snprintf(id, sizeof id, "%sf-%02d", tag, f);
        s3b_chat(id, 1, id);
    }
}

/* Read the newest window, retrying while a fetch is in flight. S6/M20a
 * made the window API non-blocking (MEM-4): a cold window reports
 * LOADING and posts its fetches, so this retry loop (the production
 * retry pattern) pumps the worker and re-acquires until it resolves. */
static dp_win_status_t s3b_window_latest(chat_uid_t uid,
                                         dp_msg_window_t *w_out)
{
    for (int i = 0; i < 200; i++) {
        /* Unpin the previous attempt's partial pages before re-acquiring
         * (acquire memsets the window, so an unreleased LOADING window
         * would leak its stream pins). */
        msg_store_release_window(w_out);
        memset(w_out, 0, sizeof *w_out);
        dp_win_status_t st = msg_store_acquire_window(uid, 0,
                                                      DP_MSG_WINDOW_MAX,
                                                      w_out);
        if (st != DP_WIN_LOADING) {
            return st;   /* the caller owns the window (and its handles) */
        }
        int guard = 0;
        dp_stream_pending_t p;
        while (dp_stream_take_pending(&p) && guard++ < 64) {
            int s2 = 0;
            dp_stream_run_pending(&p, &s2);
        }
        usleep(300);
    }
    return DP_WIN_LOADING;
}

/* M15 — detached evicted pages are invisible. Reproduce (audit): evict
 * chat A without running the worker, read A, append a new message AND a
 * duplicate id, flush, then verify every record survived exactly once.
 * Today the read serves nothing (the ring is not consulted), the
 * duplicate is accepted (dedup never sees the ring), and the re-staged
 * append lands on a different page_no than the detached ring entry. */
void test_m15_evicted_page_invisible(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t a = s3b_chat("m15a", 5, "m15a-m");
    s3b_evict_under("m15f");   /* A is the LRU: the ring holds its page 0 */

    /* (1) Reading A must serve the 5 detached records. */
    dp_msg_rec_t recs[8];
    int count = 0;
    int rc = msg_store_load_recent(a, recs, 8, &count);
    CHECK(rc >= 0 && count == 5,
          "m15: the evicted page is served to its own chat");

    /* (2) A new message lands on the re-staged chat... */
    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = 1730000005u;
    snprintf(in.id, sizeof in.id, "m15a-m-005");
    in.body = "sixth";
    in.ack = UI_MSG_ACK_PENDING;
    uint32_t seq = 0;
    rc = msg_store_append(a, &in, &seq);
    CHECK(rc == 0 && seq == 6, "m15: the post-eviction append continues the seq");

    /* ...and a redelivery of an id the ring already holds is refused. */
    memset(&in, 0, sizeof in);
    in.ts = 1730000002u;
    snprintf(in.id, sizeof in.id, "m15a-m-002");
    in.body = "redelivered";
    in.ack = UI_MSG_ACK_PENDING;
    rc = msg_store_append(a, &in, &seq);
    CHECK(rc == DP_MSG_EDUP,
          "m15: a redelivered id is deduped against the detached page");

    /* (3) Flush, power-cycle, and every record survived exactly once. */
    msg_store_service_sync();
    store_test_reboot_raw();
    dp_msg_window_t w;
    dp_win_status_t st = s3b_window_latest(a, &w);
    CHECK(st == DP_WIN_OK, "m15: the chat reads back after the reboot");
    int seen[16] = {0};
    bool dup = false;
    for (int i = 0; i < w.count; i++) {
        uint32_t s = w.recs[i].msg_seq;
        if (s >= 1 && s <= 16 && seen[s - 1]++) {
            dup = true;
        }
    }
    CHECK(w.count == 6 && !dup && w.first_seq == 1 && w.last_seq == 6,
          "m15: six unique records, no duplicates, intact seq range");
    msg_store_release_window(&w);
}

/* M16 — updates are not persisted for sealed pages. Reproduce (audit):
 * append 13 messages so message 1 seals, msg_store_ack(…, READ), reload
 * from disk, assert the ack survived. Today the ack finds nothing in the
 * 16 RAM slots and is silently dropped (MSG-4 violated). */
void test_m16_ack_sealed_page_persisted(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid = s3b_chat("m16", 13, "m16-m");
    msg_store_service_sync();   /* page 0 (seqs 1-12) seals to SD */

    int applied = msg_store_ack(uid, "m16-m-000", UI_MSG_ACK_READ);
    CHECK(applied > 0, "m16: the ack is accepted (applied or queued)");
    msg_store_service_sync();   /* the worker persists what was queued */

    store_test_reboot_raw();    /* RAM gone; SD + WAL intact */
    dp_msg_rec_t recs[16];
    int count = 0;
    msg_store_load_recent(uid, recs, 16, &count);
    bool found = false;
    for (int i = 0; i < count; i++) {
        if (strcmp(recs[i].id, "m16-m-000") == 0) {
            found = (recs[i].ack == UI_MSG_ACK_READ);
        }
    }
    CHECK(found, "m16: the read receipt survived the reboot");
}

/* M20(a) — a window cache miss must report LOADING with zero UI-thread
 * stall, never a synchronous read. Reproduce: put the chat's pages on
 * SD (evict it out of staging, drain the ring), mark the UI thread, and
 * read: today's miss falls back to read_page_sync() ON the UI thread. */
/* M20(a) — LANDED (this test flipped, exactly as it promised). The
 * honest MEM-4 contract: a cache miss reports DP_WIN_LOADING and the
 * fetch lands off-thread. This test now pins that a miss on an evicted
 * chat reports LOADING, and that the eviction-ring records are still
 * intact once the retry resolves. See the S6 report. */
void test_m20a_miss_served_synchronously_deferred(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t a = s3b_chat("m20a", 25, "m20a-m");
    msg_store_service_sync();   /* pages 0,1 seal; page 2 active + tail */
    s3b_evict_under("m20af");   /* A detaches (ring: page 2) */
    msg_store_service_sync();   /* ring drains to SD; A's tail is removed */

    dp_msg_window_t w;
    memset(&w, 0, sizeof w);
    dp_win_status_t st = msg_store_acquire_window(a, 0, DP_MSG_WINDOW_MAX, &w);
    /* S6/M20a: the miss reports LOADING (MEM-4) — the fetch lands
     * off-thread, never a synchronous read on this thread. */
    CHECK(st == DP_WIN_LOADING,
          "m20a: an evicted chat's window reports LOADING (MEM-4)");
    msg_store_release_window(&w);

    /* The retry loop's pump resolves it; the eviction-ring records must
     * still be intact (the ring's promise across the async flip). */
    dp_win_status_t st2 = s3b_window_latest(a, &w);
    CHECK(st2 == DP_WIN_OK,
          "m20a: the evicted chat's window resolves after the worker lands");
    CHECK(w.count > 0, "m20a: the detached records are served to their chat");
    msg_store_release_window(&w);
}

/* M20(b) — with SD absent, page 0 of a MULTI-page chat must report
 * DP_WIN_MEDIA_ABSENT, never DP_WIN_EMPTY via the newest-page tail
 * (the tail holds the LAST page; serving it as page 0 fabricates an
 * empty window over history that exists). Reproduce: 30 messages (pages
 * 0,1 on SD, page 2 the tail), staging cleared, SD ejected, read the
 * oldest window (seqs 1-12 = page 0 only). */
void test_m20b_page0_sd_absent_is_media_absent(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid = s3b_chat("m20b", 30, "m20b-m");
    msg_store_service_sync();   /* pages 0,1 -> SD; tail = page 2 */
    msg_store_clear_staging();  /* RAM + meta gone: 0 resident */
    storage_device_sd_eject();

    dp_msg_window_t w;
    memset(&w, 0, sizeof w);
    dp_win_status_t st = msg_store_acquire_window(uid, 13, 12, &w);
    CHECK(st == DP_WIN_MEDIA_ABSENT,
          "m20b: an unreachable page 0 reports MEDIA_ABSENT, not EMPTY");
    CHECK(w.count == 0, "m20b: no records are fabricated");
    msg_store_release_window(&w);
    storage_device_sd_insert();
}

/* M20(c) — a spilled body whose side object is unreachable must render
 * with the explicit truncation marker. Today recs_to_msgs()'s
 * `else if (truncated)` is dead code (the prefix path returns got > 0
 * with truncated set, so the marker never appends). */
void test_m20c_spill_truncated_marker(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("m20c", "M20C");
    sync_apply(&e);
    chat_uid_t uid = model_chat_uid_by_id("m20c");
    CHECK(uid != 0, "m20c: the chat exists");

    static char big[400];
    for (int i = 0; i < 350; i++) {
        big[i] = (char)('a' + (i % 26));
    }
    big[350] = '\0';
    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = 1730000001u;
    snprintf(in.id, sizeof in.id, "m20c-000");
    in.body = big;
    in.ack = UI_MSG_ACK_PENDING;
    uint32_t seq = 0;
    int rc = msg_store_append(uid, &in, &seq);
    if (rc != 0) {
        msg_store_service_sync();
        rc = msg_store_append(uid, &in, &seq);
    }
    CHECK(rc == 0, "m20c: the spilled message lands");
    msg_store_service_sync();   /* the side object writes to SD */
    storage_device_sd_eject();

    ui_chat_msgs_t msgs;
    /* ui_chat_messages_load() returns 0 on success and leaves the count
     * in msgs.count (the established façade contract — every other
     * caller checks `== 0 && msgs.count == N`). */
    int rc_load = ui_chat_messages_load(uid, &msgs);
    CHECK(rc_load == 0 && msgs.count == 1,
          "m20c: the record still reads back");
    CHECK(rc_load == 0 && msgs.count == 1 &&
          strlen(msgs.msgs[0].body) >= 3 &&
          strcmp(msgs.msgs[0].body + strlen(msgs.msgs[0].body) - 3,
                 "...") == 0,
          "m20c: an unreachable spill renders with the ellipsis marker");
    storage_device_sd_insert();
}

/* M20(d) — SD ejected + zero resident messages must show the SD chip,
 * not "No messages": the history exists (the meta knows) but is
 * unreachable, and claiming emptiness is the lie the contract forbids.
 * Reproduce: 30 messages on SD, the chat evicted out of staging (ring
 * drained, tail removed), SD ejected, open the chat. */
void test_m20d_sd_chip_with_zero_resident(void)
{
    test_shell_ensure_init();
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid = s3b_chat("m20d", 30, "m20d-m");
    msg_store_service_sync();   /* pages 0,1 -> SD; page 2 active + tail */
    s3b_evict_under("m20df");   /* A detaches; its tail is queued gone */
    msg_store_service_sync();   /* ring drains; the tail file is removed */
    storage_device_sd_eject();

    ui_chatview_set_back_cb(NULL);
    ui_shell_show_screen(UI_SCREEN_CONV);
    ui_chatview_open(uid, "M20D");

    CHECK(ui_chatview_sd_chip_shown(),
          "m20d: the SD chip shows with zero resident messages");
    CHECK(!ui_chatview_empty_shown(),
          "m20d: an unreachable history never claims 'No messages'");

    storage_device_sd_insert();
    ui_compose_clear();
    ui_shell_request_screen(UI_SCREEN_HOME);
}

/* S6/M20a — MEM-4 reproduction: acquiring a COLD window must never read
 * on the caller's thread. Setup: 30 messages on SD (pages 0,1 sealed,
 * page 2 active + tail), the chat evicted out of staging, ring drained
 * to SD, tail removed — meta known, nothing RAM-resident. Acquire on a
 * UI-flagged thread inside a fresh frame: the honest answer is
 * DP_WIN_LOADING with ZERO UI stall (the miss posted its fetch to the
 * worker), and after the worker completes, the same acquire returns OK
 * with the chat's newest window. On the unfixed tree the miss is served
 * by read_page_sync() on the caller: status OK, stall > 0. */
void test_m20a_cold_acquire_no_ui_read(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid = s3b_chat("m20a-stall", 30, "m20as-m");
    msg_store_service_sync();   /* pages 0,1 -> SD; page 2 active + tail */
    s3b_evict_under("m20asf");  /* the chat detaches; ring holds its page */
    msg_store_service_sync();   /* ring drains to SD; tail removed */

    dp_sim_clock_reset_for_test();
    dp_sim_clock_begin_frame();
    dp_sim_clock_set_ui_thread(true);

    dp_msg_window_t w;
    memset(&w, 0, sizeof w);
    dp_win_status_t st =
        msg_store_acquire_window(uid, 0, DP_MSG_WINDOW_MAX, &w);
    uint64_t stall = dp_sim_clock_frame_ui_stall_us();

    dp_sim_clock_set_ui_thread(false);
    dp_sim_clock_reset_for_test();

    CHECK(st == DP_WIN_LOADING,
          "m20a: a cold acquire reports LOADING (MEM-4), never a sync read");
    CHECK(stall == 0,
          "m20a: the cold acquire never reads on the UI thread");
    msg_store_release_window(&w);

    /* After the worker completes the fetches, the same acquire serves
     * the records — the retry loop's eventual answer (s3b_window_latest
     * is the established pump-retry pattern). */
    dp_win_status_t st2 = s3b_window_latest(uid, &w);
    CHECK(st2 == DP_WIN_OK,
          "m20a: the retried acquire resolves once the worker lands");
    CHECK(w.count == DP_MSG_WINDOW_MAX,
          "m20a: the resolved window carries the chat's newest records");
    CHECK(w.last_seq == 30, "m20a: the resolved window ends at seq 30");
    msg_store_release_window(&w);
}

/* S6/M20a (UI half) — a chat opened on a COLD history shows the F5c
 * skeleton for at least one frame, then the real content in place. The
 * chat is sealed on SD with nothing RAM-resident (the eviction setup of
 * the stall test above); opening the conversation must therefore report
 * LOADING first (skeleton up) and resolve to the full window after the
 * worker's fetches land — with zero app allocations across the
 * skeleton->chain transition (the pooled slots are rebound, not rebuilt). */
void test_m20a_cold_open_shows_skeleton(void)
{
    test_shell_ensure_init();
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid = s3b_chat("m20a-ui", 30, "m20au-m");
    msg_store_service_sync();   /* pages 0,1 -> SD; page 2 active + tail */
    s3b_evict_under("m20auf");  /* the chat detaches; ring holds its page */
    msg_store_service_sync();   /* ring drains to SD; tail removed */

    ui_chatview_set_back_cb(NULL);
    ui_shell_show_screen(UI_SCREEN_CONV);
    ui_chatview_open(uid, "M20A-UI");

    CHECK(ui_chatview_skeleton_shown(),
          "m20a-ui: a cold open shows the loading skeleton (MEM-4)");
    CHECK(!ui_chatview_empty_shown(),
          "m20a-ui: a cold open never claims 'No messages'");

    /* The retry loop's exact path: pump the worker's fetches and
     * re-acquire until the window resolves. */
    int guard = 0;
    while (ui_chatview_skeleton_shown() && guard++ < 64) {
        int g2 = 0;
        dp_stream_pending_t p;
        while (dp_stream_take_pending(&p) && g2++ < 64) {
            int s2 = 0;
            dp_stream_run_pending(&p, &s2);
        }
        ui_chatview_refresh();
    }
    CHECK(!ui_chatview_skeleton_shown(),
          "m20a-ui: the skeleton resolves once the worker lands");
    CHECK(ui_chatview_last_seq() == 30,
          "m20a-ui: the resolved conversation carries the real history");
    CHECK(!ui_chatview_empty_shown(),
          "m20a-ui: the resolved conversation is not the empty state");

    ui_compose_clear();
    ui_shell_request_screen(UI_SCREEN_HOME);
}

/* S6/M29(b) — the page-cache violation path must not lie. The cache's
 * refusing app is the model-layer store (DP_MSG_STORE_APP), not a kernel
 * app with a manifest: dp_kernel_close() on it would free nothing, and
 * the store would immediately re-acquire and re-violate — so closing is
 * meaningless here. The honest outcome is the degraded read (the fetch
 * is refused; the window reports LOADING and the conversation shows its
 * skeleton). The recorded message must say THAT, never the kernel path's
 * "<App> closed: memory limit" while g_quota_close stays false. */
void test_m29b_page_violation_message_honest(void)
{
    test_shell_ensure_init();
    ui_shell_test_install_hooks();   /* dp_kernel_init may have cleared them */
    ui_shell_test_clear_quota_violation();
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid = s3b_chat("m29b", 5, "m29b-m");
    msg_store_service_sync();
    s3b_evict_under("m29bf");
    msg_store_service_sync();

    /* Zero the store's cache quota: the next cold fetch is refused
     * (DP_PAGE_ERR_QUOTA fires the violation callback). */
    dp_page_cache_set_quota(DP_MSG_STORE_APP, 0, "Messaging");
    dp_msg_window_t w;
    memset(&w, 0, sizeof w);
    (void)msg_store_acquire_window(uid, 0, DP_MSG_WINDOW_MAX, &w);
    dp_page_cache_set_quota(DP_MSG_STORE_APP, 128, "Messaging");
    msg_store_release_window(&w);

    char msg[72];
    CHECK(ui_shell_test_quota_violation(msg, sizeof msg),
          "m29b: the page-cache refusal is recorded");
    CHECK(msg[0] != '\0' && strstr(msg, "closed") == NULL,
          "m29b: the record never claims a close that does not happen");

    ui_shell_run_iteration();
    const char *toast = ui_shell_test_toast();
    CHECK(toast != NULL && strcmp(toast, msg) == 0,
          "m29b: the toast carries the honest page-cache message");

    ui_compose_clear();
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_test_clear_quota_violation();
}

/* M24 — local_id() scans every chat through the synchronous read path.
 * Reproduce: seed 100 cold chats (all sealed to SD, out of staging),
 * mark the UI thread, compose_send_voice(): today's uniqueness scan
 * loads all 100 chats through msg_store_load_recent() — synchronous
 * storage reads ON the UI thread (audit: >1 s freezes). */
void test_m24_voice_local_id_no_stall(void)
{
    test_shell_ensure_init();
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    for (int i = 0; i < 100; i++) {
        char id[16];
        snprintf(id, sizeof id, "m24-%03d", i);
        s3b_chat(id, 1, id);
    }
    msg_store_service_sync();   /* every chat's page is durable on SD */

    chat_uid_t target = model_chat_uid_by_id("m24-050");
    CHECK(target != 0, "m24: the target chat exists");

    /* S3b/M24: warm the target into staging BEFORE the measured window.
     * A COLD chat's first append must re-read its sealed last page back
     * from SD to continue it — the F7 page model puts seq s on page
     * (s-1)/12, and re-staging a chat re-reads its last page so the next
     * seal cannot clobber the copy already on the card. That single-page
     * read is a separate, pre-existing (HEAD) cost of the page model, not
     * the M24 local-id scan this test pins (the scan is now RAM-only via
     * msg_store_id_resident). The warm-up append stages the chat and takes
     * its page read here, outside the measured window, so the window
     * captures the scan + an in-RAM append alone. */
    dp_msg_in_t warm;
    memset(&warm, 0, sizeof warm);
    warm.ts = 1730000200u;
    snprintf(warm.id, sizeof warm.id, "m24-warm");
    warm.body = "warm";
    warm.ack = UI_MSG_ACK_LOCAL;
    uint32_t wseq = 0;
    CHECK(msg_store_append(target, &warm, &wseq) == 0,
          "m24: the warm-up append lands");

    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(true);
    char out_id[32];
    compose_send_voice(target, 5, out_id, sizeof out_id);
    uint64_t stall = dp_sim_clock_frame_ui_stall_us();
    dp_sim_clock_set_ui_thread(false);

    CHECK(out_id[0] != '\0', "m24: the voice note got a local id");
    CHECK(stall == 0,
          "m24: the local-id uniqueness scan costs the UI thread zero stall");
    ui_compose_clear();
}

/* M33 (S4b): g_stats.ui_thread_writes was never incremented anywhere, so
 * the gate's ui_writes==0 assertions — load-harness profiles 1 and 4 and
 * the flush-discipline checks — were vacuous: the counter could not fail
 * no matter what the UI thread did. This is the audit's negative test:
 * flag the calling thread as the UI thread (the host-only dp_sim_clock
 * discriminator the io worker never sets), force a flush through the real
 * write path, and prove the counter records it. */
void test_m33_ui_thread_write_counted(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    tr_event_t e = ev_chat("m33", "M33");
    sync_apply(&e);
    chat_uid_t cid = model_chat_uid_by_id("m33");

    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = 1730000600u;
    snprintf(in.id, sizeof in.id, "m33-1");
    in.body = "counted";
    in.ack = UI_MSG_ACK_READ;
    uint32_t seq = 0;
    CHECK(msg_store_append(cid, &in, &seq) == 0, "m33: the append lands");

    msg_store_reset_stats();

    /* This thread is now "the UI thread"; force a flush (bypasses idle and
     * the 10 s cap) so a write actually happens through write_block, then
     * un-flag. The write must be counted. */
    dp_sim_clock_set_ui_thread(true);
    msg_store_flush_request();
    msg_store_worker_step(0);
    dp_sim_clock_set_ui_thread(false);

    msg_store_stats_t st;
    msg_store_stats(&st);
    CHECK(st.ui_thread_writes > 0,
          "m33: a storage write on the UI thread was counted "
          "(the counter is live, not dead code)");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}

/* ==================================================================== */
/* S4a — store records, durability and directory correctness            */
/* (audit 2026-12-04 M10..M14). Each test is the audit's reproduce      */
/* recipe: it fails on the unmodified tree and passes once the fix      */
/* lands. M11/M12 are ASan-visible (the over-read/overflow is silent on */
/* a plain build) — they live OUTSIDE the ASAN-exclusion block.         */
/* ==================================================================== */

#define S4A_WAL_MAGIC 0x31574C44u   /* DP_WAL_MAGIC ("DLW1"), private to the store */
#define S4A_WAL_SLOT  512u          /* DP_MSG_WAL_SLOT, private to the store       */
#define S4A_WAL_SLOTS 128u          /* DP_MSG_WAL_SLOTS, private to the store      */

/* Write one WAL slot image into a buffer, exactly the layout
 * wal_append_locked() produces: magic@0, seq@4, kind@8, len16@10,
 * crc@12, payload@16. M31: the slot CRC frames seq+kind+len16 together
 * with the payload (the store's wal_slot_crc feeds the same bytes in
 * the same order), so a hand-built slot must frame them too. */
static void s4a_wal_put_slot(uint8_t *wal, int slot, uint32_t seq,
                             uint16_t kind, const void *pl, size_t len)
{
    uint8_t *s = wal + (size_t)slot * S4A_WAL_SLOT;
    uint32_t magic = S4A_WAL_MAGIC;
    uint16_t len16 = (uint16_t)len;
    /* M31: CRC over [seq+kind+len16][payload] — the byte span the store
     * frames (header s[4..11] + payload). Contiguous here so the
     * one-shot dp_crc32 matches the store's incremental wal_slot_crc. */
    uint8_t crcbuf[8 + S4A_WAL_SLOT];
    memcpy(crcbuf, &seq, 4);
    memcpy(crcbuf + 4, &kind, 2);
    memcpy(crcbuf + 6, &len16, 2);
    memcpy(crcbuf + 8, pl, len);
    uint32_t crc = dp_crc32(crcbuf, 8 + len);
    memcpy(s, &magic, 4);
    memcpy(s + 4, &seq, 4);
    memcpy(s + 8, &kind, 2);
    memcpy(s + 10, &len16, 2);
    memcpy(s + 12, &crc, 4);
    memset(s + 16, 0, S4A_WAL_SLOT - 16);
    memcpy(s + 16, pl, len);
}

/* M10 — recovery's fixture/refusal scrub must zero the PHYSICAL slot of
 * the record it rejects. The replay loop visits records sorted by
 * wal_seq, but the scrub indexed g_wal[] with the SORTED position: a
 * fixture record with a LOWER wal_seq sitting at a HIGHER physical slot
 * zeroed the valid record's slot before the replay reached it.
 * Reproduce (audit): valid record at physical slot 0 with the higher
 * wal_seq, fixture record at slot 1 with the lower one; slot 0 must
 * survive recovery. */
void test_m10_recovery_scrubs_physical_slot(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    msg_store_reset_stats();

    static uint8_t wal[2 * S4A_WAL_SLOT];
    memset(wal, 0, sizeof wal);

    chat_uid_t uid = 0xA1100010u;
    dp_msg_rec_t good;
    memset(&good, 0, sizeof good);
    good.ts = 1730000001u;
    good.msg_seq = 1;
    snprintf(good.id, sizeof good.id, "m10-good");
    snprintf(good.body, sizeof good.body, "survivor");
    good.ack = UI_MSG_ACK_LOCAL;
    good.crc32 = dp_crc32((const uint8_t *)&good,
                          sizeof good - sizeof good.crc32);
    uint8_t pl[4 + sizeof(dp_msg_rec_t)];
    memcpy(pl, &uid, 4);
    memcpy(pl + 4, &good, sizeof good);

    dp_msg_rec_t fx;
    memset(&fx, 0, sizeof fx);
    fx.ts = 1730000000u;
    fx.msg_seq = 2;
    snprintf(fx.id, sizeof fx.id, "fx01");   /* a fixture-era id */
    fx.crc32 = dp_crc32((const uint8_t *)&fx,
                        sizeof fx - sizeof fx.crc32);
    uint8_t plf[4 + sizeof(dp_msg_rec_t)];
    memcpy(plf, &uid, 4);
    memcpy(plf + 4, &fx, sizeof fx);

    /* slot 0: the VALID record, wal_seq 5 (higher). slot 1: the
     * fixture, wal_seq 3 (lower) — the sorted replay visits the
     * fixture FIRST, and the old scrub zeroed slot 0 under it. */
    s4a_wal_put_slot(wal, 0, 5, DP_WAL_KIND_MSG, pl, sizeof pl);
    s4a_wal_put_slot(wal, 1, 3, DP_WAL_KIND_MSG, plf, sizeof plf);

    CHECK(hal_storage_write_file(HAL_STORAGE_USER, TEST_STORE_PATH,
                                 wal, sizeof wal) == 0,
          "m10: the hand-built WAL file lands");
    store_init();   /* boot recovery over the hand-built journal */

    dp_msg_rec_t out[4];
    int count = 0;
    msg_store_load_recent(uid, out, 4, &count);
    CHECK(count == 1, "m10: the valid record survived the fixture scrub");
    CHECK(count == 1 && strcmp(out[0].id, "m10-good") == 0,
          "m10: the survivor is the valid record");
    msg_store_stats_t st;
    msg_store_stats(&st);
    CHECK(st.recovered_foreign == 1,
          "m10: the fixture record was counted as foreign");
}

/* M31 — the WAL slot CRC frames the PAYLOAD only, so seq/kind/len16 are
 * left uncovered: a slot whose kind was corrupted still CRCs and is
 * replayed as a valid record, and a zeroed slot with intact magic parses
 * as kind=0. The slot header must be covered by the CRC. Reproduce
 * (audit): hand-build a MSG slot, corrupt its kind, boot recovery — the
 * slot must be REJECTED (torn, zeroed by the repair), not replayed. */
void test_m31_wal_kind_corruption_rejected(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    msg_store_reset_stats();

    static uint8_t wal[2 * S4A_WAL_SLOT];
    memset(wal, 0, sizeof wal);

    chat_uid_t uid = 0xA1100031u;
    dp_msg_rec_t good;
    memset(&good, 0, sizeof good);
    good.ts = 1730000031u;
    good.msg_seq = 1;
    snprintf(good.id, sizeof good.id, "m31-good");
    snprintf(good.body, sizeof good.body, "never resurrected");
    good.ack = UI_MSG_ACK_LOCAL;
    good.crc32 = dp_crc32((const uint8_t *)&good,
                          sizeof good - sizeof good.crc32);
    uint8_t pl[4 + sizeof(dp_msg_rec_t)];
    memcpy(pl, &uid, 4);
    memcpy(pl + 4, &good, sizeof good);

    /* A valid MSG slot, then corrupt its kind (slot 0, header offset 8)
     * to a value outside DP_WAL_KIND_*: the stored CRC no longer frames
     * the header it describes. */
    s4a_wal_put_slot(wal, 0, 7, DP_WAL_KIND_MSG, pl, sizeof pl);
    uint16_t bad_kind = 0;
    memcpy(wal + 8, &bad_kind, 2);

    CHECK(hal_storage_write_file(HAL_STORAGE_USER, TEST_STORE_PATH,
                                 wal, sizeof wal) == 0,
          "m31: the hand-built WAL file lands");
    store_init();   /* boot recovery over the hand-built journal */

    /* The corrupted record must not come back. */
    dp_msg_rec_t out[4];
    int count = 0;
    msg_store_load_recent(uid, out, 4, &count);
    CHECK(count == 0, "m31: the kind-corrupted record is not recovered");

    /* M31 discriminator: the slot was REJECTED (torn), so the torn-slot
     * repair zeroed it and rewrote the journal. A store whose CRC frames
     * the payload only parses the slot as valid (kind=0 -> no handler)
     * and leaves the file untouched — magic intact; the fixed store
     * rejects it and the repair rewrites slot 0 to zeroes. */
    static uint8_t back[16];
    size_t got = 0;
    CHECK(hal_storage_read_at(HAL_STORAGE_USER, TEST_STORE_PATH, 0,
                              back, sizeof back, &got) == 0 && got >= 4,
          "m31: the WAL header reads back after recovery");
    uint32_t magic0 = 0;
    memcpy(&magic0, back, 4);
    CHECK(magic0 == 0,
          "m31: the kind-corrupted slot was rejected (torn -> zeroed)");
}

/* M31 — page-header validation. read_page_sync() now runs every page it
 * loads through dp_chat_page_ok(): magic, version, the record count, the
 * requested page number (the tail mirror passes DP_MSG_PAGE_NO_ANY), and
 * the record-area CRC. A page failing any check is never returned as
 * message data. The SD page path needs a full seal/flush-to-SD lifecycle
 * to exercise end to end, so this drives the validator directly — the
 * same gate the reader now calls — and the existing page-read tests
 * confirm a valid page still loads (no regression). */
void test_m31_page_header_validation(void)
{
    static uint8_t page[DP_MSG_PAGE_BYTES];
    static uint8_t pristine[DP_MSG_PAGE_BYTES];
    static dp_msg_rec_t recs[DP_MSG_REC_PER_PAGE];
    memset(page, 0, sizeof page);

    for (int i = 0; i < (int)DP_MSG_REC_PER_PAGE; i++) {
        memset(&recs[i], 0, sizeof recs[i]);
        recs[i].ts = 1730000031u + (uint32_t)i;
        recs[i].msg_seq = (uint32_t)(i + 1);
        snprintf(recs[i].id, sizeof recs[i].id, "m31pg-%d", i);
        snprintf(recs[i].body, sizeof recs[i].body, "m31 page rec %d", i);
        recs[i].ack = UI_MSG_ACK_LOCAL;
        recs[i].crc32 = dp_crc32((const uint8_t *)&recs[i],
                                 sizeof recs[i] - sizeof recs[i].crc32);
        memcpy(page + DP_MSG_PAGE_HDR + (size_t)i * sizeof recs[i],
               &recs[i], sizeof recs[i]);
    }
    dp_chat_page_seal(page, 3, DP_MSG_REC_PER_PAGE);
    memcpy(pristine, page, sizeof page);

    /* A sealed page validates at its own number, and at ANY (the tail
     * mirror holds the newest page regardless of the requested one). */
    CHECK(dp_chat_page_ok(page, 3), "m31: a sealed page validates");
    CHECK(dp_chat_page_ok(page, DP_MSG_PAGE_NO_ANY),
          "m31: ANY page_no accepts the newest-page mirror");
    CHECK(!dp_chat_page_ok(page, 4), "m31: a mismatched page_no is rejected");

    /* Corrupt one header field at a time; each must be rejected. */
    dp_chat_page_hdr_t good;
    memcpy(&good, pristine, sizeof good);

    dp_chat_page_hdr_t h = good;
    h.magic = 0xDEADBEEFu;
    memcpy(page, &h, sizeof h);
    CHECK(!dp_chat_page_ok(page, 3), "m31: a bad magic is rejected");

    h = good;
    h.version = (uint16_t)(DP_MSG_PAGE_VERSION + 1);
    memcpy(page, &h, sizeof h);
    CHECK(!dp_chat_page_ok(page, 3), "m31: a bad version is rejected");

    h = good;
    h.count = (uint16_t)(DP_MSG_REC_PER_PAGE + 1);
    memcpy(page, &h, sizeof h);
    CHECK(!dp_chat_page_ok(page, 3),
          "m31: an out-of-range count is rejected");

    /* Corrupt the record area (the CRC covers it; the header does not). */
    memcpy(page, pristine, sizeof page);
    page[DP_MSG_PAGE_HDR] ^= 0xFF;
    CHECK(!dp_chat_page_ok(page, 3),
          "m31: a corrupt record area fails the CRC");

    /* Restore the pristine page; it validates again. */
    memcpy(page, pristine, sizeof page);
    CHECK(dp_chat_page_ok(page, 3), "m31: the restored page validates");
}

/* M31 — chat_dir header determinism. chat_dir_flush() writes a 20-byte
 * index header (magic, version, slots, slot_bytes, crc32) but left bytes
 * 10..11 unassigned — whatever the stack held reached the file on media.
 * They are reserved, so the fix defines them to zero. Lock that in: flush
 * a directory and assert the reserved header bytes on disk are zero, i.e.
 * the header a reader sees is deterministic. */
void test_m31_chat_dir_header_deterministic(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "m31_chat.idx");
    chat_dir_set_paths("m31_chat.idx", "m31_chat_archive.idx");
    chat_dir_init();
    chat_dir_upsert("m31-alice", "Alice", false, false);
    CHECK(chat_dir_flush() == 0, "m31: the directory flush lands");

    /* Read the 20-byte index header back off the file. */
    static uint8_t hdr[20];
    size_t got = 0;
    CHECK(hal_storage_read_at(HAL_STORAGE_USER, "m31_chat.idx", 0,
                              hdr, sizeof hdr, &got) == 0 && got == sizeof hdr,
          "m31: the index header reads back");

    /* The reserved bytes 10..11 are defined (zero), not stack garbage. */
    CHECK(hdr[10] == 0 && hdr[11] == 0,
          "m31: the reserved header bytes are deterministic (zero)");

    /* The magic the loader keys on is intact. */
    uint32_t magic = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                     ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
    CHECK(magic == 0x31435044u, "m31: the index magic is intact");

    hal_storage_remove(HAL_STORAGE_USER, "m31_chat.idx");
    hal_storage_remove(HAL_STORAGE_USER, "m31_chat_archive.idx");
    chat_dir_set_paths(NULL, NULL);
}

/* M11 — echo_fn() compared and copied the new id with sizeof r->id
 * (24 bytes) against the caller's NUL-terminated string: a short id in
 * a short allocation is a 24-byte over-read (ASan
 * heap-buffer-overflow). Reproduce (audit): strdup("m1") through
 * msg_store_consume_echo(). */
void test_m11_echo_short_id_no_overread(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid = 0xA1100011u;
    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = 1730000100u;
    snprintf(in.id, sizeof in.id, "m11-local");
    in.body = "hello";
    in.mine = true;
    in.ack = UI_MSG_ACK_PENDING;
    uint32_t seq = 0;
    CHECK(msg_store_append(uid, &in, &seq) == 0,
          "m11: the pending bubble stages");

    /* A 3-byte heap allocation: the old memcmp/memcpy read 24 bytes
     * from it — 21 past the end. Under ASan this is a hard failure. */
    char *short_id = strdup("m1");
    CHECK(short_id != NULL, "m11: the short id allocates");
    int r = msg_store_consume_echo(uid, 1730000100u, "hello", short_id,
                                   UI_MSG_ACK_SERVER);
    free(short_id);
    CHECK(r == 1, "m11: the echo applied to the short id");

    dp_msg_rec_t out[4];
    int count = 0;
    msg_store_load_recent(uid, out, 4, &count);
    CHECK(count == 1 && strcmp(out[0].id, "m1") == 0,
          "m11: the record now carries the short id");
    CHECK(count == 1 && out[0].ack == UI_MSG_ACK_SERVER,
          "m11: the ack landed with the rekey");
}

/* M12 — one-byte overflow on body reads. (a) The inline path wrote
 * buf[cap] when the body was at least cap long (the NUL landed one
 * past the caller's buffer). (b) The recovery spill read accepted a
 * file of exactly sizeof body and wrote body[got] one past the end.
 * Both are ASan-visible. Reproduce (audit): cap == strlen(body) and a
 * spill file exactly filling the buffer. */
void test_m12_body_read_no_one_byte_overflow(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    /* (a) inline body longer than the caller's buffer */
    chat_uid_t uid = 0xA1100012u;
    static char long_body[128];
    memset(long_body, 'x', sizeof long_body - 1);
    long_body[sizeof long_body - 1] = '\0';
    dp_msg_in_t in;
    memset(&in, 0, sizeof in);
    in.ts = 1730000200u;
    snprintf(in.id, sizeof in.id, "m12-a");
    in.body = long_body;
    in.ack = UI_MSG_ACK_LOCAL;
    uint32_t seq = 0;
    CHECK(msg_store_append(uid, &in, &seq) == 0,
          "m12: the long-body record stages");
    char small[8];
    bool trunc = false;
    int n = msg_store_read_body(uid, seq, small, sizeof small, &trunc);
    CHECK(n == (int)sizeof small - 1,
          "m12: the inline read caps at cap-1 with the NUL in bounds");
    CHECK(trunc, "m12: the truncated flag is set");
    CHECK(strcmp(small, "xxxxxxx") == 0, "m12: the prefix is intact");

    /* (b) a spill file of exactly DP_MSG_SPILL_MAX+1 bytes (a legacy /
     * corrupt size): recovery's spill read wrote body[sizeof body]. */
    store_test_reset();   /* clean slate for the recovery pass */
    dp_msg_rec_t sp;
    memset(&sp, 0, sizeof sp);
    sp.ts = 1730000201u;
    sp.msg_seq = 1;
    snprintf(sp.id, sizeof sp.id, "m12-b");
    sp.flags = DP_MSG_FLAG_BODY_SPILL;
    sp.media_size_bytes = DP_MSG_SPILL_MAX;
    memcpy(sp.body, "prefix", 7);
    sp.crc32 = dp_crc32((const uint8_t *)&sp,
                        sizeof sp - sizeof sp.crc32);
    uint8_t pl[4 + sizeof(dp_msg_rec_t)];
    memcpy(pl, &uid, 4);
    memcpy(pl + 4, &sp, sizeof sp);
    static uint8_t wal[S4A_WAL_SLOT];
    memset(wal, 0, sizeof wal);
    s4a_wal_put_slot(wal, 0, 0, DP_WAL_KIND_MSG, pl, sizeof pl);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, TEST_STORE_PATH,
                                 wal, sizeof wal) == 0,
          "m12: the WAL file lands");
    /* the corrupt-size spill file on SD (body_path layout) */
    char bp[64];
    snprintf(bp, sizeof bp, "wa/body_%08x_1.txt", (unsigned)uid);
    static char blob[DP_MSG_SPILL_MAX + 1];
    memset(blob, 'y', sizeof blob);
    CHECK(hal_storage_write_file(HAL_STORAGE_SD, bp, blob,
                                 sizeof blob) == 0,
          "m12: the corrupt-size spill file lands");
    store_init();   /* recovery: the spill read must not overflow */
    dp_msg_rec_t out[4];
    int count = 0;
    msg_store_load_recent(uid, out, 4, &count);
    CHECK(count == 1, "m12: the spilled record recovered");
    CHECK(count == 1 && strncmp(out[0].body, "prefix", 6) == 0,
          "m12: the record fell back to its inline prefix");

    /* teardown: the stray spill file is not in the file registry */
    hal_storage_remove(HAL_STORAGE_SD, bp);
}

/* M13 — unsigned underflows in the cold paths. (a) derive_cold()
 * computed (size/4096)-1 for a torn partial file (0 < size < 4096) ->
 * last_page = 0xFFFFFFFF; the guard must fall through to the tail
 * mirror instead of leaning on a 17 TB-offset read failing. (b)
 * recovery computed (msg_seq-1)/12 without msg_seq >= 1: a zero-seq
 * record underflowed rec_page and was resurrected with a fresh seq.
 * Reproduce (audit): a 170-byte chat_<uid8>.dat + the window path; a
 * zero-msg_seq WAL record. */
void test_m13_derive_recover_no_underflow(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();

    /* (a) a torn 170-byte chat file + a valid tail: derive must not
     * underflow — the tail still feeds the window. */
    chat_uid_t uid = 0xA1100013u;
    static uint8_t torn[170];
    memset(torn, 0xAB, sizeof torn);
    char cp[64];
    snprintf(cp, sizeof cp, "wa/chat_%08x.dat", (unsigned)uid);
    CHECK(hal_storage_write_file(HAL_STORAGE_SD, cp, torn,
                                 sizeof torn) == 0,
          "m13: the torn chat file lands");
    /* a valid tail mirror: page 0 with three records */
    static uint8_t page[DP_MSG_PAGE_BYTES];
    memset(page, 0, sizeof page);
    dp_chat_page_hdr_t *hdr = (dp_chat_page_hdr_t *)page;
    hdr->magic = DP_MSG_PAGE_MAGIC;
    hdr->page_no = 0;
    hdr->version = DP_MSG_PAGE_VERSION;
    hdr->count = 3;
    for (int i = 0; i < 3; i++) {
        dp_msg_rec_t *r = (dp_msg_rec_t *)(page + DP_MSG_PAGE_HDR +
                                           (size_t)i * sizeof *r);
        memset(r, 0, sizeof *r);
        r->ts = 1730000300u + (uint32_t)i;
        r->msg_seq = (uint32_t)(i + 1);
        snprintf(r->id, sizeof r->id, "m13-%d", i);
        snprintf(r->body, sizeof r->body, "tail %d", i);
        r->ack = UI_MSG_ACK_LOCAL;
        r->crc32 = dp_crc32((const uint8_t *)r,
                            sizeof *r - sizeof r->crc32);
    }
    hdr->crc32 = dp_chat_page_crc(page);
    char tp[48];
    snprintf(tp, sizeof tp, "tail_%08x.dat", (unsigned)uid);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, tp, page,
                                 sizeof page) == 0,
          "m13: the tail mirror lands");

    store_init();
    dp_msg_rec_t out[8];
    int count = 0;
    msg_store_load_recent(uid, out, 8, &count);
    CHECK(count == 3, "m13: the torn file does not hide the tail mirror");
    CHECK(count == 3 && strcmp(out[0].id, "m13-0") == 0,
          "m13: the tail's records are served in order");

    /* (b) a zero-msg_seq WAL record on a FRESH uid: recovery must skip
     * it, not underflow rec_page and resurrect it with a fresh seq. */
    store_test_reset();
    chat_uid_t uid2 = 0xA1100014u;
    dp_msg_rec_t z;
    memset(&z, 0, sizeof z);
    z.ts = 1730000300u;
    z.msg_seq = 0;   /* invalid: seq is 1-based */
    snprintf(z.id, sizeof z.id, "m13-zero");
    snprintf(z.body, sizeof z.body, "zero");
    z.ack = UI_MSG_ACK_LOCAL;
    z.crc32 = dp_crc32((const uint8_t *)&z, sizeof z - sizeof z.crc32);
    uint8_t pl[4 + sizeof(dp_msg_rec_t)];
    memcpy(pl, &uid2, 4);
    memcpy(pl + 4, &z, sizeof z);
    static uint8_t wal[S4A_WAL_SLOT];
    memset(wal, 0, sizeof wal);
    s4a_wal_put_slot(wal, 0, 0, DP_WAL_KIND_MSG, pl, sizeof pl);
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, TEST_STORE_PATH,
                                 wal, sizeof wal) == 0,
          "m13: the WAL file lands");
    store_init();
    msg_store_load_recent(uid2, out, 8, &count);
    CHECK(count == 0,
          "m13: the zero-seq record is skipped, not resurrected");

    /* teardown: the stray files are not in the file registry */
    hal_storage_remove(HAL_STORAGE_USER, tp);
    hal_storage_remove(HAL_STORAGE_SD, cp);
}

/* M14a — a WAL drain write that fails must re-dirty its slot, not drop
 * the record. S3b landed the snapshot-then-clear protocol; this test is
 * the audit's reproduce (inject the failed write) locking it: a torn
 * slot is retried by the next drain, and a reboot recovers every
 * record. */
void test_m14a_wal_dirty_survives_failed_write(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uid = 0xA1100015u;
    for (int i = 0; i < 3; i++) {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        in.ts = 1730000400u + (uint32_t)i;
        snprintf(in.id, sizeof in.id, "m14a-%d", i);
        in.body = "dur";
        in.ack = UI_MSG_ACK_LOCAL;
        uint32_t seq = 0;
        CHECK(msg_store_append(uid, &in, &seq) == 0,
              "m14a: the append lands");
    }
    /* cut the next write: the first slot's drain write tears */
    hal_storage_test_cut_writes(1);
    msg_store_service_sync();
    hal_storage_test_cut_writes(0);
    /* the torn slot is dirty again: the next drain retries it */
    msg_store_service_sync();
    store_test_reboot_raw();   /* raw: no service to repair the file */

    dp_msg_rec_t out[8];
    int count = 0;
    msg_store_load_recent(uid, out, 8, &count);
    CHECK(count == 3,
          "m14a: all three records survive the failed drain write");
}

/* M14b — the circular journal must not overwrite an UNDRAINED slot.
 * 129 appends with no drain in between: entry 129 targets slot 0,
 * which still holds undrained entry 0. The overflow must park the new
 * record (RAM ring), never clobber the slot. Reproduce (audit): WAL
 * past 128 dirty entries — after the drain, slot 0 still holds
 * wal_seq 0 (pre-fix: it held wal_seq 128; entry 0 destroyed). */
void test_m14b_wal_overflow_preserves_undrained(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    /* 11 chats x <= 12 records: no chat seals a page, so no append is
     * ever refused and no seal write intervenes. 129 appends fill the
     * 128-slot journal with every entry undrained. */
    int total = 0;
    for (int c = 0; c < 11; c++) {
        chat_uid_t uid = 0xA11000B0u + (uint32_t)c;
        int n = (c < 10) ? 12 : 9;   /* 120 + 9 = 129 */
        for (int i = 0; i < n; i++) {
            dp_msg_in_t in;
            memset(&in, 0, sizeof in);
            in.ts = 1730000500u + (uint32_t)total;
            snprintf(in.id, sizeof in.id, "m14b-%02d-%02d", c, i);
            in.body = "ovf";
            in.ack = UI_MSG_ACK_LOCAL;
            uint32_t seq = 0;
            CHECK(msg_store_append(uid, &in, &seq) == 0,
                  "m14b: the append lands");
            total++;
        }
    }
    CHECK(total == 129, "m14b: 129 undrained appends");

    msg_store_service_sync();   /* the drain */

    /* read the journal file back: slot k must hold wal_seq k */
    static uint8_t walimg[S4A_WAL_SLOTS * S4A_WAL_SLOT];
    size_t got = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, TEST_STORE_PATH,
                                walimg, sizeof walimg, &got) == 0,
          "m14b: the journal file reads back");
    uint32_t magic0, seq0, seq1;
    memcpy(&magic0, walimg + 0 * S4A_WAL_SLOT + 0, 4);
    memcpy(&seq0, walimg + 0 * S4A_WAL_SLOT + 4, 4);
    memcpy(&seq1, walimg + 1 * S4A_WAL_SLOT + 4, 4);
    CHECK(magic0 == S4A_WAL_MAGIC, "m14b: slot 0 holds a record");
    CHECK(seq0 == 0,
          "m14b: slot 0 still holds wal_seq 0 — the undrained record "
          "was not overwritten");
    CHECK(seq1 == 1, "m14b: slot 1 holds wal_seq 1");
}

/* M14c — the worker's work gate and pressure class must count the
 * eviction ring: a busy ring entry (an evicted page whose SD write has
 * not landed) is work, and it is pressure-class work (exempt from the
 * 10 s cap). Reproduce (audit): evict under pressure with the write
 * failing, then a non-forced step must still retry it. */
void test_m14c_worker_gate_counts_eviction_ring(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t a = s3b_chat("m14c-a", 3, "m14c-a");
    (void)a;
    msg_store_service_sync();
    s3b_evict_under("m14c");   /* A's page detaches into the ring */
    storage_device_sd_eject();
    msg_store_service_sync();   /* the ring write fails: entry stays busy */
    storage_device_sd_insert();

    msg_store_stats_t st0;
    msg_store_stats(&st0);
    msg_store_worker_step(1000);   /* NOT forced: the gates must see work */
    msg_store_stats_t st1;
    msg_store_stats(&st1);
    CHECK(st1.page_flushes > st0.page_flushes,
          "m14c: the busy eviction ring is work for a non-forced step");
}

/* M14d — the queued tail-file removal must not run until the evicted
 * page has actually reached the card. Reproduce (audit): evict a chat,
 * make its page write fail (SD absent), and the tail must survive; once
 * the page lands, the removal runs. */
void test_m14d_tail_delete_waits_for_landing(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t a = s3b_chat("m14d-a", 3, "m14d-a");
    msg_store_service_sync();   /* A's tail mirror lands on flash */
    s3b_evict_under("m14d");    /* A's page detaches; tail delete queued */

    char tp[48];
    snprintf(tp, sizeof tp, "tail_%08x.dat", (unsigned)a);
    size_t len = 0;
    CHECK(hal_storage_size(HAL_STORAGE_USER, tp, &len) == 0 && len > 0,
          "m14d: A's tail mirror is on flash");

    storage_device_sd_eject();
    msg_store_service_sync();   /* the page write fails: nothing landed */
    CHECK(hal_storage_size(HAL_STORAGE_USER, tp, &len) == 0 && len > 0,
          "m14d: the tail survives until the evicted page lands");

    storage_device_sd_insert();
    msg_store_service_sync();   /* the page lands; now the tail goes */
    CHECK(hal_storage_size(HAL_STORAGE_USER, tp, &len) != 0,
          "m14d: the tail is removed once the page has landed");
}

/* M14e — flash pressure must reclaim only tails whose chat truly has a
 * durable SD copy. file_size > 0 is not durability: a torn partial file
 * and a chat with an unsealed staging page are both not durable.
 * Reproduce (audit): flash pressure on a chat with a stray partial SD
 * file — its tail must survive; a genuinely durable chat's tail is the
 * legitimate victim. */
void test_m14e_pressure_reclaims_only_sd_backed(void)
{
    msg_store_reset(true);
    storage_device_set_config(96 * 1024, 8 * 1024 * 1024, 1, 0,
                              "data-m14e");
    storage_device_ensure_dirs();
    msg_store_reset_stats();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();

    /* Chat A: three messages + a stray 512-byte SD file (a torn write
     * from a power cut). The staging page is unsealed: A is NOT durable. */
    chat_uid_t ua = 0xA11000E1u;
    for (int i = 0; i < 3; i++) {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        in.ts = 1730000600u + (uint32_t)i;
        snprintf(in.id, sizeof in.id, "m14e-a-%d", i);
        in.body = "pa";
        in.ack = UI_MSG_ACK_LOCAL;
        uint32_t seq = 0;
        int rc = msg_store_append(ua, &in, &seq);
        if (rc != 0) {
            msg_store_service_sync();
            rc = msg_store_append(ua, &in, &seq);
        }
        CHECK(rc == 0, "m14e: A's append lands");
    }
    msg_store_service_sync();   /* A's tail lands on flash */
    char sp[64];
    static uint8_t seed[512];
    memset(seed, 0xAB, sizeof seed);
    snprintf(sp, sizeof sp, "wa/chat_%08x.dat", (unsigned)ua);
    CHECK(hal_storage_write_file(HAL_STORAGE_SD, sp, seed,
                                 sizeof seed) == 0,
          "m14e: the stray partial SD file lands");

    /* Chat D: 25 messages — pages 0 and 1 sealed and flushed, the
     * active page 2 empty. D IS durable; its (empty) tail is the
     * legitimate reclamation victim. */
    chat_uid_t ud = 0xA11000E2u;
    for (int i = 0; i < 25; i++) {
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        in.ts = 1730000700u + (uint32_t)i;
        snprintf(in.id, sizeof in.id, "m14e-d-%02d", i);
        in.body = "pd";
        in.ack = UI_MSG_ACK_LOCAL;
        uint32_t seq = 0;
        int rc = msg_store_append(ud, &in, &seq);
        if (rc != 0) {
            msg_store_service_sync();
            rc = msg_store_append(ud, &in, &seq);
        }
        CHECK(rc == 0, "m14e: D's append lands");
    }
    msg_store_service_sync();   /* D's sealed pages land on SD */

    /* Fill the measured flash volume past the 90% trigger. */
    uint64_t total = storage_device_total(0);
    static uint8_t fill[8 * 1024];
    memset(fill, 0xCD, sizeof fill);
    char fp[24];
    for (int i = 0; i < 24; i++) {
        if (storage_device_flash_used() * 10 >= total * 9) {
            break;
        }
        snprintf(fp, sizeof fp, "m14e_fill_%d", i);
        if (hal_storage_write_file(HAL_STORAGE_USER, fp, fill,
                                   sizeof fill) != 0) {
            break;   /* ENOSPC: the volume is as full as it gets */
        }
    }
    uint64_t free_b = 0, tot_b = 0;
    hal_storage_info(HAL_STORAGE_USER, &free_b, &tot_b);
    uint32_t used_pct =
        (uint32_t)((tot_b - free_b) * 100 / (tot_b ? tot_b : 1));
    CHECK(used_pct >= 90, "m14e: the volume is filled past the trigger");

    /* The pressure pass. */
    msg_store_service_sync();
    msg_store_stats_t st;
    msg_store_stats(&st);
    CHECK(st.ui_thread_writes == 0,
          "m14e: eviction stayed off the UI thread");

    char tp[48];
    size_t len = 0;
    snprintf(tp, sizeof tp, "tail_%08x.dat", (unsigned)ua);
    CHECK(hal_storage_size(HAL_STORAGE_USER, tp, &len) == 0 && len > 0,
          "m14e: A's tail survived — a stray partial SD file is not "
          "durability");
    snprintf(tp, sizeof tp, "tail_%08x.dat", (unsigned)ud);
    CHECK(st.tail_pressure_evictions >= 1,
          "m14e: the reclaimer evicted a tail under pressure");
    CHECK(hal_storage_size(HAL_STORAGE_USER, tp, &len) != 0,
          "m14e: the durable chat's tail was reclaimed");

    /* Teardown (mirrors F5c). */
    msg_store_reset(true);
    for (int i = 0; i < 24; i++) {
        char fp2[24];
        snprintf(fp2, sizeof fp2, "m14e_fill_%d", i);
        hal_storage_remove(HAL_STORAGE_USER, fp2);
    }
    hal_storage_remove(HAL_STORAGE_SD, sp);
    store_test_reset();
    storage_device_set_config(0, 0, 1, 0, NULL);
    msg_store_reset_stats();
    rmdir("data-m14e/user");
    rmdir("data-m14e/system");
    rmdir("data-m14e/sd/wa");
    rmdir("data-m14e/sd");
    rmdir("data-m14e");
}

/* Stage 3: 2-tier store invariants — no tail_*.dat files, evicted pages in
 * g_pending remain readable/ackable/rekeyable BEFORE flush, and 100% of
 * 20-chat (>16 staging slots) records survive reboot. */
void test_stage3_2tier_durability(void)
{
    store_set_path(TEST_STORE_PATH);
    store_test_reset();
    store_init();

    chat_uid_t uids[20];
    for (int i = 0; i < 20; i++) {
        char jid[32], name[32];
        snprintf(jid, sizeof jid, "s3-%02d@c.us", i);
        snprintf(name, sizeof name, "S3 %02d", i);
        uids[i] = chat_dir_upsert(jid, name, false, false);
        dp_msg_in_t in;
        memset(&in, 0, sizeof in);
        in.ts = 1733500000u + (uint32_t)i;
        snprintf(in.id, sizeof in.id, "s3-m-%02d", i);
        in.body = "two-tier msg";
        in.mine = true;
        in.ack = UI_MSG_ACK_PENDING;
        uint32_t seq = 0;
        CHECK(msg_store_append(uids[i], &in, &seq) == 0,
              "stage3: append across 20 chats (>16 staging slots)");
    }

    /* Chat 0 was evicted from g_stage[16] into g_pending[16], NOT yet flushed:
     * MUST still be readable, id-resident, and ackable (M15/M16 impossible)! */
    CHECK(msg_store_id_resident(uids[0], "s3-m-00"),
          "stage3: evicted chat 0 still id-resident in g_pending");
    CHECK(msg_store_ack(uids[0], "s3-m-00", UI_MSG_ACK_READ) == 1,
          "stage3: evicted chat 0 ackable in-place before flush");
    dp_msg_rec_t recs[4];
    int cnt = 0;
    msg_store_load_recent(uids[0], recs, 4, &cnt);
    CHECK(cnt == 1 && recs[0].ack == UI_MSG_ACK_READ,
          "stage3: evicted chat 0 readable with updated ack before flush");

    /* Flush and verify ZERO tail_*.dat files were written to flash. */
    msg_store_service_sync();
    char tp[48];
    snprintf(tp, sizeof tp, "tail_%08x.dat", (unsigned)uids[0]);
    size_t tsz = 0;
    CHECK(hal_storage_size(HAL_STORAGE_USER, tp, &tsz) != 0,
          "stage3: 2-tier store creates no tail_*.dat mirrors on flash");

    /* Reboot and verify all 20 chats + chat 0's READ ack survived. */
    store_test_reboot_raw();
    int survived = 0;
    for (int i = 0; i < 20; i++) {
        cnt = 0;
        msg_store_load_recent(uids[i], recs, 4, &cnt);
        if (cnt == 1) survived++;
    }
    CHECK(survived == 20, "stage3: all 20 chats survived reboot");
    cnt = 0;
    msg_store_load_recent(uids[0], recs, 4, &cnt);
    CHECK(cnt == 1 && recs[0].ack == UI_MSG_ACK_READ,
          "stage3: chat 0 READ ack survived reboot");

    store_test_reset();
    store_set_path(TEST_STORE_PATH);
}
