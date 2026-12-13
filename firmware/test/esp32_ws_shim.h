/*
 * esp32_ws_shim.h — ~150-line Linux/pthread shim for compiling and executing
 * the REAL firmware/hal/esp32s3/hal_ws_esp32.c on host under ASan + TSan.
 *
 * Implements only the ~10 FreeRTOS / esp_websocket_client symbols that
 * hal_ws_esp32.c actually calls, backed by pthread_mutex_t, pthread_cond_t,
 * and controllable mock websocket client callbacks.
 */
#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int esp_err_t;
#define ESP_OK   0
#define ESP_FAIL -1

typedef int BaseType_t;
#define pdPASS        1
#define pdFAIL        0
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms))

#define ESP_LOGI(tag, fmt, ...) do { (void)(tag); } while (0)
#define ESP_LOGW(tag, fmt, ...) do { (void)(tag); } while (0)
#define ESP_LOGE(tag, fmt, ...) do { (void)(tag); } while (0)

typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *handler_arg, esp_event_base_t base,
                                    int32_t id, void *event_data);

/* --- FreeRTOS mutex + binary semaphore over pthreads --- */

typedef struct {
    bool            is_mutex;
    pthread_mutex_t mtx;
    pthread_cond_t  cond;
    int             count;
} StaticSemaphore_t;

typedef StaticSemaphore_t *SemaphoreHandle_t;
typedef void              *TaskHandle_t;

static inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *buf)
{
    buf->is_mutex = true;
    pthread_mutex_init(&buf->mtx, NULL);
    pthread_cond_init(&buf->cond, NULL);
    buf->count = 1;
    return buf;
}

static inline SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *buf)
{
    buf->is_mutex = false;
    pthread_mutex_init(&buf->mtx, NULL);
    pthread_cond_init(&buf->cond, NULL);
    buf->count = 0;
    return buf;
}

static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t h, uint32_t ticks)
{
    (void)ticks;
    if (h->is_mutex) {
        pthread_mutex_lock(&h->mtx);
        return pdPASS;
    }
    pthread_mutex_lock(&h->mtx);
    while (h->count == 0) {
        pthread_cond_wait(&h->cond, &h->mtx);
    }
    h->count = 0;
    pthread_mutex_unlock(&h->mtx);
    return pdPASS;
}

static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t h)
{
    if (h->is_mutex) {
        pthread_mutex_unlock(&h->mtx);
        return pdPASS;
    }
    pthread_mutex_lock(&h->mtx);
    h->count = 1;
    pthread_cond_signal(&h->cond);
    pthread_mutex_unlock(&h->mtx);
    return pdPASS;
}

static inline void vTaskDelay(uint32_t ticks_ms)
{
    usleep((useconds_t)ticks_ms * 1000u);
}

typedef struct {
    void (*fn)(void *);
    void *arg;
} shim_task_arg_t;

static inline void *shim_task_trampoline(void *p)
{
    shim_task_arg_t *ta = (shim_task_arg_t *)p;
    void (*fn)(void *) = ta->fn;
    void *arg = ta->arg;
    free(ta);
    fn(arg);
    return NULL;
}

static inline BaseType_t xTaskCreatePinnedToCore(void (*fn)(void *),
                                                 const char *name,
                                                 uint32_t stack, void *arg,
                                                 int prio, TaskHandle_t *out,
                                                 int core)
{
    (void)name; (void)stack; (void)prio; (void)core;
    shim_task_arg_t *ta = (shim_task_arg_t *)malloc(sizeof *ta);
    if (!ta) return pdFAIL;
    ta->fn = fn;
    ta->arg = arg;
    pthread_t th;
    if (pthread_create(&th, NULL, shim_task_trampoline, ta) != 0) {
        free(ta);
        return pdFAIL;
    }
    pthread_detach(th);
    if (out) *out = (TaskHandle_t)(uintptr_t)th;
    return pdPASS;
}

/* --- esp_websocket_client mock surface --- */

enum {
    WEBSOCKET_EVENT_CONNECTED = 1,
    WEBSOCKET_EVENT_DISCONNECTED = 2,
    WEBSOCKET_EVENT_DATA = 3,
    WEBSOCKET_EVENT_ERROR = 4,
    WEBSOCKET_EVENT_CLOSED = 5,
};

typedef struct {
    const char *data_ptr;
    int         data_len;
    uint8_t     op_code;
    bool        fin;
    int         payload_offset;
    int         payload_len;
} esp_websocket_event_data_t;

typedef struct {
    const char *uri;
    void       *crt_bundle_attach;
    int         buffer_size;
    bool        disable_auto_reconnect;
    int         ping_interval_sec;
} esp_websocket_client_config_t;

#define esp_crt_bundle_attach NULL

typedef struct shim_ws_client *esp_websocket_client_handle_t;

/* Implemented by the test driver (test_hal_ws_esp32.c). */
esp_websocket_client_handle_t esp_websocket_client_init(const esp_websocket_client_config_t *cfg);
esp_err_t esp_websocket_register_events(esp_websocket_client_handle_t client,
                                        int32_t event_id,
                                        esp_event_handler_t handler,
                                        void *handler_args);
esp_err_t esp_websocket_client_start(esp_websocket_client_handle_t client);
int       esp_websocket_client_send_text(esp_websocket_client_handle_t client,
                                         const char *data, int len,
                                         uint32_t timeout_ticks);
esp_err_t esp_websocket_client_stop(esp_websocket_client_handle_t client);
esp_err_t esp_websocket_client_destroy(esp_websocket_client_handle_t client);
