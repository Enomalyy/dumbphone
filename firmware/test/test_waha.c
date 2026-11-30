/*
 * test_waha.c — host unit tests for the WAHA transport (audit #57 finding 15).
 *
 * transport_waha.c is compiled only into the desktop binary, so its internals
 * have no coverage. This test includes the source itself: the statics under
 * test (the JSON builder, the command ring, the request-header builder) are
 * exactly the pieces that must not need a server, a thread or a socket.
 *
 * The jv_add() OOM path uses the file's test-only fault seam
 * (DP_WAHA_TEST, see jv_alloc()). Under ASan a stale v->items would abort on
 * the double free, and LeakSanitizer would flag a dropped value.
 *
 * No framework: main() + checks + a PASS/FAIL summary, exit 0 iff all pass.
 * What is NOT tested here: anything that needs a live HTTP/WS peer
 * (http_request, ws_recv, the worker loop) — that is integration territory.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../host/src/transport_waha.c"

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

/* A failed jv_add() grow must leave the node exactly as it was: no pointer
 * to realloc-freed memory, so the later jv_free() cannot double-free. */
static void test_jv_add_oom(void)
{
    /* items allocation succeeds, the keys allocation fails. */
    jv_t *v = jv_new(JV_OBJ);
    CHECK(v != NULL, "jv_new(JV_OBJ)");
    wa_test_allocs = 0;
    wa_test_fail_alloc_at = 2;
    jv_add(v, "k", jv_new(JV_NUM));
    wa_test_fail_alloc_at = 0;
    CHECK(v->n == 0, "jv_add OOM(keys): nothing appended");
    CHECK(v->items == NULL && v->keys == NULL && v->cap == 0,
          "jv_add OOM(keys): node untouched");
    jv_free(v);   /* ASan: a stale v->items would double-free here */

    /* the items allocation itself fails. */
    v = jv_new(JV_OBJ);
    wa_test_allocs = 0;
    wa_test_fail_alloc_at = 1;
    jv_add(v, "k", jv_new(JV_STR));
    wa_test_fail_alloc_at = 0;
    CHECK(v->n == 0 && v->cap == 0, "jv_add OOM(items): node untouched");
    jv_free(v);

    /* the same node still grows normally after a failed attempt. */
    v = jv_new(JV_OBJ);
    wa_test_allocs = 0;
    wa_test_fail_alloc_at = 2;
    jv_add(v, "a", jv_new(JV_NUM));
    wa_test_fail_alloc_at = 0;
    CHECK(v->n == 0, "jv_add OOM(keys): first add dropped");
    jv_add(v, "b", jv_new(JV_NUM));
    CHECK(v->n == 1 && v->keys && strcmp(v->keys[0], "b") == 0,
          "jv_add recovers after OOM");
    jv_free(v);

    /* a successful grow keeps every earlier entry and its key. */
    v = jv_new(JV_OBJ);
    char key[16];
    for (int i = 0; i < 40; i++) {
        snprintf(key, sizeof key, "k%d", i);
        jv_add(v, key, jv_new(JV_NUM));
    }
    int kept = v->n == 40;
    for (int i = 0; i < 40 && kept; i++) {
        snprintf(key, sizeof key, "k%d", i);
        kept = v->keys[i] && strcmp(v->keys[i], key) == 0 && v->items[i];
    }
    CHECK(kept, "jv_add growth keeps entries and keys");
    jv_free(v);
}

/* A full ring must be reported (cmd_push -> -1), never silently dropped. */
static void test_cmd_push_full(void)
{
    g_ch = g_ct = g_cn = 0;
    wa_cmd_t c;
    memset(&c, 0, sizeof c);
    int queued = 0, refused = 0;
    for (int i = 0; i < WA_CMD_MAX + 4; i++) {
        snprintf(c.chat_id, sizeof c.chat_id, "chat%d@c.us", i);
        if (cmd_push(&c) == 0) {
            queued++;
        } else {
            refused++;
        }
    }
    CHECK(queued == WA_CMD_MAX, "cmd_push queues exactly WA_CMD_MAX");
    CHECK(refused == 4, "cmd_push returns -1 when the ring is full");

    int drained = 0, ordered = 1;
    wa_cmd_t out;
    while (cmd_pop(&out, 0)) {
        if (atoi(out.chat_id + 4) != drained) {
            ordered = 0;
        }
        drained++;
    }
    CHECK(ordered, "cmd ring drains in FIFO order");
    CHECK(drained == WA_CMD_MAX, "cmd_pop drains what was queued");
    CHECK(cmd_push(&c) == 0, "cmd_push works again after draining");

    g_ch = g_ct = g_cn = 0;
}

/* waha_send() must surface the full ring as a refusal with no id handed to
 * the store (compose then shows a FAILED bubble instead of a pending one). */
static void test_send_refused_when_full(void)
{
    g_ch = g_ct = g_cn = 0;
    g_run = 1;
    char id[UI_MSG_ID_LEN];
    int all_ok = 1;
    for (int i = 0; i < WA_CMD_MAX; i++) {
        if (waha_send("c@c.us", "x", id, sizeof id) != 0) {
            all_ok = 0;
        }
    }
    CHECK(all_ok, "waha_send queues while there is room");
    id[0] = '\0';
    CHECK(waha_send("c@c.us", "x", id, sizeof id) == -1,
          "waha_send refuses a full ring");
    CHECK(id[0] == '\0', "waha_send names no id it could not queue");
    g_run = 0;
    wa_cmd_t out;
    while (cmd_pop(&out, 0)) {
        /* drain */
    }
}

/* The request head must never claim a length at or past its buffer: every
 * cap from 1 up must either fail or produce a NUL-terminated string inside
 * the cap, with every byte beyond it untouched. */
static void test_http_header_clamp(void)
{
    char hdr[128];
    int n = build_http_headers(hdr, sizeof hdr, "GET",
                               "/api/default/chats/1@c.us/messages?limit=15",
                               "127.0.0.1", 3000, "key", NULL);
    CHECK(n > 0 && (size_t)n < sizeof hdr, "normal request head fits");
    CHECK((size_t)n == strlen(hdr), "header length matches the string");
    CHECK(n >= 4 && strcmp(hdr + n - 4, "\r\n\r\n") == 0,
          "request head ends with a blank line");

    char guard[192];
    int inside = 1, untouched = 1, failed = 0;
    for (size_t cap = 1; cap <= 128; cap++) {
        memset(guard, 'Z', sizeof guard);
        int m = build_http_headers(guard, cap, "GET",
                                   "/api/default/chats/"
                                   "120363000000000000@g.us/messages?limit=15",
                                   "127.0.0.1", 3000,
                                   "a-very-long-api-key-for-the-clamp-test", NULL);
        if (m < 0) {
            failed++;
        } else if ((size_t)m >= cap || guard[m] != '\0' ||
                   strlen(guard) != (size_t)m) {
            inside = 0;
        }
        for (size_t i = cap; i < sizeof guard; i++) {
            if (guard[i] != 'Z') {
                untouched = 0;
            }
        }
    }
    CHECK(inside, "header build stays inside cap");
    CHECK(untouched, "header build never writes past cap");
    CHECK(failed > 0, "a too-small cap fails instead of truncating silently");
}

/* The status snapshot: the UI gets a copy, so a later worker write cannot
 * change the string it is holding. */
static void test_status_snapshot(void)
{
    set_status("waha: testing");
    CHECK(strcmp(waha_status(), "waha: testing") == 0, "status reflects set_status");
    const char *held = waha_status();
    set_status("waha: changed");
    CHECK(strcmp(held, "waha: testing") == 0, "held snapshot is not rewritten");
    set_status("waha: off");
}

int main(void)
{
    test_jv_add_oom();
    test_cmd_push_full();
    test_send_refused_when_full();
    test_http_header_clamp();
    test_status_snapshot();

    printf("test-waha: %d passed, %d failed\n", n_pass, n_fail);
    return n_fail == 0 ? 0 : 1;
}
