/*
 * hal_ws_esp32.c — ESP32-S3 WebSocket HAL (RFC 6455), over esp_websocket_client.
 *
 * Stage 0 simplification:
 *   - No deferred-across-reconnect TX queue (transport_relay.c already owns
 *     r_cmd_q[16] across disconnects and only flushes commands when LIVE).
 *   - hal_ws_close() clears the active TX ring and increments s_session_gen,
 *     making TX-before-auth (N4) impossible by construction and saving 16 KB
 *     of PSRAM.
 *   - ws_tx_task_fn() copies the head frame into static s_tx_inflight under
 *     s_mutex before calling blocking esp_websocket_client_send_text(), so a
 *     concurrent close/reconnect/push can never race the in-flight buffer.
 *   - Commit and retry both verify (s_client == client && s_session_gen == gen).
 *   - Compiles unchanged on Linux under -DDP_HAL_WS_ESP32_SHIM=1 for ASan/TSan
 *     concurrency verification of the real device code.
 */

#include "hal/hal_ws.h"
#include "hal/hal_mem.h"   /* DP_BIG_BSS (PSRAM on S3) */
#include "hal/ws_rx_session.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef DP_HAL_WS_ESP32_SHIM
#include "esp32_ws_shim.h"
#else
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"
#endif

#define TAG "hal-ws"

/* RX ring + fragment reassembly — pure state machine, PSRAM buffers. */
static DP_BIG_BSS uint8_t s_ring[WS_RX_SLOTS][WS_RX_SLOT_CAP];
static DP_BIG_BSS uint8_t s_msg_buf[WS_RX_SLOT_CAP];
static ws_rx_session_t    s_rx;

/* TX ring — single active per-session ring, cleared on close/connect. */
#define WS_TX_SLOTS        8
#define WS_TX_SLOT_CAP     2048
#define TX_SEND_TIMEOUT_MS 250
#define TX_RETRY_DELAY_MS  50

static DP_BIG_BSS uint8_t s_txq[WS_TX_SLOTS][WS_TX_SLOT_CAP];
static int                s_tx_len[WS_TX_SLOTS];
static int                s_tx_head, s_tx_tail, s_tx_count;
static DP_BIG_BSS uint8_t s_tx_inflight[WS_TX_SLOT_CAP];

/* Reap list (N13): clients handed over by hal_ws_close() for task-owned
 * destruction so close() never blocks the UI thread on stop/destroy. */
#define WS_REAP_SLOTS 8
static esp_websocket_client_handle_t s_reap[WS_REAP_SLOTS];
static int s_reap_head, s_reap_tail, s_reap_count;

#define WS_TX_STACK 5120
#define WS_TX_PRIO  3
#define WS_TX_CORE  1

static StaticSemaphore_t   s_mutex_storage;
static SemaphoreHandle_t   s_mutex;

static StaticSemaphore_t   s_tx_sem_storage;
static SemaphoreHandle_t   s_tx_sem;
static TaskHandle_t        s_tx_task;

static esp_websocket_client_handle_t s_client;
static hal_ws_state_t                s_state = HAL_WS_CLOSED;
static uint32_t                      s_session_gen = 0;

/* ---- helpers ------------------------------------------------------------- */

static void mutex_init(void)
{
    if (s_mutex != NULL) {
        return;
    }
    s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_storage);
}

static void tx_clear_locked(void)
{
    s_tx_head = 0;
    s_tx_tail = 0;
    s_tx_count = 0;
}

static void session_begin_locked(void)
{
    s_session_gen++;
    tx_clear_locked();
    ws_rx_session_begin(&s_rx, s_ring, s_msg_buf, sizeof s_msg_buf);
}

/* ---- TX drain task ------------------------------------------------------- */

static void ws_tx_reap(void)
{
    for (;;) {
        esp_websocket_client_handle_t z;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_reap_count == 0) {
            xSemaphoreGive(s_mutex);
            return;
        }
        z = s_reap[s_reap_head];
        s_reap_head = (s_reap_head + 1) % WS_REAP_SLOTS;
        s_reap_count--;
        xSemaphoreGive(s_mutex);
        esp_websocket_client_stop(z);
        esp_websocket_client_destroy(z);
    }
}

static void ws_tx_task_fn(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_tx_sem, portMAX_DELAY);
        ws_tx_reap();
        for (;;) {
            esp_websocket_client_handle_t client = NULL;
            uint32_t gen = 0;
            int len = 0;
            bool go = false;

            xSemaphoreTake(s_mutex, portMAX_DELAY);
            if (s_client != NULL && s_state == HAL_WS_OPEN && s_tx_count > 0) {
                client = s_client;
                gen = s_session_gen;
                len = s_tx_len[s_tx_head];
                if (len > 0 && len <= WS_TX_SLOT_CAP) {
                    memcpy(s_tx_inflight, s_txq[s_tx_head], (size_t)len);
                    go = true;
                }
            }
            xSemaphoreGive(s_mutex);
            if (!go) {
                break;
            }

            int sent = esp_websocket_client_send_text(
                client, (const char *)s_tx_inflight, len,
                pdMS_TO_TICKS(TX_SEND_TIMEOUT_MS));

            bool retry = false;
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            bool same_session = (s_client == client && s_session_gen == gen);
            if (sent >= 0) {
                if (same_session && s_tx_count > 0) {
                    s_tx_head = (s_tx_head + 1) % WS_TX_SLOTS;
                    s_tx_count--;
                }
            } else {
                retry = same_session && (s_state == HAL_WS_OPEN) &&
                        (s_tx_count > 0);
            }
            xSemaphoreGive(s_mutex);

            if (sent < 0) {
                if (retry) {
                    vTaskDelay(pdMS_TO_TICKS(TX_RETRY_DELAY_MS));
                    ws_tx_reap();
                    continue;
                }
                ws_tx_reap();
                break;
            }
            ws_tx_reap();
        }
    }
}

static void tx_init(void)
{
    if (s_tx_sem != NULL) {
        return;
    }
    s_tx_sem = xSemaphoreCreateBinaryStatic(&s_tx_sem_storage);
    if (s_tx_sem == NULL) {
        return;
    }
    if (s_tx_task == NULL &&
        xTaskCreatePinnedToCore(ws_tx_task_fn, "ws_tx", WS_TX_STACK,
                                NULL, WS_TX_PRIO, &s_tx_task,
                                WS_TX_CORE) != pdPASS) {
        s_tx_task = NULL;
    }
}

/* ---- websocket event handler --------------------------------------------- */

static void ws_event_handler(void *args, esp_event_base_t base, int32_t event_id,
                             void *event_data)
{
    (void)base;
    esp_websocket_client_handle_t who = (esp_websocket_client_handle_t)args;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (who == NULL || who != s_client) {
        xSemaphoreGive(s_mutex);
        return;   /* detached client — ignore late events */
    }

    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        s_state = HAL_WS_OPEN;
        xSemaphoreGive(s_mutex);
        return;
    }
    if (event_id == WEBSOCKET_EVENT_DISCONNECTED ||
        event_id == WEBSOCKET_EVENT_CLOSED) {
        s_state = HAL_WS_CLOSED;
        xSemaphoreGive(s_mutex);
        return;
    }
    if (event_id == WEBSOCKET_EVENT_ERROR) {
        s_state = HAL_WS_ERROR;
        xSemaphoreGive(s_mutex);
        return;
    }
    if (event_id != WEBSOCKET_EVENT_DATA) {
        xSemaphoreGive(s_mutex);
        return;
    }

    esp_websocket_event_data_t *ed = (esp_websocket_event_data_t *)event_data;
    if (ed == NULL || ed->data_len < 0) {
        xSemaphoreGive(s_mutex);
        return;
    }
    if (ed->op_code != 0x1 && ed->op_code != 0x0) {
        xSemaphoreGive(s_mutex);
        return;
    }

    (void)ws_rx_session_feed(&s_rx,
                             (const uint8_t *)ed->data_ptr,
                             ed->data_len,
                             ed->op_code, ed->fin,
                             ed->payload_offset, ed->payload_len);

    xSemaphoreGive(s_mutex);
}

/* ---- public hal_ws.h functions ------------------------------------------- */

int hal_ws_connect(const char *url)
{
    if (url == NULL || url[0] == '\0') {
        return -1;
    }
    mutex_init();
    tx_init();
    hal_ws_close();

    esp_websocket_client_config_t cfg = {
        .uri = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .disable_auto_reconnect = true,
        .ping_interval_sec = 20,
    };
    esp_websocket_client_handle_t client = esp_websocket_client_init(&cfg);
    if (client == NULL) {
        return -1;
    }

    esp_websocket_register_events(client, WEBSOCKET_EVENT_CONNECTED,
                                  ws_event_handler, (void *)client);
    esp_websocket_register_events(client, WEBSOCKET_EVENT_DISCONNECTED,
                                  ws_event_handler, (void *)client);
    esp_websocket_register_events(client, WEBSOCKET_EVENT_CLOSED,
                                  ws_event_handler, (void *)client);
    esp_websocket_register_events(client, WEBSOCKET_EVENT_ERROR,
                                  ws_event_handler, (void *)client);
    esp_websocket_register_events(client, WEBSOCKET_EVENT_DATA,
                                  ws_event_handler, (void *)client);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    session_begin_locked();
    s_client = client;
    s_state = HAL_WS_CONNECTING;
    xSemaphoreGive(s_mutex);

    if (esp_websocket_client_start(client) != ESP_OK) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_client == client) {
            s_client = NULL;
            s_state = HAL_WS_CLOSED;
            tx_clear_locked();
            s_session_gen++;
        }
        xSemaphoreGive(s_mutex);
        esp_websocket_client_destroy(client);
        return -1;
    }
    return 0;
}

int hal_ws_send_text(const char *data, size_t len)
{
    mutex_init();
    tx_init();
    if (data == NULL) {
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    if (s_tx_sem == NULL || s_tx_task == NULL) {
        return -1;
    }
    if (len > WS_TX_SLOT_CAP) {
        return -1;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int rc = -1;
    if (s_state == HAL_WS_OPEN && s_client != NULL &&
        s_tx_count < WS_TX_SLOTS) {
        memcpy(s_txq[s_tx_tail], data, len);
        s_tx_len[s_tx_tail] = (int)len;
        s_tx_tail = (s_tx_tail + 1) % WS_TX_SLOTS;
        s_tx_count++;
        rc = 0;
    }
    xSemaphoreGive(s_mutex);

    if (rc == 0) {
        xSemaphoreGive(s_tx_sem);
    }
    return rc;
}

int hal_ws_send_ping(void)
{
    /* esp_websocket_client sends RFC 6455 PINGs natively every
     * ping_interval_sec (20 s) on its own task. */
    return hal_ws_state() == HAL_WS_OPEN ? 0 : -1;
}

int hal_ws_poll_frame(char *out, size_t cap, int *out_len)
{
    if (out == NULL || out_len == NULL || cap < 1) {
        return 0;
    }
    if (s_mutex == NULL) {
        return -1;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    hal_ws_state_t st = s_state;
    int ret = 0;
    if (s_rx.count > 0) {
        ret = ws_rx_session_pop(&s_rx, out, cap, out_len) > 0 ? 1 : 0;
    } else if (st == HAL_WS_CLOSED || st == HAL_WS_ERROR) {
        ret = -1;
    }
    xSemaphoreGive(s_mutex);
    return ret;
}

void hal_ws_close(void)
{
    if (s_mutex == NULL) {
        return;
    }

    esp_websocket_client_handle_t client;
    bool reap = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    client = s_client;
    s_client = NULL;
    s_state = HAL_WS_CLOSED;
    s_session_gen++;
    tx_clear_locked();
    ws_rx_session_clear(&s_rx);
    if (client != NULL) {
        if (s_reap_count < WS_REAP_SLOTS && s_tx_task != NULL) {
            s_reap[s_reap_tail] = client;
            s_reap_tail = (s_reap_tail + 1) % WS_REAP_SLOTS;
            s_reap_count++;
            reap = true;
        }
    }
    xSemaphoreGive(s_mutex);

    if (client == NULL) {
        return;
    }
    if (reap) {
        xSemaphoreGive(s_tx_sem);
        return;
    }
    ESP_LOGE(TAG, "reap list full or no ws_tx task — destroying client inline");
    esp_websocket_client_stop(client);
    esp_websocket_client_destroy(client);
}

hal_ws_state_t hal_ws_state(void)
{
    if (s_mutex == NULL) {
        return HAL_WS_CLOSED;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    hal_ws_state_t st = s_state;
    xSemaphoreGive(s_mutex);
    return st;
}
