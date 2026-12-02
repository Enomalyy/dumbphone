/*
 * hal_ws_esp32.c — ESP32-S3 WebSocket HAL (RFC 6455), over esp_websocket_client.
 *
 * Backs hal_ws.h on the device build. One connection at a time; every
 * function is non-blocking to the caller — the ESP-IDF websocket client runs
 * its own task and its event handler does the parsing. The caller drives
 * hal_ws_poll_frame() from its own frame/pump loop and receives complete text
 * frames from the RX ring.
 *
 * RX ring: complete text frames live in PSRAM (DP_BIG_BSS — EXT_RAM_BSS_ATTR),
 * never in internal SRAM, so the .ext_ram.bss budget stays linear and the
 * static SRAM gate never sees it. 16 slots x 2048 B = 32 KB, plus a 2048 B
 * PSRAM reassembly buffer. All RX/state access is protected by one static
 * FreeRTOS mutex (xSemaphoreCreateMutexStatic — zero dynamic heap churn).
 *
 * Frame decoding: TEXT (0x1) and continuation (0x0) frames are reassembled
 * (payload chunks arrive in order per frame; fin marks the last frame of a
 * message). PING/PONG/CLOSE and binary frames are ignored — the library
 * auto-replies to PINGs, and the HAL is text-only.
 *
 * Stack frames are kept well under 2048 B (-fstack-usage): payloads live in
 * the PSRAM ring/buffers, never on the stack.
 */

#include "hal/hal_ws.h"
#include "hal/hal_mem.h"   /* DP_BIG_BSS (PSRAM on S3) */

#include <stdbool.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_websocket_client.h"
#include "esp_crt_bundle.h"

#define TAG "hal-ws"

/* RX ring — complete text frames waiting for hal_ws_poll_frame(). PSRAM. */
#define RX_SLOTS    16
#define RX_SLOT_CAP 2048
static DP_BIG_BSS uint8_t s_ring[RX_SLOTS][RX_SLOT_CAP];
static int               s_ring_len[RX_SLOTS];
static int               s_ring_head, s_ring_tail, s_ring_count;

/* Fragmented-frame reassembly — also PSRAM (one message at a time). */
static DP_BIG_BSS uint8_t s_reassembly[RX_SLOT_CAP];
static size_t             s_reassembly_len;
static bool               s_reassembly_active;

/* Zero-dynamic-heap mutex for the ring + state (see xSemaphoreCreateMutexStatic). */
static StaticSemaphore_t   s_mutex_storage;
static SemaphoreHandle_t   s_mutex;

static esp_websocket_client_handle_t s_client;
static volatile hal_ws_state_t       s_state = HAL_WS_CLOSED;

/* ---- helpers ------------------------------------------------------------- */

static void mutex_init(void)
{
    if (s_mutex != NULL) {
        return;
    }
    s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_storage);
}

static void ring_clear(void)
{
    s_ring_head = s_ring_tail = s_ring_count = 0;
    s_reassembly_len = 0;
    s_reassembly_active = false;
}

static void ring_push(const uint8_t *data, int len)
{
    if (s_ring_count >= RX_SLOTS || len <= 0) {
        return;   /* drop — a full ring beats a stall */
    }
    int slot = s_ring_tail;
    memcpy(s_ring[slot], data, (size_t)len);
    s_ring_len[slot] = len;
    s_ring_tail = (s_ring_tail + 1) % RX_SLOTS;
    s_ring_count++;
}

/* ---- websocket event handler (runs in the client's own task) -------------- */

static void ws_event_handler(void *args, esp_event_base_t base, int32_t event_id,
                             void *event_data)
{
    (void)args;
    (void)base;

    if (event_id == WEBSOCKET_EVENT_CONNECTED) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_state = HAL_WS_OPEN;
        xSemaphoreGive(s_mutex);
        return;
    }
    if (event_id == WEBSOCKET_EVENT_DISCONNECTED ||
        event_id == WEBSOCKET_EVENT_CLOSED) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_state = HAL_WS_CLOSED;
        xSemaphoreGive(s_mutex);
        return;
    }
    if (event_id == WEBSOCKET_EVENT_ERROR) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_state = HAL_WS_ERROR;
        xSemaphoreGive(s_mutex);
        return;
    }
    if (event_id != WEBSOCKET_EVENT_DATA) {
        return;
    }

    esp_websocket_event_data_t *ed = (esp_websocket_event_data_t *)event_data;
    if (ed == NULL || ed->data_ptr == NULL || ed->data_len <= 0) {
        return;
    }
    /* TEXT/continuation only; everything else (PING/PONG/CLOSE/binary) ignored. */
    if (ed->op_code != 0x1 && ed->op_code != 0x0) {
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    if (ed->op_code == 0x1) {
        /* New message starts here — reset any partial reassembly. */
        s_reassembly_len = 0;
        s_reassembly_active = true;
    }
    if (!s_reassembly_active) {
        /* Continuation with no preceding text frame — drop. */
        xSemaphoreGive(s_mutex);
        return;
    }

    if (s_reassembly_len + (size_t)ed->data_len > (size_t)RX_SLOT_CAP) {
        /* Message too large for the ring slot — drop it, keep the ring usable. */
        s_reassembly_len = 0;
        s_reassembly_active = false;
        xSemaphoreGive(s_mutex);
        return;
    }
    memcpy(s_reassembly + s_reassembly_len, ed->data_ptr, (size_t)ed->data_len);
    s_reassembly_len += (size_t)ed->data_len;

    if (ed->fin ||
        (int)ed->payload_offset + ed->data_len >= ed->payload_len) {
        /* Frame's payload arrived — and this is the last frame of the message. */
        if (s_reassembly_active) {
            ring_push(s_reassembly, (int)s_reassembly_len);
        }
        s_reassembly_len = 0;
        s_reassembly_active = false;
    }

    xSemaphoreGive(s_mutex);
}

/* ---- public hal_ws.h functions ------------------------------------------- */

int hal_ws_connect(const char *url)
{
    if (url == NULL || url[0] == '\0') {
        return -1;
    }
    mutex_init();
    hal_ws_close();   /* one connection at a time */

    esp_websocket_client_config_t cfg = {
        .uri = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .disable_auto_reconnect = true,
    };
    esp_websocket_client_handle_t client = esp_websocket_client_init(&cfg);
    if (client == NULL) {
        return -1;   /* s_client stays NULL; state HAL_WS_CLOSED */
    }

    esp_websocket_register_events(client, WEBSOCKET_EVENT_CONNECTED,
                                         ws_event_handler, NULL);
    esp_websocket_register_events(client, WEBSOCKET_EVENT_DISCONNECTED,
                                         ws_event_handler, NULL);
    esp_websocket_register_events(client, WEBSOCKET_EVENT_CLOSED,
                                         ws_event_handler, NULL);
    esp_websocket_register_events(client, WEBSOCKET_EVENT_ERROR,
                                         ws_event_handler, NULL);
    esp_websocket_register_events(client, WEBSOCKET_EVENT_DATA,
                                         ws_event_handler, NULL);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_client = client;
    s_state = HAL_WS_CONNECTING;
    xSemaphoreGive(s_mutex);

    if (esp_websocket_client_start(client) != ESP_OK) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_client = NULL;
        s_state = HAL_WS_CLOSED;
        xSemaphoreGive(s_mutex);
        esp_websocket_client_destroy(client);
        return -1;
    }
    return 0;
}

int hal_ws_send_text(const char *data, size_t len)
{
    mutex_init();
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    esp_websocket_client_handle_t client = s_client;
    hal_ws_state_t st = s_state;
    xSemaphoreGive(s_mutex);

    if (client == NULL || st != HAL_WS_OPEN || data == NULL) {
        return -1;
    }
    int sent = esp_websocket_client_send_text(client, data, (int)len,
                                              pdMS_TO_TICKS(1000));
    return (sent >= 0) ? 0 : -1;
}

int hal_ws_poll_frame(char *out, size_t cap, int *out_len)
{
    if (out == NULL || out_len == NULL || cap < 1) {
        return 0;   /* nothing to advance or read */
    }
    if (s_mutex == NULL) {
        /* Never connected — HAL_WS_CLOSED, ring empty. */
        return -1;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    hal_ws_state_t st = s_state;
    int ret = 0;
    if (s_ring_count > 0) {
        int slot = s_ring_head;
        int len = s_ring_len[slot];
        if (len < (int)cap) {
            memcpy(out, s_ring[slot], (size_t)len);
            out[len] = '\0';
            *out_len = len;
            ret = 1;
        }
        /* Either way the frame is consumed; a too-large frame is dropped. */
        s_ring_head = (s_ring_head + 1) % RX_SLOTS;
        s_ring_count--;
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
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    client = s_client;
    s_client = NULL;
    s_state = HAL_WS_CLOSED;
    ring_clear();
    xSemaphoreGive(s_mutex);

    /* stop/destroy block on the websocket task — never under the mutex. */
    if (client != NULL) {
        esp_websocket_client_stop(client);
        esp_websocket_client_destroy(client);
    }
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
