/*
 * relay_loopback_client.c — real C-client (transport_relay.c + hal_ws_posix.c)
 * talking over real localhost TCP/WebSocket to real Python relay_server.py.
 *
 * Driven by firmware/test/test_relay_loopback.py.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "hal/hal_storage.h"
#include "hal/hal_ws.h"
#include "model/transport.h"

extern const tr_ops_t tr_relay_host_ops;
extern int tr_relay_feed(const char *frame, size_t len);
extern const char *tr_relay_auth_frame(char *out, size_t cap);

void model_groups_seed_names(const char *const *names, int n)
{
    (void)names;
    (void)n;
}

int msg_store_stream_body_chunk(const char *msg_id, uint32_t offset,
                                const char *data, size_t len, bool done)
{
    (void)msg_id;
    (void)offset;
    (void)data;
    (void)len;
    (void)done;
    return 0;
}

/* Minimal in-memory hal_storage backing for relay_cursor.bin & relay_sendseq.bin */
typedef struct {
    char    path[64];
    uint8_t data[64];
    size_t  len;
    bool    used;
} mem_file_t;

static mem_file_t g_files[8];

int hal_storage_read_file(hal_storage_part_t part, const char *path,
                          void *buf, size_t buf_len, size_t *out_len)
{
    (void)part;
    for (int i = 0; i < 8; i++) {
        if (g_files[i].used && strcmp(g_files[i].path, path) == 0) {
            if (g_files[i].len > buf_len) return -1;
            memcpy(buf, g_files[i].data, g_files[i].len);
            if (out_len) *out_len = g_files[i].len;
            return 0;
        }
    }
    return -1;
}

int hal_storage_write_file(hal_storage_part_t part, const char *path,
                           const void *buf, size_t len)
{
    (void)part;
    if (len > sizeof g_files[0].data) return -1;
    int slot = -1;
    for (int i = 0; i < 8; i++) {
        if (g_files[i].used && strcmp(g_files[i].path, path) == 0) {
            slot = i;
            break;
        }
        if (!g_files[i].used && slot < 0) slot = i;
    }
    if (slot < 0) return -1;
    g_files[slot].used = true;
    snprintf(g_files[slot].path, sizeof g_files[slot].path, "%s", path);
    memcpy(g_files[slot].data, buf, len);
    g_files[slot].len = len;
    return 0;
}

int hal_storage_remove(hal_storage_part_t part, const char *path)
{
    (void)part;
    for (int i = 0; i < 8; i++) {
        if (g_files[i].used && strcmp(g_files[i].path, path) == 0) {
            g_files[i].used = false;
            return 0;
        }
    }
    return -1;
}

static int g_fail = 0;
#define EXPECT(cond, msg) do {                                      \
    if (!(cond)) {                                                  \
        fprintf(stderr, "LOOPBACK FAIL: %s (line %d)\n", msg, __LINE__); \
        g_fail++;                                                   \
    }                                                               \
} while (0)

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <ws_url> <token>\n", argv[0]);
        return 2;
    }
    const char *url = argv[1];
    const char *tok = argv[2];

    tr_set_ops(&tr_relay_host_ops);
    tr_config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.url = url;
    cfg.api_key = tok;
    tr_start(&cfg);

    bool got_chat = false;
    bool got_msg = false;
    bool sent_reply = false;
    bool got_sent_id = false;
    char local_id[32] = {0};

    /* Phase 1: connect -> auth -> hello -> backfill -> send -> ci rekey */
    for (int iter = 0; iter < 400 && !got_sent_id; iter++) {
        tr_event_t evs[16];
        int n = tr_poll(evs, 16);
        tr_relay_worker_step((uint32_t)(iter * 25 + 1000));
        for (int i = 0; i < n; i++) {
            if (evs[i].kind == TR_EV_CHAT &&
                strcmp(evs[i].chat_id, "15551234@c.us") == 0) {
                got_chat = true;
            }
            if (evs[i].kind == TR_EV_MESSAGE &&
                strcmp(evs[i].body, "hello from waha") == 0) {
                got_msg = true;
            }
            if (evs[i].kind == TR_EV_SENT_ID &&
                strcmp(evs[i].msg_id, local_id) == 0 &&
                strcmp(evs[i].server_id, "waha-sent-1") == 0) {
                got_sent_id = true;
            }
        }
        if (got_chat && got_msg && !sent_reply) {
            int rc = tr_send("15551234@c.us", "hi back", local_id, sizeof local_id);
            EXPECT(rc == 0 && local_id[0] != '\0', "tr_send queued");
            sent_reply = true;
        }
        usleep(25000);
    }

    EXPECT(got_chat, "received TR_EV_CHAT from real relay_server.py");
    EXPECT(got_msg, "received TR_EV_MESSAGE from real relay_server.py");
    EXPECT(got_sent_id, "received TR_EV_SENT_ID (ci rekey) from real relay_server.py");

    /* Persist cursor & disconnect */
    tr_relay_worker_step(999999u);
    uint64_t saved_cursor = 0;
    {
        uint8_t cbuf[8] = {0};
        size_t clen = 0;
        if (hal_storage_read_file(HAL_STORAGE_USER, "relay_cursor.bin",
                                  cbuf, sizeof cbuf, &clen) == 0 && clen == 8) {
            for (int i = 0; i < 8; i++) saved_cursor |= ((uint64_t)cbuf[i]) << (8 * i);
        }
    }
    EXPECT(saved_cursor > 0, "cursor persisted > 0 after live session");
    tr_stop();

    /* Phase 2: reconnect with persisted cursor */
    tr_start(&cfg);
    bool reconnected = false;
    for (int iter = 0; iter < 200; iter++) {
        tr_event_t evs[16];
        (void)tr_poll(evs, 16);
        if (hal_ws_state() == HAL_WS_OPEN &&
            strstr(tr_status(), "live") != NULL) {
            reconnected = true;
            break;
        }
        usleep(25000);
    }
    EXPECT(reconnected, "reconnected cleanly with persisted cursor");

    /* Phase 3: B7 check — server restart sends reset with s=1 (< cursor) */
    {
        const char *rst = "{\"s\":1,\"reset\":{\"r\":\"gap\"}}";
        tr_relay_feed(rst, strlen(rst));
        tr_event_t evs[8];
        int n = tr_poll(evs, 8);
        bool saw_reset = false;
        for (int i = 0; i < n; i++) {
            if (evs[i].kind == TR_EV_RESET) saw_reset = true;
        }
        EXPECT(saw_reset, "B7: reset with s=1 <= cursor emitted TR_EV_RESET");
        char af[192] = {0};
        const char *a = tr_relay_auth_frame(af, sizeof af);
        EXPECT(a != NULL && strstr(a, "\"l\":1") != NULL,
               "B7: cursor reset to 1 after reset frame");
    }

    tr_stop();
    if (g_fail == 0) {
        printf("relay_loopback_client: PASS (cursor=%u)\n", (unsigned)saved_cursor);
    }
    return g_fail == 0 ? 0 : 1;
}
