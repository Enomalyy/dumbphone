/* test_relay.c — transport_relay tests. transport_relay.c is #included
 * here (as in the original file) so its statics stay testable in one TU.
 * Split from test_host.c by subsystem (local track); shared declarations
 * live in test_host_internal.h. Pure code-move. */
#include "test_host_internal.h"

/* ------------------------------------------------------------------ */
/* transport_relay — JSON escaping and the outbound command ring        */
/* (Phase 3: the relay is the only transport now. Its bounded escape and */
/* 16-slot outbound ring are the seam contract the retired WAHA test    */
/* used to cover. The file is included so its statics are testable; it  */
/* is not linked into this target otherwise.                            */
/* ------------------------------------------------------------------ */
#include "../model/transport_relay.c"

void test_relay_json_escape(void)
{
    /* Quote, backslash, newline, and a Hebrew codepoint — every escape
     * class at once. The output must be a NUL-terminated escaped text. */
    const char *in = "a\"b\\c\nd\u05d9";
    char out[96];
    memset(out, 0x7E, sizeof out);   /* poison: a missing write shows */
    size_t n = rj_escape_into(in, out, sizeof out);

    const char *want = "a\\\"b\\\\c\\nd\u05d9";
    CHECK(n == strlen(want), "relay-escape: the output length");
    CHECK(strcmp(out, want) == 0, "relay-escape: the escaped text");
    CHECK(out[n] == '\0', "relay-escape: the final NUL");

    /* A buffer too small for the whole string truncates — and still ends
     * in a NUL inside the buffer. */
    char small[8];
    memset(small, 0x7E, sizeof small);
    rj_escape_into("aaaaaaaaaaaaaaaa", small, sizeof small);
    CHECK(strlen(small) < sizeof small && small[strlen(small)] == '\0',
          "relay-escape: truncation stays NUL-terminated");

    /* No room for even a NUL: an empty string, no out-of-bounds write. */
    char tiny[2];
    memset(tiny, 0x7E, sizeof tiny);
    rj_escape_into("ab", tiny, 1);
    CHECK(tiny[0] == '\0', "relay-escape: cap == 1 yields an empty string");
}

/* The 16-slot outbound ring: the first 16 sends queue and each names its
 * id, the 17th is refused loudly (no id handed to the store), and what was
 * queued drains FIFO. (The retired WAHA transport carried the same
 * contract; the relay is its only implementation now.) */
void test_relay_command_ring(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = "ws://127.0.0.1:8787";
    cfg.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.poll_ms = 2000;
    r_start(&cfg);

    /* Drop the connecting-status event and any leftover ring entries. */
    tr_event_t ev;
    while (r_poll(&ev, 4) > 0) { }
    char tmp[TR_RELAY_FRAME_CAP];
    while (tr_relay_take_command(tmp, sizeof tmp) != NULL) { }

    char ids[TR_RELAY_CMD_MAX][TR_MSG_ID_LEN];
    int queued = 0;
    for (int i = 0; i < (int)TR_RELAY_CMD_MAX; i++) {
        ids[i][0] = '\0';
        if (r_send("c@c.us", "x", ids[i], sizeof ids[i]) == 0) {
            queued++;
        }
    }
    CHECK(queued == (int)TR_RELAY_CMD_MAX,
          "relay ring: the ring queues exactly its slot count");
    int all_id = 1;
    for (int i = 0; i < (int)TR_RELAY_CMD_MAX; i++) {
        if (ids[i][0] == '\0') all_id = 0;
    }
    CHECK(all_id, "relay ring: each queued send names its local id");

    ids[0][0] = '\0';
    CHECK(r_send("c@c.us", "x", ids[0], sizeof ids[0]) == -1,
          "relay ring: a full ring is refused loudly");
    CHECK(ids[0][0] == '\0', "relay ring: refusal names no id");

    /* Drain: every queued send comes back in FIFO order (relay-<n> strictly
     * increasing), one frame per slot. */
    int drained = 0, ordered = 1, last_seq = -1;
    while (tr_relay_take_command(tmp, sizeof tmp) != NULL) {
        drained++;
        const char *ci = strstr(tmp, "\"ci\":\"");
        if (ci) {
            const char *v = ci + 6;   /* past the opening quote */
            while (*v && *v != '-') v++;
            if (*v == '-') {
                int seq = atoi(v + 1);
                if (seq <= last_seq) ordered = 0;
                last_seq = seq;
            } else {
                ordered = 0;
            }
        } else {
            ordered = 0;
        }
    }
    CHECK(drained == (int)TR_RELAY_CMD_MAX,
          "relay ring: the ring drains what was queued");
    CHECK(ordered, "relay ring: drained in FIFO order");

    r_stop();
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
}

/* ---------------------------------------------------------------------- */
/* transport_relay — auth/snapshot/delta/malformed/backoff          */
/* (issue #51, protocol docs/relay-protocol.md). The file is included so   */
/* its feed seam and static state are testable; it is not linked into    */
/* this target otherwise.                                                */
/* ---------------------------------------------------------------------- */

static void rj_start_test(void)
{
    /* Isolate the cursor: a leftover relay_cursor.bin from another test
     * must not bleed into this one (r_start loads it). M26(a): same for
     * the send-seq high-water file — a leftover would shift the local ids
     * this test's sends name. */
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = "ws://127.0.0.1:8787";
    cfg.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.poll_ms = 2000;
    r_start(&cfg);
}

/* Render LVGL's current full-frame draw buffer to a PPM (RGB565 -> RGB888),
 * the same conversion the desktop's write_ppm uses. Writes only when
 * DP_NOTIF_SHOT_DIR is set, so `just check` stays clean and fast; the badge
 * evidence runs point it at /tmp/leg-notif. A full-screen invalidate +
 * lv_refr_now first, so in PARTIAL mode the buffer holds a coherent frame
 * rather than a partial-mode band. */
static void notif_render_shot(const char *name)
{
    const char *dir = getenv("DP_NOTIF_SHOT_DIR");
    if (!dir || !dir[0]) {
        return;
    }
    lv_display_t *disp = ui_port_display();
    if (!disp) {
        return;
    }
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(disp);
    lv_draw_buf_t *buf = lv_display_get_buf_active(disp);
    if (!buf || !buf->data || buf->header.w == 0 || buf->header.h == 0) {
        return;
    }
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        return;
    }
    const uint8_t *data = (const uint8_t *) buf->data;
    uint32_t w = buf->header.w, h = buf->header.h, stride = buf->header.stride;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint16_t px;
            memcpy(&px, data + (size_t) y * stride + (size_t) x * 2, 2);
            unsigned char rgb[3] = {
                (unsigned char) (((px >> 11) & 0x1F) * 255 / 31),
                (unsigned char) (((px >> 5) & 0x3F) * 255 / 63),
                (unsigned char) ((px & 0x1F) * 255 / 31),
            };
            fwrite(rgb, 1, 3, f);
        }
    }
    fclose(f);
}

/* NOTIF badge proof over the REAL relay frame path. Why not WAHA-origin: both
 * WAHA instances on this machine (:3000 "default" and :3002 "relay") are
 * logged into the same single account, so every message it sends is fromMe,
 * and model/sync.c badges only `fresh && !mine` — a self-message can reorder but
 * can never badge (proven empirically twice; see decisions.md). A second
 * account is the only WAHA-origin route, so the badge is proven here by
 * injecting the exact frames the live relay pushes — hello -> chat -> fresh
 * incoming msg — through tr_relay_feed(), the same seam the device's
 * websocket feed calls, and driving the REAL widget tree from them. When
 * DP_NOTIF_SHOT_DIR is set the test also renders LVGL's draw buffer to PPM so
 * the evidence is a picture, not just an assertion. `just check` leaves the
 * var unset: the assertions run, no files are written. */
void test_notif_relay_badge_proof(void)
{
    test_shell_ensure_init();
    /* This test drives the relay by hand (rj_start_test + tr_relay_feed +
     * r_poll); the shell's own tr_poll pump must stay a no-op so it cannot
     * inject stray events into the model between assertions. */
    tr_set_ops(NULL);

    ui_shell_request_screen(UI_SCREEN_CHATLIST);
    ui_shell_run_iteration();
    list_page_t *p = ui_messaging_page();
    CHECK(p != NULL, "notif-relay: the chat list is up");

    /* Clean slate: live store, no open chat, empty notify log. */
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    hal_notify_clear_log();

    /* Relay transport up with NO socket, then the frames the live relay
     * pushes: hello -> LIVE, two chats (Alpha first so Bravo lands below),
     * then a fresh INCOMING message to Bravo. */
    rj_start_test();
    tr_event_t ev;
    while (r_poll(&ev, 1) > 0) { }        /* drain the startup status */

    const char *hello =
        "{\"s\":1,\"hello\":{\"v\":1,\"t\":1800000000,\"s\":1}}";
    CHECK(tr_relay_feed(hello, strlen(hello)) == 0,
          "notif-relay: hello accepted");
    CHECK(r_state == RR_ST_LIVE, "notif-relay: hello flips to LIVE");

    const char *chat_alpha =
        "{\"s\":2,\"chat\":{\"c\":\"1@c.us\",\"n\":\"Alpha\",\"g\":0,\"m\":0,"
        "\"l\":\"\",\"d\":\"\",\"u\":0,\"f\":0,\"p\":1,\"o\":0}}";
    const char *chat_bravo =
        "{\"s\":3,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Bravo\",\"g\":0,\"m\":0,"
        "\"l\":\"\",\"d\":\"\",\"u\":0,\"f\":0,\"p\":1,\"o\":0}}";
    CHECK(tr_relay_feed(chat_alpha, strlen(chat_alpha)) == 0,
          "notif-relay: Alpha chat frame accepted");
    CHECK(tr_relay_feed(chat_bravo, strlen(chat_bravo)) == 0,
          "notif-relay: Bravo chat frame accepted");

    const char *msg_bravo =
        "{\"s\":4,\"msg\":{\"c\":\"123@c.us\",\"i\":\"NOTIFPROOF1\","
        "\"f\":\"Bravo\",\"b\":\"you there?\",\"t\":1800000123,\"F\":1,"
        "\"o\":0,\"a\":0}}";
    CHECK(tr_relay_feed(msg_bravo, strlen(msg_bravo)) == 0,
          "notif-relay: fresh incoming msg frame accepted");

    /* Drain every queued event through the real sync path — the same
     * sync_apply the device's tr_poll pump calls each iteration. */
    int drained = 0;
    while (r_poll(&ev, 1) > 0) {
        sync_apply(&ev);
        if (++drained > 32) {
            break;
        }
    }
    CHECK(drained >= 3, "notif-relay: chat + chat + msg events applied");

    ui_messaging_refresh();
    ui_shell_run_iteration();   /* NOTIF-4: the status dot follows the live
                                 * unread total; this iteration flips it on and
                                 * the render below paints it. */

    /* NOTIF-1 + SYNC-2: the arrival badges its row and moves it to the top. */
    CHECK(model_chat_uid_by_id("123@c.us") != DP_CHAT_UID_NONE &&
          chat_dir_uid_at_view(0) == model_chat_uid_by_id("123@c.us"),
          "notif-relay: the badged chat moved to the top");
    CHECK(ui_list_row_badge(p, 0) == 1,
          "notif-relay: the row badge shows the unread count");
    /* NOTIF-5/6: a badging arrival asks for sound + vibration (Bravo unmuted). */
    CHECK(hal_notify_log_count() >= 2,
          "notif-relay: sound + vibrate requested for the arrival");
    /* NOTIF-4: the status-bar dot lights while anything is unseen. */
    CHECK(model_chats_unread_total_live() == 1,
          "notif-relay: the global unseen total is 1");

    /* Evidence frame 1: the list with the badge, the moved row, and the dot. */
    notif_render_shot("notif-relay-badge.ppm");

    /* NOTIF-2: opening the chat clears its badge. */
    ui_list_select(p, 0);
    ui_shell_test_key(HAL_KEY_OK, 0);
    CHECK(ui_shell_screen() == UI_SCREEN_CONV,
          "notif-relay: activating the row opened the conversation");
    ui_messaging_refresh();
    CHECK(ui_list_row_badge(p, 0) == 0,
          "notif-relay: opening the chat cleared the row badge");
    CHECK(model_chats_unread_total_live() == 0,
          "notif-relay: the unseen total dropped to 0");

    /* Back to the list: the badge stays gone (evidence frame 2, only if the
     * list is really the front screen). */
    ui_shell_request_screen(UI_SCREEN_CHATLIST);
    ui_shell_run_iteration();
    ui_messaging_refresh();
    if (ui_shell_screen() == UI_SCREEN_CHATLIST) {
        notif_render_shot("notif-relay-cleared.ppm");
    }

    /* Quiet state for the next test. */
    ui_shell_request_screen(UI_SCREEN_HOME);
    ui_shell_run_iteration();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    hal_notify_clear_log();
}

/* M32 — a relay chat frame never carries a "muted" field, so it must not
 * touch the chat's mute. Before the fix the CHAT event's muted defaulted to
 * false and sync_apply() applied it unconditionally, wiping a local mute on
 * every reconnect/snapshot (NOTIF-6). The fix makes muted tri-state (like
 * the group mask gm): the relay leaves it unset (-1) and sync_apply writes
 * mute only when the event actually carries it. This drives the REAL relay
 * parser — mute a chat, push a mute-less chat frame through tr_relay_feed
 * (the same seam the device's websocket feed calls), and assert the mute
 * survived the reconnect. */
void test_m32_relay_chat_frame_preserves_mute(void)
{
    /* The shell's own relay pump stays a no-op so it cannot inject stray
     * events between the assertions. */
    tr_set_ops(NULL);

    model_chats_live_reset();
    model_messages_reset();
    sync_reset();

    rj_start_test();
    tr_event_t ev;
    while (r_poll(&ev, 1) > 0) { }        /* drain the startup status */

    const char *hello =
        "{\"s\":1,\"hello\":{\"v\":1,\"t\":1800000000,\"s\":1}}";
    CHECK(tr_relay_feed(hello, strlen(hello)) == 0, "m32: hello accepted");
    CHECK(r_state == RR_ST_LIVE, "m32: hello flips to LIVE");

    /* The server announces the chat. A relay chat frame never carries a
     * mute field. */
    const char *chat =
        "{\"s\":2,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Bravo\",\"g\":0,\"m\":0,"
        "\"l\":\"\",\"d\":\"\",\"u\":0,\"f\":0,\"p\":1,\"o\":0}}";
    CHECK(tr_relay_feed(chat, strlen(chat)) == 0, "m32: chat frame accepted");
    while (r_poll(&ev, 1) > 0) { sync_apply(&ev); }

    /* The user mutes the chat locally. */
    chat_uid_t uid = model_chat_uid_by_id("123@c.us");
    CHECK(uid != DP_CHAT_UID_NONE, "m32: the chat is in the directory");
    model_chat_set_muted(uid, true);
    CHECK(model_chat_is_muted(uid), "m32: the local mute applied");

    /* Reconnect: the server re-sends the chat row — still no mute field. */
    const char *chat2 =
        "{\"s\":3,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Bravo\",\"g\":0,\"m\":0,"
        "\"l\":\"hey\",\"d\":\"\",\"u\":0,\"f\":0,\"p\":1,\"o\":0}}";
    CHECK(tr_relay_feed(chat2, strlen(chat2)) == 0,
          "m32: the reconnect chat frame accepted");
    while (r_poll(&ev, 1) > 0) { sync_apply(&ev); }

    /* M32: the mute-less frame must NOT have wiped the local mute. */
    CHECK(model_chat_is_muted(uid),
          "m32: the mute-less chat frame preserved the local mute");

    /* Quiet state for the next test. */
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
}

void test_relay_web_transport(void)
{
    tr_event_t ev;

    /* -- start pushes exactly one connecting status ------------------ */
    rj_start_test();
    CHECK(r_poll(&ev, 1) == 1, "relay: start queues one status event");
    CHECK(ev.kind == TR_EV_STATUS &&
          strstr(ev.status, "connecting") != NULL,
          "relay: start event is the connecting status");

    /* -- hello after connect: state LIVE, no event ------------------- */
    CHECK(tr_relay_feed("{\"s\":1,\"hello\":{\"v\":1,\"t\":1800000000,\"s\":1}}",
                        strlen("{\"s\":1,\"hello\":{\"v\":1,\"t\":1800000000,\"s\":1}}")) == 0,
          "relay: hello is accepted");
    CHECK(r_state == RR_ST_LIVE, "relay: hello flips to LIVE");
    CHECK(r_poll(&ev, 1) == 0, "relay: hello pushes no event");

    /* -- snapshot: chat + msg frames apply and advance the cursor ------ */
    const char *snap_chat = "{\"s\":2,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Mama\",\"g\":0,\"m\":0,\"l\":\"on my way\",\"d\":\"14:05\",\"u\":2,\"f\":0,\"p\":1,\"o\":0}}";
    CHECK(tr_relay_feed(snap_chat, strlen(snap_chat)) == 0,
          "relay: chat frame accepted");
    const char *snap_msg = "{\"s\":3,\"msg\":{\"c\":\"123@c.us\",\"i\":\"3EBF1A2C\",\"f\":\"Mama\",\"b\":\"on my way\",\"t\":1800000000,\"F\":1,\"o\":0,\"a\":2}}";
    CHECK(tr_relay_feed(snap_msg, strlen(snap_msg)) == 0,
          "relay: msg frame accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: chat event queued");
    CHECK(ev.kind == TR_EV_CHAT && strcmp(ev.name, "Mama") == 0 &&
          strcmp(ev.last, "on my way") == 0 && strcmp(ev.time, "14:05") == 0 &&
          ev.unread == 2 && ev.favorite && strcmp(ev.chat_id, "123@c.us") == 0,
          "relay: chat event is the snapshot state");
    CHECK(r_poll(&ev, 1) == 1, "relay: msg event queued");
    CHECK(ev.kind == TR_EV_MESSAGE &&
          strcmp(ev.msg_id, "3EBF1A2C") == 0 &&
          strcmp(ev.body, "on my way") == 0 &&
          ev.ts == 1800000000u && ev.fresh && ev.ack == 2 &&
          ev.name[0] == '\0', "relay: msg event carries the frame");
    CHECK(r_cursor == 3, "relay: cursor advances to the msg frame");

    /* -- delta: ack frame applies and advances the cursor -------------- */
    const char *ack = "{\"s\":4,\"ack\":{\"c\":\"123@c.us\",\"i\":\"3EBF1A2C\",\"a\":3}}";
    CHECK(tr_relay_feed(ack, strlen(ack)) == 0, "relay: ack accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: ack event queued");
    CHECK(ev.kind == TR_EV_ACK && strcmp(ev.msg_id, "3EBF1A2C") == 0 &&
          strcmp(ev.chat_id, "123@c.us") == 0 && ev.ack == 3,
          "relay: ack event is the ack");
    CHECK(r_cursor == 4, "relay: cursor advances past the ack");

    /* -- stale frame: dropped without state change --------------------- */
    const char *stale = "{\"s\":2,\"chat\":{\"c\":\"stale\",\"n\":\"STALE\"}}";
    CHECK(tr_relay_feed(stale, strlen(stale)) == 0,
          "relay: stale frame accepted (dropped silently)");
    CHECK(r_poll(&ev, 1) == 0, "relay: no event from a stale frame");
    CHECK(r_cursor == 4, "relay: stale frame does not move the cursor");

    /* -- malformed frame: dropped without state change ----------------- */
    const char *malformed = "{not even close to json";
    CHECK(tr_relay_feed(malformed, strlen(malformed)) == -1,
          "relay: malformed frame is rejected");
    CHECK(r_poll(&ev, 4) == 0, "relay: no event from a malformed frame");
    CHECK(r_cursor == 4, "relay: malformed frame moves nothing");
    CHECK(r_state == RR_ST_LIVE, "relay: malformed frame keeps LIVE");

    /* oversize frame is rejected too */
    {
        char big[4097];
        memset(big, 'x', sizeof big);
        big[sizeof big - 1] = '\0';
        CHECK(tr_relay_feed(big, sizeof big) == -1, "relay: oversize frame rejected");
        CHECK(r_cursor == 4, "relay: oversize frame moves nothing");
    }

    /* -- send path: local id, 16-slot ring ---------------------------- */
    char out_id[TR_MSG_ID_LEN];
    CHECK(r_send("123@c.us", "hello world", out_id, sizeof out_id) == 0,
          "relay: send queues");
    CHECK(out_id[0] != '\0', "relay: send writes a local id");
    char cmd[TR_RELAY_FRAME_CAP];
    const char *json = tr_relay_take_command(cmd, sizeof cmd);
    CHECK(json != NULL && strstr(json, "\"send\"") != NULL &&
          strstr(json, "123@c.us") != NULL &&
          strstr(json, "hello world") != NULL &&
          strstr(json, "\"ci\":\"relay-") != NULL,
          "relay: take_command yields the send frame (with ci)");
    CHECK(tr_relay_take_command(cmd, sizeof cmd) == NULL,
          "relay: ring drains after the pull");
    CHECK(r_send("123@c.us", "again", out_id, sizeof out_id) == 0,
          "relay: ring accepts another send");
    CHECK(r_mark_read("123@c.us") == 0,
          "relay: mark_read queues alongside sends");
    char read_out[TR_RELAY_FRAME_CAP];
    const char *next = tr_relay_take_command(read_out, sizeof read_out);
    CHECK(next != NULL && strstr(next, "\"send\"") != NULL &&
          strstr(read_out, "again") != NULL,
          "relay: the queued send is still there");
    const char *read2 = tr_relay_take_command(read_out, sizeof read_out);
    CHECK(read2 != NULL && strstr(read2, "\"read\"") != NULL &&
          strstr(read_out, "123@c.us") != NULL,
          "relay: the queued read follows the send");
    CHECK(tr_relay_take_command(read_out, sizeof read_out) == NULL,
          "relay: the ring clears after the pulls");

    /* -- auth frame: token + cursor, bounded -------------------------- */
    char aframe[160];
    const char *af = tr_relay_auth_frame(aframe, sizeof aframe);
    CHECK(af != NULL && strstr(aframe, "\"auth\"") != NULL &&
          strstr(aframe, "0123456789abcdef") != NULL &&
          strstr(aframe, "\"l\":4") != NULL,
          "relay: auth frame carries token and cursor");

    /* -- backoff: 1 s -> double -> 30 s cap --------------------------- */
    rj_start_test();
    r_poll(&ev, 1);   /* drain the connecting event */
    CHECK(tr_relay_feed("{\"s\":1,\"hello\":{\"v\":1}}",
                        strlen("{\"s\":1,\"hello\":{\"v\":1}}")) == 0,
          "relay: hello flips to LIVE again");
    tr_relay_note_drop(1000);
    CHECK(r_state == RR_ST_RECONNECTING, "relay: drop -> RECONNECTING");
    CHECK(r_deadline == 2000, "relay: first drop waits 1 s");
    tr_relay_pump(1999);
    CHECK(r_state == RR_ST_RECONNECTING,
          "relay: pump before the deadline does not retry");
    tr_relay_pump(2000);
    CHECK(r_state == RR_ST_CONNECTING,
          "relay: pump at the deadline retries");
    CHECK(strstr(r_status_fn(), "connecting") != NULL,
          "relay: retry status is connecting");
    CHECK(r_backoff_ms == 2000, "relay: backoff doubled");
    /* status event for the connecting retry */
    CHECK(r_poll(&ev, 1) == 1 && ev.kind == TR_EV_STATUS,
          "relay: connecting status is emitted on retry");

    /* repeated drops must not exceed the 30 s cap */
    tr_relay_note_drop(2000);
    uint32_t applied_deadline = r_deadline;
    for (int i = 0; i < 20; i++) {
        tr_relay_note_drop(applied_deadline);
        uint32_t wait = r_deadline - applied_deadline;
        CHECK(wait <= 30000, "relay: backoff never exceeds the 30 s cap");
        applied_deadline = r_deadline;
        /* drain any status event the drop emitted */
        while (r_poll(&ev, 1) > 0) { }
    }
    CHECK(r_backoff_ms == 30000, "relay: backoff pins at the cap");
}

/* --------------------------------------------------------------------- */
/* transport_relay — the Stage 4b seam: gm parsing, group_set command,   */
/* hello group seeding. Synthetic JIDs only.                             */
/* --------------------------------------------------------------------- */
void test_relay_group_frames(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    rj_start_test();

    /* Drain the connecting status. */
    char tmp[TR_RELAY_FRAME_CAP];
    tr_event_t ev;
    while (tr_relay_take_command(tmp, sizeof tmp) != NULL) { }
    while (r_poll(&ev, 4) > 0) { }

    /* The hello frame carries the server's group names -> seeded. */
    const char *hello = "{\"s\":1,\"hello\":{\"v\":1,\"t\":1800000000,\"groups\":[\"Family\",\"Work\"]}}";
    CHECK(tr_relay_feed(hello, strlen(hello)) == 0,
          "relay: hello with groups accepted");
    CHECK(model_groups_count() == 2, "relay: hello seeds the names table");
    CHECK(strcmp(model_group_name(0), "Family") == 0 &&
          strcmp(model_group_name(1), "Work") == 0,
          "relay: seeded names land at their indices");

    /* A chat frame with gm -> TR_EV_CHAT.gm = 3. */
    const char *with_gm = "{\"s\":2,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Sam\",\"g\":0,\"gm\":3}}";
    CHECK(tr_relay_feed(with_gm, strlen(with_gm)) == 0,
          "relay: chat with gm accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: chat event queued");
    CHECK(ev.kind == TR_EV_CHAT && ev.gm == 3,
          "relay: chat frame with gm carries gm=3");

    /* A chat frame WITHOUT gm -> .gm is -1 (unset). */
    const char *no_gm = "{\"s\":3,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Sam\",\"g\":0}}";
    CHECK(tr_relay_feed(no_gm, strlen(no_gm)) == 0,
          "relay: chat without gm accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: chat event queued");
    CHECK(ev.kind == TR_EV_CHAT && ev.gm == -1,
          "relay: chat frame without gm reads -1 (unset)");

    /* A group-confirmation frame -> a mask-only TR_EV_CHAT event. */
    const char *confirm = "{\"s\":4,\"group\":{\"c\":\"123@c.us\",\"gm\":3}}";
    CHECK(tr_relay_feed(confirm, strlen(confirm)) == 0,
          "relay: group confirmation accepted");
    CHECK(r_poll(&ev, 1) == 1, "relay: group confirmation emits an event");
    CHECK(ev.kind == TR_EV_CHAT && ev.gm == 3 &&
          strcmp(ev.chat_id, "123@c.us") == 0 &&
          ev.name[0] == '\0' && ev.last[0] == '\0' && ev.unread == 0 &&
          !ev.mine && !ev.family && !ev.favorite && !ev.group && !ev.sms,
          "relay: group confirmation is a mask-only CHAT event");

    /* tr_group_set enqueues a group_set frame with the chat and mask. */
    CHECK(r_group_set("123@c.us", 3) == 0, "relay: group_set queues");
    const char *cmd = tr_relay_take_command(tmp, sizeof tmp);
    CHECK(cmd != NULL && strstr(cmd, "\"group_set\"") != NULL &&
          strstr(cmd, "123@c.us") != NULL && strstr(cmd, "\"gm\":3") != NULL,
          "relay: take_command yields the group_set frame");
    CHECK(tr_relay_take_command(tmp, sizeof tmp) == NULL,
          "relay: the ring drains after the pull");

    /* Bad args refuse honestly. */
    CHECK(r_group_set("", 3) < 0, "relay: empty chat refused");
    CHECK(r_group_set(NULL, 3) < 0, "relay: NULL chat refused");

    /* The mask is capped at 6 bits. */
    CHECK(r_group_set("123@c.us", 0xFF) == 0, "relay: set 0xFF queues");
    const char *cmd2 = tr_relay_take_command(tmp, sizeof tmp);
    CHECK(cmd2 != NULL && strstr(cmd2, "\"gm\":63") != NULL,
          "relay: the mask is capped to 6 bits");

    /* The group-confirmation event, pushed through sync on a chat already
     * present, applies the mask (the full path check is in test_sync). */
    static int drain_calls = 0;
    (void)drain_calls;
    while (r_poll(&ev, 4) > 0) { }

    r_stop();
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    model_groups_reset();
    sync_reset();
    model_chats_live_reset();
    model_messages_reset();
}

/* --------------------------------------------------------------------- */
/* transport_relay — command ring, sent-ci rekey, reset handling, cursor */
/* persistence (issue #51, Phase 3). Synthetic JIDs only.                */
/* --------------------------------------------------------------------- */
void test_relay_client_frames(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    rj_start_test();

    /* Drain any leftover ring entries so the test starts empty. */
    char tmp[TR_RELAY_FRAME_CAP];
    while (tr_relay_take_command(tmp, sizeof tmp) != NULL) { }

    /* Drop the connecting-status event that rj_start_test() queued. */
    tr_event_t ev;
    while (r_poll(&ev, 4) > 0) { }

    /* (a) Four rapid sends: distinct local ids, four send frames,
     * distinct "ci" values. One of them goes to a group jid. */
    char id0[TR_MSG_ID_LEN], id1[TR_MSG_ID_LEN], id2[TR_MSG_ID_LEN], id3[TR_MSG_ID_LEN];
    CHECK(r_send("123@c.us", "hello one", id0, sizeof id0) == 0,
          "relay: send 1 queues");
    CHECK(r_send("444@c.us", "hello two", id1, sizeof id1) == 0,
          "relay: send 2 queues");
    CHECK(r_send("1@c.us", "hello three", id2, sizeof id2) == 0,
          "relay: send 3 queues");
    CHECK(r_send("9@g.us", "hello four", id3, sizeof id3) == 0,
          "relay: send 4 queues");
    CHECK(id0[0] != 0 && id1[0] != 0 && id2[0] != 0 && id3[0] != 0,
          "relay: four sends write local ids");
    CHECK(strcmp(id0, id1) != 0 && strcmp(id0, id2) != 0 && strcmp(id0, id3) != 0 &&
          strcmp(id1, id2) != 0 && strcmp(id1, id3) != 0 && strcmp(id2, id3) != 0,
          "relay: four sends get distinct local ids");

    char ci_seen[4][TR_MSG_ID_LEN];
    char frame_out[TR_RELAY_FRAME_CAP];
    for (int i = 0; i < 4; i++) {
        const char *f = tr_relay_take_command(frame_out, sizeof frame_out);
        CHECK(f != NULL && strstr(f, "\"send\"") != NULL,
              "relay: four sends emit four frames");
        CHECK(strstr(f, "\"ci\":\"relay-") != NULL,
              "relay: each send frame carries a ci");
        const char *ci_tag = strstr(f, "\"ci\":\"");
        const char *ci_end = ci_tag ? strstr(ci_tag + 6, "\"") : NULL;
        if (ci_tag && ci_end) {
            size_t n = (size_t)(ci_end - (ci_tag + 6));
            if (n >= sizeof ci_seen[0]) n = sizeof ci_seen[0] - 1;
            memcpy(ci_seen[i], ci_tag + 6, n);
            ci_seen[i][n] = '\0';
        } else {
            ci_seen[i][0] = '\0';
        }
    }
    CHECK(ci_seen[0][0] && ci_seen[1][0] && ci_seen[2][0] && ci_seen[3][0],
          "relay: ci values extracted from all four frames");
    CHECK(strcmp(ci_seen[0], ci_seen[1]) != 0 && strcmp(ci_seen[0], ci_seen[2]) != 0 &&
          strcmp(ci_seen[0], ci_seen[3]) != 0 && strcmp(ci_seen[1], ci_seen[2]) != 0 &&
          strcmp(ci_seen[1], ci_seen[3]) != 0 && strcmp(ci_seen[2], ci_seen[3]) != 0,
          "relay: four send frames carry distinct ci values");
    CHECK(strcmp(ci_seen[0], id0) == 0,
          "relay: the first frame's ci matches the first local id");

    /* (b) A sent frame yields TR_EV_SENT_ID (msg_id = local, server_id = i) */
    CHECK(tr_relay_feed("{\"s\":1,\"hello\":{\"v\":1}}",
                        strlen("{\"s\":1,\"hello\":{\"v\":1}}")) == 0,
          "relay: hello flips to LIVE");
    const char *sent = "{\"s\":2,\"sent\":{\"c\":\"123@c.us\",\"i\":\"3EBF1A2C\",\"ci\":\"relay-1\"}}";
    CHECK(tr_relay_feed(sent, strlen(sent)) == 0,
          "relay: sent frame accepted");
    CHECK(r_poll(&ev, 1) == 1 && ev.kind == TR_EV_SENT_ID,
          "relay: sent frame emits TR_EV_SENT_ID");
    CHECK(strcmp(ev.chat_id, "123@c.us") == 0 &&
          strcmp(ev.msg_id, "relay-1") == 0 &&
          strcmp(ev.server_id, "3EBF1A2C") == 0,
          "relay: SENT_ID carries chat/local-id/server-id");

    /* (c) A reset frame yields TR_EV_RESET */
    const char *reset_f = "{\"s\":3,\"reset\":{\"r\":\"gap\"}}";
    CHECK(tr_relay_feed(reset_f, strlen(reset_f)) == 0,
          "relay: reset frame accepted");
    CHECK(r_poll(&ev, 1) == 1 && ev.kind == TR_EV_RESET,
          "relay: reset frame emits TR_EV_RESET");
    CHECK(strcmp(ev.status, "gap") == 0,
          "relay: reset carries the reason");

    /* (d) Cursor persistence: s=7 flows, the pump forces the file write,
     * a fresh start re-reads a stored cursor of 7. */
    while (r_poll(&ev, 4) > 0) { }   /* drain any status noise */
    const char *chat7 = "{\"s\":7,\"chat\":{\"c\":\"123@c.us\",\"n\":\"n\"}}";
    CHECK(tr_relay_feed(chat7, strlen(chat7)) == 0,
          "relay: chat frame accepted");
    CHECK(r_cursor == 7, "relay: cursor advanced to 7");
    tr_relay_pump(100000000u);      /* M26(c): marks the cursor dirty — no I/O */
    tr_relay_worker_step(100000000u); /* the worker pass pays the write */

    uint8_t stored[8];
    size_t stored_len = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, "relay_cursor.bin",
                                stored, sizeof stored, &stored_len) == 0 &&
          stored_len == sizeof stored,
          "relay: cursor file written (8 bytes)");
    uint64_t decoded = 0;
    for (int i = 0; i < 8; i++) {
        decoded |= (uint64_t)stored[i] << (8 * i);
    }
    CHECK(decoded == 7, "relay: cursor file holds 7 (little-endian)");

    /* Fresh start WITHOUT the rj_start_test cleanup: re-reads the file. */
    tr_config_t cfg2;
    memset(&cfg2, 0, sizeof cfg2);
    cfg2.url = "ws://127.0.0.1:8787";
    cfg2.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg2.poll_ms = 2000;
    r_start(&cfg2);
    CHECK(r_cursor == 7, "relay: fresh start resumes from the persisted cursor");
    char aframe[160];
    const char *af = tr_relay_auth_frame(aframe, sizeof aframe);
    CHECK(af != NULL && strstr(aframe, "\"l\":7") != NULL,
          "relay: auth frame carries the persisted cursor");

    /* Cleanup: leave no state or file behind. */
    r_stop();
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
}

/* === Phase 3 gate: the relay client loopback (issue #51, docs/roadmap-v1.md) ===
 *
 * Deterministic in-process: no socket, no WAHA server, no relay_server. The
 * frames are fed in through the transport's own feed seam (tr_relay_feed), and
 * the events flow tr_poll() -> sync_apply() into the store — exactly the
 * wire -> store path the UI thread uses. No pokes at the store or the ring
 * beyond the public seams (tr_relay_take_command is the documented pull).
 *
 * Coverage:
 *   1. auth handshake with a persisted r_cursor (fresh l:0, then l:7 after
 *      a restart)
 *   2. 4 rapid outbound commands (send, read, send, send) into the 16-slot
 *      ring; the sent-ci rekey; the ack ladder PENDING -> SERVER -> DEVICE -> READ
 *   3. two inbound messages with an identical timestamp + a message in a
 *      brand-new chat, all three arriving
 *   4. reset + a 2-chat snapshot: no duplicates, honest verdict (see below)
 *
 * Synthetic JIDs only: 123@c.us (main), 444@c.us (brand-new).
 */
void test_relay_client_loopback(void)
{
    /* Isolation: no leftover cursor file or store state from sibling tests.
     * M26(a): also the send-seq high-water — a leftover would shift the
     * relay-1/2/3 ids this gate asserts. */
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();

    /* The pure core — no sockets, no host: the same object the WASM page
     * feeds. The dispatcher is armed so the UI's own tr_* calls reach it. */
    tr_set_ops(&tr_relay_ops);

    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = "ws://127.0.0.1:8787";
    cfg.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.poll_ms = 2000;
    tr_start(&cfg);

    tr_event_t ev;
    while (tr_poll(&ev, 4) > 0) { }   /* drain the connecting status */

    /* -- Gate 1a: fresh start — the auth frame carries cursor 0 --------- */
    char aframe[160];
    const char *af = tr_relay_auth_frame(aframe, sizeof aframe);
    CHECK(af != NULL && strstr(aframe, "\"l\":0") != NULL,
          "loopback: fresh start — auth frame carries l:0");

    /* -- Gate 1b: advance the cursor through the real wire -> sync path,
     * flush it, restart, and re-check — the auth frame must carry 7. ---- */
    const char *hello1 = "{\"s\":1,\"hello\":{\"v\":1}}";
    CHECK(tr_relay_feed(hello1, strlen(hello1)) == 0,
          "loopback: hello flips the transport live");
    /* The chat frame creates the row this whole test then exercises. */
    const char *chat7 = "{\"s\":7,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Sam\"}}";
    CHECK(tr_relay_feed(chat7, strlen(chat7)) == 0,
          "loopback: chat frame accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_CHAT,
          "loopback: chat frame emits TR_EV_CHAT");
    sync_apply(&ev);
    CHECK(model_chat_uid_by_id("123@c.us") >= 0,
          "loopback: the chat row was created by the wire frame");
    while (tr_poll(&ev, 4) > 0) { }
    CHECK(r_cursor == 7, "loopback: cursor advanced to 7");
    tr_relay_pump(100000000u);      /* M26(c): marks the cursor dirty — no I/O */
    tr_relay_worker_step(100000000u); /* the worker pass pays the write */

    tr_stop();
    tr_start(&cfg);
    while (tr_poll(&ev, 4) > 0) { }   /* drain the fresh connecting status */
    af = tr_relay_auth_frame(aframe, sizeof aframe);
    CHECK(af != NULL && strstr(aframe, "\"l\":7") != NULL,
          "loopback: auth frame carries the persisted cursor (7)");

    /* Re-arm the live connection; frames from here carry s > 7. */
    const char *hello2 = "{\"s\":8,\"hello\":{\"v\":1}}";
    CHECK(tr_relay_feed(hello2, strlen(hello2)) == 0,
          "loopback: hello after the restart accepted");

    /* -- Gate 2: 4 rapid outbound commands + sent-ci rekey + ack ladder - */
    static ui_chat_msgs_t store;   /* ~7 KB: never on the stack */
    chat_uid_t idx = model_chat_uid_by_id("123@c.us");
    CHECK(idx >= 0, "loopback: chat exists before the sends");

    /* send, read, send, send — the gate's exact command order. */
    char id0[TR_MSG_ID_LEN], id1[TR_MSG_ID_LEN], id2[TR_MSG_ID_LEN];
    CHECK(compose_send(idx, "hello one", id0, sizeof id0) == 0,
          "loopback: send 1 queues");
    CHECK(tr_mark_read("123@c.us") == 0,
          "loopback: read queues");
    CHECK(compose_send(idx, "hello two", id1, sizeof id1) == 0,
          "loopback: send 2 queues");
    CHECK(compose_send(idx, "hello three", id2, sizeof id2) == 0,
          "loopback: send 3 queues");

    /* The gate feeds sent with ci="relay-1": the tracked send is the FIRST
     * of the four commands — its local id must be relay-1. */
    CHECK(strcmp(id0, "relay-1") == 0,
          "loopback: the tracked send got relay-1");
    CHECK(strcmp(id1, "relay-2") == 0 && strcmp(id2, "relay-3") == 0,
          "loopback: the other sends got relay-2/relay-3");

    /* The 16-slot ring holds all four commands, FIFO order. */
    char cmd[TR_RELAY_FRAME_CAP];
    char ci_seen[4][TR_MSG_ID_LEN + 8];
    for (int i = 0; i < 4; i++) {
        const char *f = tr_relay_take_command(cmd, sizeof cmd);
        CHECK(f != NULL, "loopback: a command is in the ring");
        if (i == 1) {
            CHECK(strstr(f, "\"read\"") != NULL && strstr(f, "123@c.us") != NULL,
                  "loopback: command 2 is the read");
            ci_seen[i][0] = '\0';
        } else {
            CHECK(strstr(f, "\"send\"") != NULL, "loopback: a command is a send");
            const char *ci_tag = strstr(f, "\"ci\":\"");
            const char *ci_end = ci_tag ? strstr(ci_tag + 6, "\"") : NULL;
            size_t n = (ci_tag && ci_end) ? (size_t)(ci_end - (ci_tag + 6)) : 0;
            if (ci_tag && ci_end && n < sizeof ci_seen[0]) {
                memcpy(ci_seen[i], ci_tag + 6, n);
                ci_seen[i][n] = '\0';
            } else {
                ci_seen[i][0] = '\0';
            }
        }
    }
    CHECK(strcmp(ci_seen[0], id0) == 0 && strcmp(ci_seen[2], id1) == 0 &&
          strcmp(ci_seen[3], id2) == 0,
          "loopback: each send frame carries its own ci");

    /* The server echoes the client id back: the local id is rekeyed. */
    const char *sent = "{\"s\":10,\"sent\":{\"c\":\"123@c.us\",\"i\":\"3EBF1A2C\",\"ci\":\"relay-1\"}}";
    CHECK(tr_relay_feed(sent, strlen(sent)) == 0,
          "loopback: sent frame accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_SENT_ID,
          "loopback: sent frame emits TR_EV_SENT_ID");
    sync_apply(&ev);

    CHECK(ui_chat_messages_load(idx, &store) == 0 && store.count == 3,
          "loopback: exactly 3 bubbles after the sends");
    int n_server = 0, n_local_dupes = 0;
    for (int i = 0; i < store.count; i++) {
        if (strcmp(store.msgs[i].id, "3EBF1A2C") == 0) { n_server++; }
        if (strcmp(store.msgs[i].id, "relay-1") == 0) { n_local_dupes++; }
    }
    CHECK(n_server == 1, "loopback: exactly 1 bubble with id 3EBF1A2C");
    CHECK(n_local_dupes == 0, "loopback: 0 duplicate relay-1 bubbles");
    int k = -1;
    for (int i = 0; i < store.count; i++) {
        if (strcmp(store.msgs[i].id, "3EBF1A2C") == 0) { k = i; break; }
    }
    CHECK(k >= 0 && store.msgs[k].mine &&
          store.msgs[k].ack == UI_MSG_ACK_PENDING &&
          strcmp(store.msgs[k].body, "hello one") == 0,
          "loopback: the rekeyed bubble is ours, PENDING, body intact");

    /* -- the ack ladder: PENDING -> SERVER -> DEVICE -> READ ------------ */
    static const char *ladder_a[3] = { "1", "2", "3" };
    uint8_t ladder_expect[3] = { UI_MSG_ACK_SERVER, UI_MSG_ACK_DEVICE, UI_MSG_ACK_READ };
    for (int i = 0; i < 3; i++) {
        char ack_f[128];
        snprintf(ack_f, sizeof ack_f,
                 "{\"s\":%d,\"ack\":{\"c\":\"123@c.us\",\"i\":\"3EBF1A2C\",\"a\":%s}}",
                 11 + i, ladder_a[i]);
        CHECK(tr_relay_feed(ack_f, strlen(ack_f)) == 0, "loopback: ack frame accepted");
        CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_ACK,
              "loopback: ack frame emits TR_EV_ACK");
        sync_apply(&ev);
        CHECK(ui_chat_messages_load(idx, &store) == 0, "loopback: store still readable");
        k = -1;
        for (int j = 0; j < store.count; j++) {
            if (strcmp(store.msgs[j].id, "3EBF1A2C") == 0) { k = j; break; }
        }
        CHECK(k >= 0 && store.msgs[k].ack == ladder_expect[i],
              "loopback: ack advanced the rekeyed bubble");
    }

    /* -- Gate 3: two same-second messages + a brand-new chat ----------- */
    const char *m1 = "{\"s\":14,\"msg\":{\"c\":\"123@c.us\",\"i\":\"m1\",\"b\":\"first message\",\"t\":1732960000}}";
    const char *m2 = "{\"s\":15,\"msg\":{\"c\":\"123@c.us\",\"i\":\"m2\",\"b\":\"second message\",\"t\":1732960000}}";
    const char *n3 = "{\"s\":16,\"msg\":{\"c\":\"444@c.us\",\"i\":\"n3\",\"b\":\"brand new chat\",\"t\":1732960000}}";
    CHECK(tr_relay_feed(m1, strlen(m1)) == 0, "loopback: m1 accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_MESSAGE, "loopback: m1 emits TR_EV_MESSAGE");
    sync_apply(&ev);
    CHECK(tr_relay_feed(m2, strlen(m2)) == 0, "loopback: m2 accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_MESSAGE, "loopback: m2 emits TR_EV_MESSAGE");
    sync_apply(&ev);
    CHECK(tr_relay_feed(n3, strlen(n3)) == 0, "loopback: n3 accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_MESSAGE, "loopback: n3 emits TR_EV_MESSAGE");
    sync_apply(&ev);

    CHECK(model_chat_uid_by_id("444@c.us") >= 0,
          "loopback: brand-new chat row created");
    chat_uid_t idx3 = model_chat_uid_by_id("444@c.us");
    CHECK(ui_chat_messages_load(idx3, &store) == 0 && store.count == 1 &&
          strcmp(store.msgs[0].id, "n3") == 0 && store.msgs[0].ts == 1732960000,
          "loopback: n3 landed in the brand-new chat");

    /* Fresh indexes: message arrival re-sorts the live list. */
    idx = model_chat_uid_by_id("123@c.us");
    CHECK(idx >= 0, "loopback: main chat resolved after n3");
    CHECK(ui_chat_messages_load(idx, &store) == 0 && store.count == 5,
          "loopback: chat 123@c.us holds 3 bubbles + m1 + m2");
    int cnt_m1 = 0, cnt_m2 = 0;
    bool m1_ts = false, m2_ts = false;
    for (int i = 0; i < store.count; i++) {
        if (strcmp(store.msgs[i].id, "m1") == 0) {
            cnt_m1++; m1_ts = (store.msgs[i].ts == 1732960000);
        }
        if (strcmp(store.msgs[i].id, "m2") == 0) {
            cnt_m2++; m2_ts = (store.msgs[i].ts == 1732960000);
        }
    }
    CHECK(cnt_m1 == 1 && cnt_m2 == 1,
          "loopback: m1 and m2 each arrive exactly once");
    CHECK(m1_ts && m2_ts,
          "loopback: m1 and m2 carry the identical timestamp");

    /* -- Gate 4: reset + a 2-chat snapshot ----------------------------- */
    const char *reset = "{\"s\":17,\"reset\":{\"r\":\"gap\"}}";
    CHECK(tr_relay_feed(reset, strlen(reset)) == 0, "loopback: reset frame accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_RESET &&
          strcmp(ev.status, "gap") == 0,
          "loopback: reset frame emits TR_EV_RESET");
    sync_apply(&ev);
    CHECK(r_cursor == 17, "loopback: cursor advanced past the reset");

    /* The authoritative resnapshot: 2 chats — 123@c.us (m1, m2) and
     * 444@c.us (n3). */
    const char *snap_chat_main = "{\"s\":18,\"chat\":{\"c\":\"123@c.us\",\"n\":\"Sam\"}}";
    const char *snap_chat_other = "{\"s\":21,\"chat\":{\"c\":\"444@c.us\",\"n\":\"Alex\"}}";
    const char *snap_m1 = "{\"s\":19,\"msg\":{\"c\":\"123@c.us\",\"i\":\"m1\",\"b\":\"first message\",\"t\":1732960000}}";
    const char *snap_m2 = "{\"s\":20,\"msg\":{\"c\":\"123@c.us\",\"i\":\"m2\",\"b\":\"second message\",\"t\":1732960000}}";
    const char *snap_n3 = "{\"s\":22,\"msg\":{\"c\":\"444@c.us\",\"i\":\"n3\",\"b\":\"brand new chat\",\"t\":1732960000}}";
    CHECK(tr_relay_feed(snap_chat_main, strlen(snap_chat_main)) == 0, "loopback: snapshot chat 1 accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_CHAT, "loopback: snapshot chat 1 emits TR_EV_CHAT");
    sync_apply(&ev);
    CHECK(tr_relay_feed(snap_m1, strlen(snap_m1)) == 0, "loopback: snapshot m1 accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_MESSAGE, "loopback: snapshot m1 emits TR_EV_MESSAGE");
    sync_apply(&ev);
    CHECK(tr_relay_feed(snap_m2, strlen(snap_m2)) == 0, "loopback: snapshot m2 accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_MESSAGE, "loopback: snapshot m2 emits TR_EV_MESSAGE");
    sync_apply(&ev);
    CHECK(tr_relay_feed(snap_chat_other, strlen(snap_chat_other)) == 0, "loopback: snapshot chat 2 accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_CHAT, "loopback: snapshot chat 2 emits TR_EV_CHAT");
    sync_apply(&ev);
    CHECK(tr_relay_feed(snap_n3, strlen(snap_n3)) == 0, "loopback: snapshot n3 accepted");
    CHECK(tr_poll(&ev, 1) == 1 && ev.kind == TR_EV_MESSAGE, "loopback: snapshot n3 emits TR_EV_MESSAGE");
    sync_apply(&ev);

    /* No duplicates and nothing was torn down: the snapshot replays the
     * exact ids the device already holds. */
    idx = model_chat_uid_by_id("123@c.us");
    idx3 = model_chat_uid_by_id("444@c.us");
    CHECK(idx >= 0 && idx3 >= 0,
          "loopback: both chats resolved after the snapshot");
    CHECK(ui_chat_messages_load(idx, &store) == 0 && store.count == 5,
          "loopback: reset + snapshot — chat 123@c.us still holds 5 messages (no duplicates)");
    int cnt_m1_r = 0, cnt_m2_r = 0, n_bubbles = 0;
    for (int i = 0; i < store.count; i++) {
        if (strcmp(store.msgs[i].id, "m1") == 0) { cnt_m1_r++; }
        if (strcmp(store.msgs[i].id, "m2") == 0) { cnt_m2_r++; }
        if (store.msgs[i].mine) { n_bubbles++; }
    }
    CHECK(cnt_m1_r == 1 && cnt_m2_r == 1,
          "loopback: snapshot replays m1 and m2 exactly once each");
    CHECK(n_bubbles == 3,
          "loopback: the 3 sent bubbles survive the reset");
    CHECK(ui_chat_messages_load(idx3, &store) == 0 && store.count == 1 &&
          strcmp(store.msgs[0].id, "n3") == 0,
          "loopback: snapshot replays n3 exactly once");

    /* Cleanup: leave no state or file behind. */
    tr_stop();
    tr_set_ops(NULL);
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
}

/* === Phase 3 gate: the host path's auth lifecycle (no sockets) ============
 *
 * The host and S3 transport paths send the relay auth frame when the socket
 * transitions to OPEN: exactly once per OPEN edge, from the cursor read out of
 * relay_cursor.bin at send time. The loopback test drives the feed/pump with
 * no socket, so the connected-state machine is driven here through the
 * TEST_HOOKS seam in hal_ws_posix.c (a forced state machine + TX capture —
 * never defined in production builds). Synthetic JIDs only.
 */
void test_relay_host_auth_lifecycle(void)
{
    tr_event_t ev;
    memset(&ev, 0, sizeof ev);

    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");

    /* Force the seam on (state closed) BEFORE tr_start: the stubbed
     * hal_ws_connect() must not touch a real socket. */
    hal_ws_test_force_state(HAL_WS_CLOSED);
    tr_set_ops(&tr_relay_host_ops);

    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = "ws://127.0.0.1:8787";
    cfg.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.poll_ms = 2000;
    tr_start(&cfg);

    /* -- Gate 1: the OPEN edge sends exactly one auth frame -------------- */
    hal_ws_test_force_state(HAL_WS_OPEN);
    (void)r_host_poll(&ev, 4);
    CHECK(hal_ws_test_tx_count() == 1,
          "auth lifecycle: the OPEN edge sends exactly one auth frame");
    CHECK(strstr(hal_ws_test_tx(), "\"auth\":{\"v\":1") != NULL &&
          strstr(hal_ws_test_tx(), "\"k\":\"0123456789abcdef") != NULL &&
          strstr(hal_ws_test_tx(), "\"l\":0") != NULL,
          "auth lifecycle: the frame carries version, token and l:0");

    /* -- Gate 2: a poll on the same OPEN socket re-sends nothing ---------- */
    (void)r_host_poll(&ev, 4);
    CHECK(hal_ws_test_tx_count() == 1,
          "auth lifecycle: no second frame while OPEN");

    /* -- Gate 3: close -> open re-authenticates --------------------------- */
    hal_ws_test_force_state(HAL_WS_CLOSED);
    (void)r_host_poll(&ev, 4);
    CHECK(hal_ws_test_tx_count() == 1,
          "auth lifecycle: no frame while closed");
    hal_ws_test_force_state(HAL_WS_OPEN);
    (void)r_host_poll(&ev, 4);
    CHECK(hal_ws_test_tx_count() == 2,
          "auth lifecycle: a close -> open transition sends a second frame");

    /* -- Gate 4: the cursor is read from relay_cursor.bin at send time ----- */
    uint8_t buf[8];
    memset(buf, 0, sizeof buf);
    buf[0] = 7;
    CHECK(hal_storage_write_file(HAL_STORAGE_USER, "relay_cursor.bin",
                                 buf, sizeof buf) == 0,
          "auth lifecycle: cursor file written");
    hal_ws_test_force_state(HAL_WS_CLOSED);
    (void)r_host_poll(&ev, 4);
    hal_ws_test_force_state(HAL_WS_OPEN);
    (void)r_host_poll(&ev, 4);
    CHECK(hal_ws_test_tx_count() == 3,
          "auth lifecycle: a third frame on the reconnect");
    CHECK(strstr(hal_ws_test_tx(), "\"l\":7") != NULL,
          "auth lifecycle: the cursor l:7 comes from the file, not the stale in-memory value");

    /* Cleanup: tear down and leave no state, file or seam behind. */
    hal_ws_test_reset();
    tr_stop();
    tr_set_ops(NULL);
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
}

/* M26(a): the send-seq high-water survives a transport restart — a fresh
 * incarnation never reissues the local id of a row the store still holds
 * as PENDING/FAILED. RED against the pre-fix tree: r_start reset
 * r_send_seq to 0, so the second incarnation's send collided with the
 * first's PENDING row and the store dropped it as EDUP (-2). */
void test_relay_ci_boot_unique(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");

    /* A chat row to stage the bubbles into. */
    test_sync_reset();
    tr_event_t chat = ev_chat("1@c.us", "Sam");
    sync_apply(&chat);
    chat_uid_t cid = model_chat_uid_by_id("1@c.us");
    CHECK(cid >= 0, "ci-boot-unique: chat row created");

    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = "ws://127.0.0.1:8787";
    cfg.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.poll_ms = 2000;

    /* Incarnation 1: the first send names relay-1 and lands as PENDING. */
    r_start(&cfg);
    char id1[TR_MSG_ID_LEN];
    CHECK(r_send("1@c.us", "one", id1, sizeof id1) == 0,
          "ci-boot-unique: first incarnation send queued");
    ui_message_t m;
    memset(&m, 0, sizeof m);
    snprintf(m.id, sizeof m.id, "%s", id1);
    snprintf(m.body, sizeof m.body, "queued locally");
    m.ts = ui_msg_ts_from_local(0, 9, 30);
    m.mine = true;
    m.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m) == 0,
          "ci-boot-unique: PENDING row staged under the local id");

    r_stop();   /* persists the high-water */

    /* Incarnation 2 (a "reboot"): the fresh transport must NOT reset the
     * seq — the next id has to clear the persisted row. */
    r_start(&cfg);
    char id2[TR_MSG_ID_LEN];
    CHECK(r_send("1@c.us", "two", id2, sizeof id2) == 0,
          "ci-boot-unique: second incarnation send queued");
    CHECK(strcmp(id1, id2) != 0,
          "ci-boot-unique: local id reused across incarnations (EDUP collision)");

    /* The store-level repro: the second send's id must not collide with
     * the PENDING row — appending it creates a second bubble, not EDUP. */
    ui_message_t m2;
    memset(&m2, 0, sizeof m2);
    snprintf(m2.id, sizeof m2.id, "%s", id2);
    snprintf(m2.body, sizeof m2.body, "queued locally 2");
    m2.ts = ui_msg_ts_from_local(0, 9, 31);
    m2.mine = true;
    m2.ack = UI_MSG_ACK_PENDING;
    CHECK(model_messages_append(cid, &m2) == 0,
          "ci-boot-unique: second send dropped as EDUP (id collision)");
    ui_chat_msgs_t msgs;
    CHECK(ui_chat_messages_load(cid, &msgs) == 0 && msgs.count == 2,
          "ci-boot-unique: both bubbles survived");

    /* The high-water file holds the last id for the next boot. */
    r_stop();
    uint8_t sbuf[4];
    size_t slen = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, "relay_sendseq.bin",
                                sbuf, sizeof sbuf, &slen) == 0 && slen == 4,
          "ci-boot-unique: send-seq high-water persisted");
    uint32_t persisted = 0;
    for (int i = 0; i < 4; i++) {
        persisted |= (uint32_t)sbuf[i] << (8 * i);
    }
    CHECK(persisted >= 2, "ci-boot-unique: high-water at least the last seq");

    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
    test_sync_reset();
}

/* M26(b): a command queued before hello stays queued until the relay is
 * LIVE. RED against the pre-fix tree: the flush loop ran on the OPEN edge
 * (state CONNECTING), so the send command went out before hello proved
 * the auth was accepted — a socket the relay is about to reject (bad
 * token -> err + close) consumes the command without processing it. */
void test_relay_commands_hold_until_live(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
    hal_ws_test_force_state(HAL_WS_CLOSED);
    tr_set_ops(&tr_relay_host_ops);

    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = "ws://127.0.0.1:8787";
    cfg.api_key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    cfg.poll_ms = 2000;
    tr_start(&cfg);

    tr_event_t ev;
    memset(&ev, 0, sizeof ev);

    /* OPEN edge: exactly one auth frame, state still CONNECTING. */
    hal_ws_test_force_state(HAL_WS_OPEN);
    (void)r_host_poll(&ev, 4);
    CHECK(hal_ws_test_tx_count() == 1,
          "hold-until-live: the OPEN edge sends exactly one auth frame");

    /* Queue a command while CONNECTING (no hello yet). */
    char id[TR_MSG_ID_LEN];
    CHECK(r_send("1@c.us", "hold", id, sizeof id) == 0,
          "hold-until-live: send queued");
    (void)r_host_poll(&ev, 4);
    (void)r_host_poll(&ev, 4);
    CHECK(hal_ws_test_tx_count() == 1,
          "hold-until-live: command flushed before hello (lost on auth reject)");
    CHECK(strstr(hal_ws_test_tx(), "\"send\"") == NULL,
          "hold-until-live: send command on the wire before LIVE");

    /* hello -> LIVE -> the held command goes out, in order. */
    const char *hello = "{\"s\":1,\"hello\":{\"v\":1}}";
    CHECK(tr_relay_feed(hello, strlen(hello)) == 0,
          "hold-until-live: hello accepted");
    (void)r_host_poll(&ev, 4);
    CHECK(hal_ws_test_tx_count() == 2,
          "hold-until-live: command not flushed after LIVE");
    CHECK(strstr(hal_ws_test_tx(), "\"send\"") != NULL &&
          strstr(hal_ws_test_tx(), id) != NULL,
          "hold-until-live: held send missing after LIVE");

    hal_ws_test_reset();
    tr_stop();
    tr_set_ops(NULL);
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
}

/* M26(c): the cursor file write lives on the Core-0 worker, not the UI
 * pump. RED against the pre-fix tree: tr_relay_pump wrote
 * relay_cursor.bin synchronously on the UI thread (the sim clock charged
 * the UI stall — the flash write's ~42 ms at the 1 Hz throttle). */
void test_relay_cursor_worker_only(void)
{
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
    rj_start_test();   /* fresh transport, clean files */

    const char *hello = "{\"s\":1,\"hello\":{\"v\":1}}";
    CHECK(tr_relay_feed(hello, strlen(hello)) == 0,
          "cursor-worker: hello accepted");
    const char *chat7 = "{\"s\":7,\"chat\":{\"c\":\"123@c.us\",\"n\":\"n\"}}";
    CHECK(tr_relay_feed(chat7, strlen(chat7)) == 0,
          "cursor-worker: chat frame accepted");
    CHECK(r_cursor == 7, "cursor-worker: cursor advanced to 7");

    /* UI thread: pump across the old 1 Hz window — must not write. */
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(true);
    dp_sim_clock_begin_frame();
    for (uint32_t t = 0; t <= 5000u; t += 100u) {
        tr_relay_pump(t);
    }
    CHECK(dp_sim_clock_frame_ui_stall_us() == 0,
          "cursor-worker: the UI pump paid an I/O stall");
    uint8_t buf[8];
    size_t n = 0;
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, "relay_cursor.bin",
                                buf, sizeof buf, &n) != 0,
          "cursor-worker: the pump wrote the cursor file");

    /* The worker pass pays the write. */
    dp_sim_clock_set_ui_thread(false);
    tr_relay_worker_step(100000000u);
    CHECK(hal_storage_read_file(HAL_STORAGE_USER, "relay_cursor.bin",
                                buf, sizeof buf, &n) == 0 && n == sizeof buf,
          "cursor-worker: the worker wrote the cursor file");
    uint64_t decoded = 0;
    for (int i = 0; i < 8; i++) {
        decoded |= (uint64_t)buf[i] << (8 * i);
    }
    CHECK(decoded == 7, "cursor-worker: the file holds the cursor (7)");

    r_stop();
    hal_storage_remove(HAL_STORAGE_USER, "relay_cursor.bin");
    hal_storage_remove(HAL_STORAGE_USER, "relay_sendseq.bin");
    dp_sim_clock_reset_for_test();
    dp_sim_clock_set_ui_thread(false);
}

/* End-to-end wire test: a 10 KB message arrives as one compact preview `msg`
 * frame (with `"bl":10000`) followed by five 2 KB `body` chunk frames. Verifies
 * that `tr_relay_feed` streams chunks straight to SD without bloating r_q, and
 * `msg_store_read_body_range` reconstructs any slice losslessly. */
void test_relay_chunked_body_stream(void)
{
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
    rj_start_test();
    tr_event_t drain;
    while (r_poll(&drain, 1) > 0) { } /* drain startup status */

    const char *hello = "{\"s\":1,\"hello\":{\"v\":1}}";
    CHECK(tr_relay_feed(hello, strlen(hello)) == 0, "chunk-wire: hello");
    const char *chat = "{\"s\":2,\"chat\":{\"c\":\"99@c.us\",\"n\":\"LongChat\"}}";
    CHECK(tr_relay_feed(chat, strlen(chat)) == 0, "chunk-wire: chat");

    static char full[10001];
    memset(full, 'q', 10000);
    full[10000] = '\0';
    memcpy(full, "WIRE_HEAD_", 10);
    memcpy(full + 9990, "_WIRE_TAIL", 10);

    static char msg_frame[512];
    char prev[256];
    memcpy(prev, full, 255);
    prev[255] = '\0';
    snprintf(msg_frame, sizeof msg_frame,
             "{\"s\":3,\"msg\":{\"c\":\"99@c.us\",\"i\":\"wlong1\",\"f\":\"\","
             "\"b\":\"%s\",\"bl\":10000,\"t\":1730001000,\"o\":0,\"a\":2,\"F\":1}}",
             prev);
    CHECK(tr_relay_feed(msg_frame, strlen(msg_frame)) == 0,
          "chunk-wire: preview msg frame accepted");

    static char chunk_frame[2560];
    static char chunk_data[2001];
    for (int k = 0; k < 5; k++) {
        uint32_t off = (uint32_t)(k * 2000);
        memcpy(chunk_data, full + off, 2000);
        chunk_data[2000] = '\0';
        snprintf(chunk_frame, sizeof chunk_frame,
                 "{\"s\":%d,\"body\":{\"i\":\"wlong1\",\"o\":%u,\"d\":\"%s\",\"e\":%d}}",
                 4 + k, (unsigned)off, chunk_data, (k == 4) ? 1 : 0);
        CHECK(tr_relay_feed(chunk_frame, strlen(chunk_frame)) == 0,
              "chunk-wire: body chunk frame accepted");
    }

    /* Drain only the 2 events (CHAT + MESSAGE) — body chunks never entered r_q! */
    tr_event_t evs[8];
    int n = r_poll(evs, 8);
    CHECK(n == 2, "chunk-wire: only chat+msg entered r_q (body chunks bypassed r_q)");
    for (int i = 0; i < n; i++) {
        sync_apply(&evs[i]);
    }

    chat_uid_t uid = model_chat_uid_by_id("99@c.us");
    CHECK(uid != DP_CHAT_UID_NONE, "chunk-wire: chat uid resolved");
    uint32_t seq = msg_store_last_seq(uid);
    CHECK(seq > 0, "chunk-wire: msg seq assigned");

    static char out[4097];
    uint32_t total = 0;
    bool trunc = false;
    int got = msg_store_read_body_range(uid, seq, 0, out, sizeof out, &total, &trunc);
    CHECK(got == 4096 && total == 10000 && trunc,
          "chunk-wire: head slice 0..4096 reports total=10000, truncated=true");
    CHECK(strncmp(out, "WIRE_HEAD_", 10) == 0,
          "chunk-wire: head marker intact");

    got = msg_store_read_body_range(uid, seq, 8000, out, sizeof out, &total, &trunc);
    CHECK(got == 2000 && total == 10000 && !trunc,
          "chunk-wire: tail slice 8000..10000 reports truncated=false");
    CHECK(strcmp(out + 1990, "_WIRE_TAIL") == 0,
          "chunk-wire: tail marker intact");

    r_stop();
    model_chats_live_reset();
    model_messages_reset();
    sync_reset();
}
