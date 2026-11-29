/*
 * test_host.c — first host unit tests (spec §16.1, issue #7).
 *
 * Two modules, both display-free by design:
 *   - ui_text_base_dir(): the data-text direction rule on its own.
 *   - ui_geometry: every derived metric at the four sizes that matter
 *     (the identity 320x480 plus the three most-used non-defaults),
 *     including the clamps and the softkey-hidden case.
 *
 * No framework: main() + checks + a PASS/FAIL summary, exit code 0 iff all
 * pass. `just test-host` builds and runs it; `just check` includes it in the
 * local gate.
 */

#include <stdio.h>
#include <string.h>

#include "hal/hal_gram.h"
#include "hal/hal_storage.h"
#include "model/chat_model.h"
#include "model/messages.h"
#include "model/settings.h"
#include "model/sync.h"
#include "ui/ui_theme.h"
#include "ui/ui_geometry.h"
#include "ui/ui_input.h"
#include "ui/ui_text.h"

static int n_pass = 0;
static int n_fail = 0;

#define CHECK(cond, name) do {                                   \
    if (cond) {                                                  \
        n_pass++;                                                \
    } else {                                                     \
        n_fail++;                                                \
        printf("FAIL %s (line %d)\n", name, __LINE__);           \
    }                                                            \
} while (0)

/* ------------------------------------------------------------------ */
/* ui_text_base_dir — RTL when strong Hebrew/Arabic letters outnumber  */
/* strong LTR ones; neutral (digits, punctuation, emoji) never votes.  */
/* ------------------------------------------------------------------ */

static void test_ui_text(void)
{
    CHECK(ui_text_base_dir(NULL) == LV_BASE_DIR_LTR, "text: NULL -> LTR");
    CHECK(ui_text_base_dir("") == LV_BASE_DIR_LTR, "text: empty -> LTR");
    CHECK(ui_text_base_dir("hello world") == LV_BASE_DIR_LTR, "text: latin -> LTR");

    /* shalom (Hebrew) */
    CHECK(ui_text_base_dir("\xd7\xa9\xd7\x9c\xd7\x9e\xd7\x95\xd7\x9d") == LV_BASE_DIR_RTL,
          "text: hebrew -> RTL");
    /* salam (Arabic) */
    CHECK(ui_text_base_dir("\xd8\xb3\xd9\x84\xd8\xa7\xd9\x85") == LV_BASE_DIR_RTL,
          "text: arabic -> RTL");

    /* Mixed: LTR majority stays an LTR paragraph. */
    CHECK(ui_text_base_dir("a b c \xd7\x9d") == LV_BASE_DIR_LTR,
          "text: 3 ltr + 1 rtl -> LTR");
    CHECK(ui_text_base_dir("a\xd7\x9d\xd7\xaa") == LV_BASE_DIR_RTL,
          "text: 1 ltr + 2 rtl -> RTL");
    /* A tie is not Hebrew-dominant. */
    CHECK(ui_text_base_dir("a\xd7\x9d") == LV_BASE_DIR_LTR,
          "text: 1 ltr + 1 rtl (tie) -> LTR");

    /* Neutrals never vote. */
    CHECK(ui_text_base_dir("12345 !?..") == LV_BASE_DIR_LTR,
          "text: digits+punct only -> LTR");
    /* Arabic-Indic digits are excluded from the RTL set. */
    CHECK(ui_text_base_dir("\xd9\xa1\xd9\xa2\xd9\xa3") == LV_BASE_DIR_LTR,
          "text: arabic-indic digits -> LTR");
    /* Malformed bytes decode to U+FFFD (neutral), never crash or loop. */
    CHECK(ui_text_base_dir("\xff\xfe") == LV_BASE_DIR_LTR,
          "text: malformed bytes -> LTR");

    /* Greek is a strong LTR script here. */
    CHECK(ui_text_base_dir("\xce\xb1\xd9\xa1") == LV_BASE_DIR_LTR,
          "text: greek + arabic-indic digit -> LTR");
}

/* ------------------------------------------------------------------ */
/* ui_geometry — derived metrics at the sizes that matter.             */
/* ------------------------------------------------------------------ */

static void test_ui_geometry(void)
{
    /* 320x480 — the identity: every formula equals the old constant. */
    ui_geometry_set(320, 480);
    CHECK(ui_geom_w() == 320 && ui_geom_h() == 480, "geom 320x480: panel size");
    CHECK(ui_status_h() == 26, "geom 320x480: status_h");
    CHECK(ui_softkey_h() == 36, "geom 320x480: softkey_h");
    CHECK(ui_content_y() == 26, "geom 320x480: content_y");
    CHECK(ui_content_h() == 418, "geom 320x480: content_h");
    CHECK(ui_row_h() == 55, "geom 320x480: row_h");
    CHECK(ui_sidebar_w() == 190, "geom 320x480: sidebar_w");
    CHECK(ui_sidebar_row_h() == 40, "geom 320x480: sidebar_row_h");
    CHECK(ui_home_card_w() == 96, "geom 320x480: home_card_w");

    /* 240x320 — small panel: the clamps bite (status 18, softkey 28,
     * row 40, sidebar_w 150, sidebar_row 32). */
    ui_geometry_set(240, 320);
    CHECK(ui_geom_w() == 240 && ui_geom_h() == 320, "geom 240x320: panel size");
    CHECK(ui_status_h() == 18, "geom 240x320: status_h");
    CHECK(ui_softkey_h() == 28, "geom 240x320: softkey_h");
    CHECK(ui_content_y() == 18, "geom 240x320: content_y");
    CHECK(ui_content_h() == 274, "geom 240x320: content_h");
    CHECK(ui_row_h() == 40, "geom 240x320: row_h");
    CHECK(ui_sidebar_w() == 150, "geom 240x320: sidebar_w");
    CHECK(ui_sidebar_row_h() == 32, "geom 240x320: sidebar_row_h");
    CHECK(ui_home_card_w() == 69, "geom 240x320: home_card_w");

    /* 480x800 — tall tablet: softkey and row hit their upper clamps. */
    ui_geometry_set(480, 800);
    CHECK(ui_geom_w() == 480 && ui_geom_h() == 800, "geom 480x800: panel size");
    CHECK(ui_status_h() == 43, "geom 480x800: status_h");
    CHECK(ui_softkey_h() == 54, "geom 480x800: softkey_h");
    CHECK(ui_content_y() == 43, "geom 480x800: content_y");
    CHECK(ui_content_h() == 703, "geom 480x800: content_h");
    CHECK(ui_row_h() == 84, "geom 480x800: row_h");
    CHECK(ui_sidebar_w() == 285, "geom 480x800: sidebar_w");
    CHECK(ui_sidebar_row_h() == 64, "geom 480x800: sidebar_row_h");
    CHECK(ui_home_card_w() == 149, "geom 480x800: home_card_w");

    /* 1280x720 — wide tablet: sidebar_w hits its 420 upper clamp. */
    ui_geometry_set(1280, 720);
    CHECK(ui_geom_w() == 1280 && ui_geom_h() == 720, "geom 1280x720: panel size");
    CHECK(ui_status_h() == 39, "geom 1280x720: status_h");
    CHECK(ui_softkey_h() == 54, "geom 1280x720: softkey_h");
    CHECK(ui_content_y() == 39, "geom 1280x720: content_y");
    CHECK(ui_content_h() == 627, "geom 1280x720: content_h");
    CHECK(ui_row_h() == 83, "geom 1280x720: row_h");
    CHECK(ui_sidebar_w() == 420, "geom 1280x720: sidebar_w");
    CHECK(ui_sidebar_row_h() == 60, "geom 1280x720: sidebar_row_h");
    CHECK(ui_home_card_w() == 416, "geom 1280x720: home_card_w");

    /* Softkeys hidden: the bar gives its height back to the content. */
    ui_geometry_set(320, 480);
    ui_geometry_set_softkeys(false);
    CHECK(ui_geom_softkeys() == false, "geom softkeys: flag off");
    CHECK(ui_softkey_h() == 0, "geom softkeys hidden: softkey_h");
    CHECK(ui_content_h() == 454, "geom softkeys hidden: content_h");
    ui_geometry_set_softkeys(true);
    CHECK(ui_geom_softkeys() == true, "geom softkeys: flag on");

    /* Soft-key caps (issue #14): three derived caps always fit the panel.
     * The 320 identity is the old 98/104 pair; every other width keeps the
     * third cap on the panel. */
    static const int cap_widths[] = { 120, 200, 240, 320, 480, 1280 };
    for (unsigned i = 0; i < sizeof cap_widths / sizeof cap_widths[0]; i++) {
        int w = cap_widths[i];
        ui_geometry_set(w, 480);
        int cw = ui_sk_cap_w();
        int pitch = ui_sk_cap_pitch();
        CHECK(cw > 0 && pitch > cw, "geom caps: width and pitch positive");
        CHECK(UI_SK_CAP_INSET + 2 * pitch + cw <= w,
              "geom caps: all three fit the panel");
        if (w == 320) {
            CHECK(cw == 98 && pitch == 104, "geom caps: 320 identity 98/104");
        }
    }
    ui_geometry_set(320, 480);

    /* Out-of-range sizes are clamped to the sane window. */
    ui_geometry_set(50, 50);
    CHECK(ui_geom_w() == 120 && ui_geom_h() == 160, "geom clamp: 50x50 -> 120x160");
}

/* ------------------------------------------------------------------ */
/* ui_key_repeat_next_interval — the §14.8 halving ladder: 200 -> 100  */
/* -> 50 -> 40, and the floor holds from there on.                     */
/* ------------------------------------------------------------------ */

static void test_key_repeat(void)
{
    uint32_t iv = UI_KEY_REPEAT_START_MS;
    CHECK(iv == 200, "repeat: start interval is 200 ms");
    iv = ui_key_repeat_next_interval(iv);
    CHECK(iv == 100, "repeat: 200 -> 100");
    iv = ui_key_repeat_next_interval(iv);
    CHECK(iv == 50, "repeat: 100 -> 50");
    iv = ui_key_repeat_next_interval(iv);
    CHECK(iv == UI_KEY_REPEAT_MIN_MS, "repeat: 50 -> floor 40");
    iv = ui_key_repeat_next_interval(iv);
    CHECK(iv == UI_KEY_REPEAT_MIN_MS, "repeat: floor holds at 40");
}

/* ------------------------------------------------------------------ */
/* model_chats_slice — the per-category slice builder (spec §16.4).   */
/* The UI's chat list reads its rows from here; these checks pin the  */
/* contract: order, membership, caps, synthetic rows, empty state.    */
/* ------------------------------------------------------------------ */

static void test_model_chats(void)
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
/* font preferences — the two independent rings (issue #16), and the   */
/* corrupt-value fallback that keeps each role on its own default.     */
/* ------------------------------------------------------------------ */

static void test_ui_font_prefs(void)
{
    CHECK(ui_face_lookup("silk") == UI_FACE_SILKSCREEN,
          "font: face lookup by short name");
    CHECK(ui_face_lookup("Silkscreen") == UI_FACE_SILKSCREEN,
          "font: face lookup by full name");
    CHECK(ui_face_lookup("nope") < 0, "font: unknown face rejected");

    model_settings_reset();

    /* The FACE ring keeps the size; the SIZE ring keeps the face. */
    ui_font_pref_t a = ui_font_pref(UI_FONT_HEADER);
    ui_font_face_next(UI_FONT_HEADER);
    ui_font_pref_t b = ui_font_pref(UI_FONT_HEADER);
    CHECK(b.px == a.px, "font: face change keeps the size");
    CHECK(b.face != a.face, "font: face change moves the face");

    ui_font_size_next(UI_FONT_HEADER);
    ui_font_pref_t c = ui_font_pref(UI_FONT_HEADER);
    CHECK(c.face == b.face, "font: size change keeps the face");
    CHECK(c.px != b.px, "font: size change moves the size");

    /* A stored value outside the rings falls back to THAT role's default,
     * not to another role's face/size (the old fallback was header's). */
    model_settings_set_font(UI_FONT_SUBTEXT, 200, 16);
    CHECK(ui_font_pref(UI_FONT_SUBTEXT).face == UI_FACE_PIXELIFY,
          "font: corrupt face falls back to the role default");
    model_settings_set_font(UI_FONT_TEXT, UI_FACE_VT323, 0);
    CHECK(ui_font_pref(UI_FONT_TEXT).px == UI_FONT_BODY_L_PX,
          "font: corrupt size falls back to the role default");

    hal_storage_remove(HAL_STORAGE_USER, "settings");
    model_settings_reset();
}

/* ------------------------------------------------------------------ */
/* model settings — the round-trip through hal_storage (spec §16.4).  */
/* Mutate, save, wipe memory, load: every value must come back. The    */
/* parser's leniency is pinned too: unknown keys ignored, missing     */
/* keys keep factory values, bad versions void the file.              */
/* ------------------------------------------------------------------ */

static void test_model_settings(void)
{
    /* The test process starts at the factory defaults. */
    model_settings_reset();
    const model_settings_t *s = model_settings();
    CHECK(s->softkeys == true, "settings: factory softkeys on");
    CHECK(s->menu_style == MODEL_MENU_CAROUSEL, "settings: factory menu carousel");
    CHECK(strcmp(s->speeddial[0], "Mom") == 0, "settings: factory dial 0 Mom");

    /* Mutate the live state (each mutator also saves). */
    model_settings_set_menu_style(MODEL_MENU_GRID);
    model_settings_set_theme(MODEL_THEME_LIGHT);
    model_settings_set_softkeys(false);
    model_settings_set_font(0, 3, 32);   /* Headers  Jersey 32 */
    model_settings_set_font(1, 3, 20);   /* Text     Jersey 20 */
    model_settings_set_font(2, 0, 20);   /* Subtext  VT323  20 */
    model_settings_set_speeddial(2, "Work");
    model_settings_cycle_heldpress(1);   /* slot 1: none -> new message */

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
    CHECK(s->fonts[0].face == 3 && s->fonts[0].px == 32,
          "settings: header font round-trip");
    CHECK(s->fonts[1].face == 3 && s->fonts[1].px == 20,
          "settings: text font round-trip");
    CHECK(s->fonts[2].face == 0 && s->fonts[2].px == 20,
          "settings: subtext font round-trip");
    CHECK(strcmp(s->speeddial[2], "Work") == 0, "settings: speeddial round-trip");
    CHECK(s->heldpress[1] == MODEL_HP_NEW_MESSAGE, "settings: heldpress round-trip");

    /* Lenient parsing: unknown keys ignored, out-of-range values rejected,
     * missing keys keep their factory value. */
    const char *lenient =
        "1\n"
        "menu_style=2\n"
        "bogus_key=whatever\n"
        "theme=99\n"          /* out of range: ignored              */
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
    CHECK(strcmp(s->speeddial[0], "Mom") == 0, "settings: missing keys keep factory");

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
/* sync — transport events applied to the live store. A fake transport  */
/* is just a sequence of tr_event_t fed to sync_apply, which is exactly */
/* what the UI thread does one level up (tr_poll -> sync_apply).        */
/* ------------------------------------------------------------------ */

static void test_sync_reset(void)
{
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
}

static tr_event_t ev_chat(const char *id, const char *name)
{
    tr_event_t e;
    memset(&e, 0, sizeof e);
    e.kind = TR_EV_CHAT;
    snprintf(e.chat_id, sizeof e.chat_id, "%s", id);
    snprintf(e.name, sizeof e.name, "%s", name);
    return e;
}

static tr_event_t ev_msg(const char *id, const char *chat, const char *body,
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

static void test_sync(void)
{
    /* CHAT: upsert creates the row with its full state. */
    test_sync_reset();
    tr_event_t e = ev_chat("c1", "Sam");
    snprintf(e.last, sizeof e.last, "hi");
    snprintf(e.time, sizeof e.time, "08:00");
    e.unread = 2; e.mine = false; e.favorite = true;
    CHECK(!sync_take_dirty(), "sync: clean before any event");
    sync_apply(&e);
    CHECK(sync_take_dirty(), "sync: CHAT marks dirty");

    ui_chat_list_t list;
    CHECK(model_chats_snapshot(&list) == 0 && list.count == 1,
          "sync: one chat after CHAT");
    CHECK(strcmp(list.chats[0].name, "Sam") == 0, "sync: name applied");
    CHECK(list.chats[0].unread == 2, "sync: unread from the event");
    CHECK(list.chats[0].favorite, "sync: curation flag applied");
    CHECK(model_chat_index_by_id("c1") == 0, "sync: id lookup");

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
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
          "sync: message appended");
    CHECK(strcmp(msgs.msgs[0].body, "hello there") == 0, "sync: body kept");
    model_chats_snapshot(&list);
    CHECK(strcmp(list.chats[0].last, "hello there") == 0,
          "sync: row snippet from the message");
    CHECK(strcmp(list.chats[0].time, "09:30") == 0, "sync: row time from ts");
    CHECK(list.chats[0].unread == 1, "sync: fresh incoming bumps unread");

    /* Redelivery: the dedup table drops the same id. */
    sync_apply(&e);
    CHECK(ui_chat_messages_load(0, &msgs) == 0 && msgs.count == 1,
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
    CHECK(m1 != NULL, "sync: m1 found in the slot");

    tr_event_t a;
    memset(&a, 0, sizeof a);
    a.kind = TR_EV_ACK;
    snprintf(a.chat_id, sizeof a.chat_id, "c1");
    snprintf(a.msg_id, sizeof a.msg_id, "m1");
    a.ack = UI_MSG_ACK_SERVER;
    sync_apply(&a);
    ui_chat_messages_load(0, &msgs);
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 && m1->ack == UI_MSG_ACK_SERVER, "sync: ack advances to SERVER");
    a.ack = UI_MSG_ACK_READ;
    sync_apply(&a);
    ui_chat_messages_load(0, &msgs);
    for (int i = 0; i < msgs.count; i++) {
        if (strcmp(msgs.msgs[i].id, "m1") == 0) {
            m1 = &msgs.msgs[i];
        }
    }
    CHECK(m1 && m1->ack == UI_MSG_ACK_READ, "sync: ack advances to READ");
    a.ack = UI_MSG_ACK_SERVER;   /* regression attempt */
    sync_apply(&a);
    ui_chat_messages_load(0, &msgs);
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

/* ------------------------------------------------------------------ */
/* model/messages — the ts scale (issue #35 item 3): unix seconds,      */
/* sortable, local-rendered, no day clamp.                              */
/* ------------------------------------------------------------------ */

static void test_message_ts(void)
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
    model_messages_set(0, m, 3);
    ui_chat_msgs_t out;
    CHECK(ui_chat_messages_load(0, &out) == 0 && out.count == 3,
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
/* hal_gram — the panel's pixel arithmetic (issue #35 item 1 / #37).    */
/* The S3 backend copies a dirty rectangle into a strided shadow and     */
/* hands the DMA one contiguous run; both halves are asserted here with */
/* no panel, which is exactly the bug that shipped: w*h*2 bytes at       */
/* (y*width+x) is the rectangle only when w is the full width.          */
/* ------------------------------------------------------------------ */

static void test_gram(void)
{
    /* A mock panel: 8 x 4 pixels, RGB565, zeroed. */
    enum { W = 8, H = 4 };
    uint8_t gram[W * H * 2];
    memset(gram, 0, sizeof gram);

    /* Source: 2 x 2 native-endian pixels 0x1122 0x3344 / 0x5566 0x7788. */
    const uint8_t src[2 * 2 * 2] = { 0x22, 0x11, 0x44, 0x33,
                                     0x66, 0x55, 0x88, 0x77 };
    CHECK(dp_gram_put(gram, W, H, 3, 1, 2, 2, src) == 0, "gram: put ok");

    /* Byte-swapped into the right pixels, nothing else touched. */
    CHECK(gram[dp_gram_offset(W, 3, 1) + 0] == 0x11 &&
          gram[dp_gram_offset(W, 3, 1) + 1] == 0x22 &&
          gram[dp_gram_offset(W, 4, 1) + 0] == 0x33 &&
          gram[dp_gram_offset(W, 4, 1) + 1] == 0x44,
          "gram: row 0 lands at (x, y) in panel order");
    CHECK(gram[dp_gram_offset(W, 3, 2) + 0] == 0x55 &&
          gram[dp_gram_offset(W, 3, 2) + 1] == 0x66 &&
          gram[dp_gram_offset(W, 4, 2) + 0] == 0x77 &&
          gram[dp_gram_offset(W, 4, 2) + 1] == 0x88,
          "gram: row 1 is one row down, same x");
    CHECK(gram[dp_gram_offset(W, 5, 1)] == 0 &&
          gram[dp_gram_offset(W, 2, 2) + 1] == 0,
          "gram: neighbours outside the rect untouched");

    /* Out of range is refused, not silently clipped. */
    CHECK(dp_gram_put(gram, W, H, 7, 0, 2, 1, src) == -1, "gram: x+w > W refused");
    CHECK(dp_gram_put(gram, W, H, 0, 3, 1, 2, src) == -1, "gram: y+h > H refused");

    /* The contiguity rule: only a full-width rect is one run. */
    CHECK(dp_gram_is_contiguous(W, W), "gram: full width is contiguous");
    CHECK(!dp_gram_is_contiguous(W, W - 1), "gram: one pixel narrow is not");
    CHECK(!dp_gram_is_contiguous(W, 1), "gram: a single column is not");

    /* Narrow-rect DMA payload: compact w x h buffer == the source, swapped.
     * This is what the S3 backend sends after the fix; the old code sent
     * w*h*2 bytes of the STRIDED shadow, which for a 2-px-wide rect dragged
     * the row below into the same transaction. */
    uint8_t run[2 * 2 * 2];
    memset(run, 0xAA, sizeof run);
    CHECK(dp_gram_put(run, 2, 2, 0, 0, 2, 2, src) == 0, "gram: compact copy ok");
    CHECK(run[0] == 0x11 && run[1] == 0x22 && run[2] == 0x33 && run[3] == 0x44 &&
          run[4] == 0x55 && run[5] == 0x66 && run[6] == 0x77 && run[7] == 0x88,
          "gram: compact run is the rect, row after row");

    /* A full-width band sent straight out of the shadow: the bytes at that
     * offset must be the whole band, contiguously. */
    uint8_t band_src[W * 2 * 2];
    for (int i = 0; i < (int)sizeof band_src; i++) {
        band_src[i] = (uint8_t)(i * 7 + 1);   /* distinct, non-zero */
    }
    CHECK(dp_gram_put(gram, W, H, 0, 0, W, 2, band_src) == 0, "gram: band put ok");
    const uint8_t *band = gram + dp_gram_offset(W, 0, 0);
    bool same = true;
    for (int i = 0; i < (int)sizeof band_src; i += 2) {
        if (band[i] != band_src[i + 1] || band[i + 1] != band_src[i]) {
            same = false;
        }
    }
    CHECK(same, "gram: a full-width band is one contiguous run in place");
}

int main(void)
{
    test_ui_text();
    test_ui_geometry();
    test_key_repeat();
    test_model_chats();
    test_message_ts();
    test_gram();
    test_sync();
    test_ui_font_prefs();
    test_model_settings();

    printf("test-host: %d passed, %d failed\n", n_pass, n_fail);
    if (n_fail > 0) {
        return 1;
    }
    printf("PASS\n");
    return 0;
}
