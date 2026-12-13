/*
 * test_hal_ws_esp32.c — real execution + TSan/ASan concurrency tests for
 * firmware/hal/esp32s3/hal_ws_esp32.c (compiled directly via esp32_ws_shim.h).
 *
 * Covers every S5/S7 failure mode through the REAL public entry points:
 *   1. Fragmented RX + zero-len final CONT reassembly (catches S5 deaf-radio
 *      and N26(a) empty CONT drop).
 *   2. Transient send_text failure (-1 once, then ok) + bounded retry without
 *      a second hal_ws_send_text() call (catches S7a inverted retry predicate).
 *   3. Rapid connect(c1) -> send(slow, blocks 60ms) -> close(c1) ->
 *      connect(c2) -> send(auth) under both success and error completion of c1:
 *      - c2 delivers auth first and never loses it (catches S7a commit bug);
 *      - TSan reports zero data races on TX buffer (catches ws_txq_peek race);
 *      - c1 is stopped & destroyed exactly once; c2 is never leaked (N13);
 *      - late WEBSOCKET_EVENT_DATA from c1 is ignored by c2 (N13).
 */
#define DP_HAL_WS_ESP32_SHIM 1
#include "hal/esp32s3/hal_ws_esp32.c"

#include <assert.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg) do {                                        \
    if (cond) {                                                      \
        g_pass++;                                                    \
    } else {                                                         \
        g_fail++;                                                    \
        fprintf(stderr, "FAIL: %s (line %d)\n", (msg), __LINE__);    \
    }                                                                \
} while (0)

struct shim_ws_client {
    int                 id;
    char                uri[128];
    esp_event_handler_t handler;
    void               *handler_arg;
    pthread_mutex_t     mtx;
    int                 stop_count;
    int                 destroy_count;
    /* Controllable send_text behavior */
    int                 fail_first_n;
    int                 send_delay_ms;
    int                 send_calls;
    int                 tx_count;
    char                tx_frames[8][256];
};

static pthread_mutex_t g_mock_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct shim_ws_client g_clients[16];
static int g_client_seq = 0;
static int g_next_fail_first_n = 0;
static int g_next_send_delay_ms = 0;

esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg)
{
    pthread_mutex_lock(&g_mock_mtx);
    assert(g_client_seq < 16);
    struct shim_ws_client *c = &g_clients[g_client_seq];
    memset(c, 0, sizeof *c);
    c->id = g_client_seq + 1;
    pthread_mutex_init(&c->mtx, NULL);
    snprintf(c->uri, sizeof c->uri, "%s", cfg && cfg->uri ? cfg->uri : "");
    c->fail_first_n = g_next_fail_first_n;
    c->send_delay_ms = g_next_send_delay_ms;
    g_next_fail_first_n = 0;
    g_next_send_delay_ms = 0;
    g_client_seq++;
    pthread_mutex_unlock(&g_mock_mtx);
    return c;
}

esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client,
                                        int32_t event_id,
                                        esp_event_handler_t handler,
                                        void *handler_args)
{
    (void)event_id;
    pthread_mutex_lock(&client->mtx);
    client->handler = handler;
    client->handler_arg = handler_args;
    pthread_mutex_unlock(&client->mtx);
    return ESP_OK;
}

esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client)
{
    (void)client;
    return ESP_OK;
}

int esp_websocket_client_send_text(esp_websocket_client_handle_t client,
                                   const char *data, int len,
                                   uint32_t timeout_ticks)
{
    (void)timeout_ticks;
    /* Read payload into local copy to let TSan detect any race on `data`! */
    char snap[256];
    int n = len < (int)(sizeof snap - 1) ? len : (int)(sizeof snap - 1);
    memcpy(snap, data, (size_t)n);
    snap[n] = '\0';

    pthread_mutex_lock(&client->mtx);
    int delay = client->send_delay_ms;
    int call_no = client->send_calls++;
    bool should_fail = (call_no < client->fail_first_n);
    pthread_mutex_unlock(&client->mtx);

    if (delay > 0) {
        usleep((useconds_t)delay * 1000u);
        /* Re-read `data` after delay: if another thread overwrote `data`
         * while send_text was blocked, TSan catches it and snap mismatches! */
        if (memcmp(snap, data, (size_t)n) != 0) {
            fprintf(stderr, "RACE: send_text buffer mutated mid-flight!\n");
            g_fail++;
        }
    }

    if (should_fail) {
        return -1;
    }

    pthread_mutex_lock(&client->mtx);
    if (client->tx_count < 8) {
        snprintf(client->tx_frames[client->tx_count],
                 sizeof client->tx_frames[0], "%s", snap);
        client->tx_count++;
    }
    pthread_mutex_unlock(&client->mtx);
    return len;
}

esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client)
{
    pthread_mutex_lock(&client->mtx);
    client->stop_count++;
    pthread_mutex_unlock(&client->mtx);
    return ESP_OK;
}

esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client)
{
    pthread_mutex_lock(&client->mtx);
    client->destroy_count++;
    pthread_mutex_unlock(&client->mtx);
    return ESP_OK;
}

static void fire_event(struct shim_ws_client *c, int32_t ev, void *data)
{
    pthread_mutex_lock(&c->mtx);
    esp_event_handler_t h = c->handler;
    void *arg = c->handler_arg;
    pthread_mutex_unlock(&c->mtx);
    if (h) h(arg, "WS", ev, data);
}

static bool wait_tx_count(struct shim_ws_client *c, int want, int timeout_ms)
{
    for (int t = 0; t < timeout_ms; t += 5) {
        pthread_mutex_lock(&c->mtx);
        int got = c->tx_count;
        pthread_mutex_unlock(&c->mtx);
        if (got >= want) return true;
        usleep(5000);
    }
    return false;
}

static bool wait_reaped(struct shim_ws_client *c, int timeout_ms)
{
    for (int t = 0; t < timeout_ms; t += 5) {
        pthread_mutex_lock(&c->mtx);
        int s = c->stop_count;
        int d = c->destroy_count;
        pthread_mutex_unlock(&c->mtx);
        if (s == 1 && d == 1) return true;
        usleep(5000);
    }
    return false;
}

static void test_1_fragmented_rx(void)
{
    CHECK(hal_ws_connect("ws://127.0.0.1:8765/ws") == 0, "t1: connect ok");
    struct shim_ws_client *c = &g_clients[g_client_seq - 1];
    fire_event(c, WEBSOCKET_EVENT_CONNECTED, NULL);
    CHECK(hal_ws_state() == HAL_WS_OPEN, "t1: state OPEN");

    /* Two chunks + empty final CONT(fin=1) */
    const char *p1 = "{\"t\":\"hello\",";
    const char *p2 = "\"s\":42}";
    esp_websocket_event_data_t d1 = {
        .data_ptr = p1, .data_len = (int)strlen(p1),
        .op_code = 0x1, .fin = false,
        .payload_offset = 0, .payload_len = (int)strlen(p1)
    };
    esp_websocket_event_data_t d2 = {
        .data_ptr = p2, .data_len = (int)strlen(p2),
        .op_code = 0x0, .fin = false,
        .payload_offset = 0, .payload_len = (int)strlen(p2)
    };
    esp_websocket_event_data_t d3 = {
        .data_ptr = NULL, .data_len = 0,
        .op_code = 0x0, .fin = true,
        .payload_offset = 0, .payload_len = 0
    };
    fire_event(c, WEBSOCKET_EVENT_DATA, &d1);
    fire_event(c, WEBSOCKET_EVENT_DATA, &d2);
    char out[256];
    int out_len = 0;
    CHECK(hal_ws_poll_frame(out, sizeof out, &out_len) == 0,
          "t1: incomplete before final CONT");
    fire_event(c, WEBSOCKET_EVENT_DATA, &d3);
    CHECK(hal_ws_poll_frame(out, sizeof out, &out_len) == 1,
          "t1: complete after empty final CONT");
    CHECK(out_len == (int)(strlen(p1) + strlen(p2)) &&
          strcmp(out, "{\"t\":\"hello\",\"s\":42}") == 0,
          "t1: assembled payload exact");

    hal_ws_close();
    CHECK(wait_reaped(c, 500), "t1: client reaped exactly once");
}

static void test_2_transient_send_retry(void)
{
    g_next_fail_first_n = 1; /* first send_text returns -1, second succeeds */
    CHECK(hal_ws_connect("ws://127.0.0.1:8765/ws") == 0, "t2: connect ok");
    struct shim_ws_client *c = &g_clients[g_client_seq - 1];
    fire_event(c, WEBSOCKET_EVENT_CONNECTED, NULL);

    const char *msg = "{\"auth\":\"tok\"}";
    CHECK(hal_ws_send_text(msg, strlen(msg)) == 0, "t2: send_text queued");
    CHECK(wait_tx_count(c, 1, 500),
          "t2: transient -1 retried automatically without second send_text");

    pthread_mutex_lock(&c->mtx);
    CHECK(c->send_calls == 2 && strcmp(c->tx_frames[0], msg) == 0,
          "t2: send_calls==2 and payload intact");
    pthread_mutex_unlock(&c->mtx);

    hal_ws_close();
    CHECK(wait_reaped(c, 500), "t2: client reaped");
}

static void test_3_rapid_reconnect_race(int c1_fail_first_n)
{
    g_next_send_delay_ms = 60;
    g_next_fail_first_n = c1_fail_first_n;
    CHECK(hal_ws_connect("ws://127.0.0.1:8765/ws") == 0, "t3: connect c1");
    struct shim_ws_client *c1 = &g_clients[g_client_seq - 1];
    fire_event(c1, WEBSOCKET_EVENT_CONNECTED, NULL);

    /* Queue slow frame + stale frame on c1 */
    const char *slow = "{\"send\":\"stale-1\"}";
    const char *stale2 = "{\"send\":\"stale-2\"}";
    CHECK(hal_ws_send_text(slow, strlen(slow)) == 0, "t3: queue slow on c1");
    CHECK(hal_ws_send_text(stale2, strlen(stale2)) == 0, "t3: queue stale2 on c1");

    /* Wait 15 ms so ws_tx_task_fn is actively blocked inside c1's send_text */
    usleep(15000);

    /* Now close c1, open c2, and immediately send auth on c2 while c1 is
     * STILL blocked in send_text! */
    hal_ws_close();
    CHECK(hal_ws_connect("ws://127.0.0.1:8765/ws") == 0, "t3: connect c2");
    struct shim_ws_client *c2 = &g_clients[g_client_seq - 1];
    fire_event(c2, WEBSOCKET_EVENT_CONNECTED, NULL);

    const char *auth = "{\"auth\":\"c2-secret\"}";
    CHECK(hal_ws_send_text(auth, strlen(auth)) == 0, "t3: queue auth on c2");

    /* Late RX event from detached c1 must be ignored by c2 */
    const char *late = "{\"t\":\"evil-from-c1\"}";
    esp_websocket_event_data_t ld = {
        .data_ptr = late, .data_len = (int)strlen(late),
        .op_code = 0x1, .fin = true,
        .payload_offset = 0, .payload_len = (int)strlen(late)
    };
    fire_event(c1, WEBSOCKET_EVENT_DATA, &ld);

    CHECK(wait_tx_count(c2, 1, 500), "t3: c2 delivered auth frame");
    CHECK(wait_reaped(c1, 500), "t3: c1 stopped & destroyed exactly once");

    pthread_mutex_lock(&c2->mtx);
    CHECK(c2->tx_count == 1 && strcmp(c2->tx_frames[0], auth) == 0,
          "t3: c2 sent ONLY auth (no stale c1 frames before auth)");
    pthread_mutex_unlock(&c2->mtx);

    char out[256];
    int out_len = 0;
    CHECK(hal_ws_poll_frame(out, sizeof out, &out_len) == 0,
          "t3: late c1 RX ignored on c2");

    hal_ws_close();
    CHECK(wait_reaped(c2, 500), "t3: c2 reaped cleanly");
}

int main(void)
{
    test_1_fragmented_rx();
    test_2_transient_send_retry();
    test_3_rapid_reconnect_race(0);  /* c1 slow send returns success */
    test_3_rapid_reconnect_race(1);  /* c1 slow send returns -1 */

    printf("test_hal_ws_esp32: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
