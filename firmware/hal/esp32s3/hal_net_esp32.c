/*
 * hal_net_esp32.c — ESP32-S3 Wi-Fi STA: scan, connect, credential store.
 *
 * Two ways in:
 *   * BOOT AUTOCONNECT — CONFIG_DUMBPHONE_WIFI_SSID/PASS (gitignored
 *     sdkconfig.local) or the NVS store ("wifi_ssid"/"wifi_pass"/
 *     "wifi_saved" in namespace "system"). When credentials exist the
 *     radio comes up at init and connects; auto-reconnect keeps the link
 *     across drops. This is the power-up path the Stage 1 bring-up proved.
 *   * RUNTIME — hal_net_scan_start/connect/disconnect/forget, driven by
 *     the Settings > Wi-Fi page. The radio is brought up lazily here, so
 *     a device with no credentials never touches the radio at boot (QEMU
 *     and the offline boot stay clean).
 *
 * The scan and the association are async: esp_wifi events drive the state
 * machine (scan-done collects the AP table; disconnect classifies auth
 * failures as HAL_NET_FAILED instead of reconnecting into a wrong password
 * forever; GOT_IP records the IP and persists the store when remember was
 * asked for). Passwords are never logged.
 */

#include "hal/hal_net.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "hal/hal_mem.h"   /* DP_BIG_BSS (PSRAM on S3) */

static const char *TAG = "dp-net";

#define NVS_NS        "system"
#define NVS_KEY_SSID  "wifi_ssid"
#define NVS_KEY_PASS  "wifi_pass"
#define NVS_KEY_SAVED "wifi_saved"

static atomic_int s_net_state = HAL_NET_DISCONNECTED;
static bool       s_inited = false;     /* hal_net_init ran              */
static bool       s_radio_up = false;   /* esp_wifi_start succeeded      */
static bool       s_user_down = false;  /* disconnect() asked: no retry  */
static bool       s_connect_pending = false; /* config set, START awaits */
static bool       s_remember = false;   /* persist the store on GOT_IP   */
static int        s_auth_retries = 0;   /* transient AUTH_EXPIRE retries */

static char s_cur_ssid[HAL_NET_SSID_MAX];   /* connected/attempted SSID */
static uint8_t s_ip[4];
static bool s_has_ip = false;

/* Scan results (filled in the SCAN_DONE event, read by the UI). */
static hal_net_ap_t s_aps[HAL_NET_SCAN_MAX];
static int          s_n_aps = 0;
static volatile bool s_scan_done = false;
static volatile bool s_scan_busy = false;

/* The raw scan-record buffer lives in PSRAM: collect_scan_results() runs on
 * ESP-IDF's sys_evt task, whose stack is only 2,304 B — a 16-slot
 * wifi_ap_record_t array (~1.5 KB) on that stack is a crash waiting for the
 * first real scan (review 2026-12-13). */
static DP_BIG_BSS wifi_ap_record_t s_scan_recs[HAL_NET_SCAN_MAX];

/* s_aps/s_n_aps are written by the sys_evt task (SCAN_DONE) and read by the
 * UI thread (hal_net_scan_results): a static mutex orders them
 * (hal_storage_sdmmc.c idiom). radio_up() creates it before registering the
 * event handler, so it always exists by the time a scan can land. */
static StaticSemaphore_t s_scan_lock_buf;
static SemaphoreHandle_t s_scan_lock;

static void set_state(hal_net_state_t st)
{
    atomic_store_explicit(&s_net_state, st, memory_order_release);
}

/* ---- NVS credential store ------------------------------------------ */

static void load_nvs_str(const char *key, char *out, size_t cap)
{
    if (!out || cap == 0) return;
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = cap;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        out[0] = '\0';
    }
    nvs_close(h);
}

static bool save_nvs_creds(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_str(h, NVS_KEY_SSID, ssid) == ESP_OK &&
              nvs_set_str(h, NVS_KEY_PASS, pass ? pass : "") == ESP_OK &&
              nvs_set_u8(h, NVS_KEY_SAVED, 1) == ESP_OK;
    if (ok) nvs_commit(h);
    nvs_close(h);
    return ok;
}

static void erase_nvs_creds(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, NVS_KEY_SSID);
    nvs_erase_key(h, NVS_KEY_PASS);
    nvs_erase_key(h, NVS_KEY_SAVED);
    nvs_commit(h);
    nvs_close(h);
}

static bool nvs_has_saved(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t saved = 0;
    esp_err_t e = nvs_get_u8(h, NVS_KEY_SAVED, &saved);
    nvs_close(h);
    return e == ESP_OK && saved;
}

/* ---- events ---------------------------------------------------------- */

static void collect_scan_results(void)
{
    uint16_t num = 0;
    if (esp_wifi_scan_get_ap_num(&num) != ESP_OK || num == 0) return;
    if (num > HAL_NET_SCAN_MAX) num = HAL_NET_SCAN_MAX;
    /* PSRAM buffer, not stack: see s_scan_recs above. */
    if (esp_wifi_scan_get_ap_records(&num, s_scan_recs) != ESP_OK) return;
    uint16_t got = num;

    if (!s_scan_lock) return;   /* created in radio_up before any event */
    if (xSemaphoreTake(s_scan_lock, portMAX_DELAY) != pdTRUE) return;

    int n = 0;
    for (uint16_t i = 0; i < got; i++) {
        const char *s = (const char *)s_scan_recs[i].ssid;
        if (!s[0]) continue;
        /* Dedupe: keep the strongest BSS per SSID. */
        int slot = -1;
        for (int j = 0; j < n; j++) {
            if (strcmp(s_aps[j].ssid, s) == 0) { slot = j; break; }
        }
        if (slot >= 0) {
            if (s_scan_recs[i].rssi > s_aps[slot].rssi) {
                s_aps[slot].rssi = s_scan_recs[i].rssi;
                s_aps[slot].secured = s_scan_recs[i].authmode != WIFI_AUTH_OPEN;
            }
        } else if (n < HAL_NET_SCAN_MAX) {
            memset(&s_aps[n], 0, sizeof s_aps[n]);
            snprintf(s_aps[n].ssid, sizeof s_aps[n].ssid, "%s", s);
            s_aps[n].rssi = s_scan_recs[i].rssi;
            s_aps[n].secured = s_scan_recs[i].authmode != WIFI_AUTH_OPEN;
            n++;
        }
    }
    s_n_aps = n;

    xSemaphoreGive(s_scan_lock);
}

static void net_event_handler(void *arg, esp_event_base_t base,
                              int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_connect_pending) {
            /* hal_net_init() set the config before the radio started;
             * connect now that the STA is up. */
            s_connect_pending = false;
            set_state(HAL_NET_CONNECTING);
            esp_wifi_connect();
        } else if (s_cur_ssid[0] && !s_user_down) {
            set_state(HAL_NET_CONNECTING);
            esp_wifi_connect();   /* stored credentials: autoconnect */
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev =
            (wifi_event_sta_disconnected_t *)data;
        uint8_t reason = ev ? ev->reason : 0;
        bool auth_fail =
            reason == WIFI_REASON_AUTH_EXPIRE ||
            reason == WIFI_REASON_AUTH_LEAVE ||
            reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
            reason == WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT ||
            reason == WIFI_REASON_802_1X_AUTH_FAILED ||
            reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
            reason == WIFI_REASON_CONNECTION_FAIL;
        if (auth_fail && s_auth_retries >= 3) {
            /* Wrong password / no handshake after retries: say so and STOP.
             * Retrying forever would loop on a bad credential, while 3 retries
             * absorb transient AUTH_EXPIRE (reason 2) kicks right after a fast
             * reboot. */
            set_state(HAL_NET_FAILED);
            ESP_LOGW(TAG, "Wi-Fi connect failed (reason %u) — check password",
                     (unsigned)reason);
        } else if (auth_fail) {
            s_auth_retries++;
            set_state(HAL_NET_CONNECTING);
            ESP_LOGW(TAG, "Wi-Fi auth disconnect (reason %u) — retry %d/3",
                     (unsigned)reason, s_auth_retries);
            esp_wifi_connect();
        } else if (s_user_down) {
            set_state(HAL_NET_DISCONNECTED);
            ESP_LOGI(TAG, "Wi-Fi disconnected (user)");
        } else {
            set_state(HAL_NET_CONNECTING);
            ESP_LOGW(TAG, "Wi-Fi disconnected — reconnecting");
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        collect_scan_results();
        s_scan_busy = false;
        s_scan_done = true;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        s_auth_retries = 0;
        set_state(HAL_NET_CONNECTED);
        s_has_ip = true;
        memcpy(s_ip, &ev->ip_info.ip, 4);
        ESP_LOGI(TAG, "Wi-Fi connected, IP=" IPSTR, IP2STR(&ev->ip_info.ip));
        if (s_remember) {
            wifi_config_t cur;
            if (esp_wifi_get_config(WIFI_IF_STA, &cur) == ESP_OK) {
                if (save_nvs_creds((const char *)cur.sta.ssid,
                                   (const char *)cur.sta.password)) {
                    ESP_LOGI(TAG, "credentials stored for next boot");
                } else {
                    ESP_LOGW(TAG, "could not store credentials");
                }
            }
            s_remember = false;
        }
    }
}

/* ---- radio bring-up (lazy) ------------------------------------------ */

static int radio_up(void)
{
    if (s_radio_up) return 0;

    if (!s_scan_lock) {
        s_scan_lock = xSemaphoreCreateMutexStatic(&s_scan_lock_buf);
        if (!s_scan_lock) {
            ESP_LOGE(TAG, "no scan-result mutex");
            return -1;
        }
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return -1;

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return -1;

    if (esp_netif_create_default_wifi_sta() == NULL) return -1;

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK) return -1;

    esp_event_handler_instance_t inst;
    if (esp_event_handler_instance_register(
            WIFI_EVENT, ESP_EVENT_ANY_ID, net_event_handler, NULL, &inst) != ESP_OK) {
        return -1;
    }
    if (esp_event_handler_instance_register(
            IP_EVENT, IP_EVENT_STA_GOT_IP, net_event_handler, NULL, &inst) != ESP_OK) {
        return -1;
    }

    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK) return -1;
    if (esp_wifi_start() != ESP_OK) return -1;

    s_radio_up = true;
    return 0;
}

/* ---- public API ------------------------------------------------------ */

int hal_net_init(void)
{
    if (s_inited) return 0;
    s_inited = true;

    char ssid[HAL_NET_SSID_MAX] = {0};
    char pass[65] = {0};

#ifdef CONFIG_DUMBPHONE_WIFI_SSID
    snprintf(ssid, sizeof ssid, "%s", CONFIG_DUMBPHONE_WIFI_SSID);
#endif
#ifdef CONFIG_DUMBPHONE_WIFI_PASS
    snprintf(pass, sizeof pass, "%s", CONFIG_DUMBPHONE_WIFI_PASS);
#endif
    if (ssid[0] == '\0') {
        load_nvs_str(NVS_KEY_SSID, ssid, sizeof ssid);
        load_nvs_str(NVS_KEY_PASS, pass, sizeof pass);
    }

    if (ssid[0] == '\0') {
        ESP_LOGI(TAG, "no Wi-Fi SSID configured (offline mode)");
        return 0;
    }

    if (radio_up() != 0) return -1;

    wifi_config_t wcfg;
    memset(&wcfg, 0, sizeof wcfg);
    memcpy(wcfg.sta.ssid, ssid, strnlen(ssid, sizeof wcfg.sta.ssid));
    memcpy(wcfg.sta.password, pass, strnlen(pass, sizeof wcfg.sta.password));
    wcfg.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    snprintf(s_cur_ssid, sizeof s_cur_ssid, "%s", ssid);
    s_user_down = false;
    if (esp_wifi_set_config(WIFI_IF_STA, &wcfg) != ESP_OK) return -1;
    /* The STA_START handler connects when the radio reports up; if START
     * already fired (race), connect here instead. */
    s_connect_pending = true;
    if (esp_wifi_connect() != ESP_OK) {
        /* Not up yet — STA_START will pick up s_connect_pending. */
    }

    ESP_LOGI(TAG, "Wi-Fi STA started (SSID=%s)", ssid);
    return 0;
}

hal_net_state_t hal_net_state(void)
{
    return (hal_net_state_t)atomic_load_explicit(&s_net_state,
                                                 memory_order_acquire);
}

int hal_net_scan_start(void)
{
    if (s_scan_busy) return 1;
    if (radio_up() != 0) return -1;

    s_scan_busy = true;
    s_scan_done = false;
    s_n_aps = 0;

    wifi_scan_config_t scfg;
    memset(&scfg, 0, sizeof scfg);
    scfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scfg.scan_time.active.min = 120;   /* ms dwell per channel */
    scfg.scan_time.active.max = 240;

    if (esp_wifi_scan_start(&scfg, false) != ESP_OK) {
        s_scan_busy = false;
        ESP_LOGW(TAG, "scan start failed");
        return -1;
    }
    return 0;
}

bool hal_net_scan_done(void)
{
    return s_scan_done;
}

int hal_net_scan_results(hal_net_ap_t *out, int max)
{
    if (!out || max <= 0 || !s_scan_done) return -1;
    s_scan_done = false;

    char saved_ssid[HAL_NET_SSID_MAX] = "";
    bool have_saved = nvs_has_saved();
    if (have_saved) {
        load_nvs_str(NVS_KEY_SSID, saved_ssid, sizeof saved_ssid);
    }

    /* Insertion-sort a scratch copy by RSSI (descending) so the strongest
     * network leads the list, then copy out (dedupe already happened at
     * collection; a second pass guards a truncated `max`). */
    hal_net_ap_t tmp[HAL_NET_SCAN_MAX];
    int n;
    if (!s_scan_lock ||
        xSemaphoreTake(s_scan_lock, portMAX_DELAY) != pdTRUE) {
        return -1;
    }
    n = s_n_aps;
    if (n > HAL_NET_SCAN_MAX) n = HAL_NET_SCAN_MAX;
    memcpy(tmp, s_aps, (size_t)n * sizeof tmp[0]);
    xSemaphoreGive(s_scan_lock);
    for (int i = 1; i < n; i++) {
        hal_net_ap_t key = tmp[i];
        int j = i - 1;
        while (j >= 0 && tmp[j].rssi < key.rssi) {
            tmp[j + 1] = tmp[j];
            j--;
        }
        tmp[j + 1] = key;
    }

    int copied = 0;
    for (int i = 0; i < n && copied < max; i++) {
        bool dup = false;
        for (int j = 0; j < copied; j++) {
            if (strcmp(out[j].ssid, tmp[i].ssid) == 0) { dup = true; break; }
        }
        if (dup) continue;
        out[copied] = tmp[i];
        if (have_saved && saved_ssid[0] &&
            strcmp(tmp[i].ssid, saved_ssid) == 0) {
            out[copied].saved = true;
        }
        copied++;
    }
    return copied;
}

int hal_net_connect(const char *ssid, const char *pass, bool remember)
{
    if (!ssid || !ssid[0] || strlen(ssid) >= HAL_NET_SSID_MAX) return -1;
    if (radio_up() != 0) return -1;

    wifi_config_t wcfg;
    memset(&wcfg, 0, sizeof wcfg);
    memcpy(wcfg.sta.ssid, ssid, strnlen(ssid, sizeof wcfg.sta.ssid));
    if (pass) {
        memcpy(wcfg.sta.password, pass, strnlen(pass, sizeof wcfg.sta.password));
    }
    wcfg.sta.threshold.authmode = (pass && pass[0]) ? WIFI_AUTH_WPA2_PSK
                                                    : WIFI_AUTH_OPEN;

    s_user_down = false;
    s_remember = remember;
    s_auth_retries = 0;
    snprintf(s_cur_ssid, sizeof s_cur_ssid, "%s", ssid);
    s_has_ip = false;
    memset(s_ip, 0, sizeof s_ip);
    set_state(HAL_NET_CONNECTING);

    if (esp_wifi_set_config(WIFI_IF_STA, &wcfg) != ESP_OK ||
        esp_wifi_connect() != ESP_OK) {
        set_state(HAL_NET_FAILED);
        return -1;
    }
    return 0;
}

int hal_net_disconnect(void)
{
    s_user_down = true;
    s_has_ip = false;
    memset(s_ip, 0, sizeof s_ip);
    set_state(HAL_NET_DISCONNECTED);
    if (s_radio_up) {
        esp_wifi_disconnect();
    }
    return 0;
}

bool hal_net_has_saved(void)
{
    return nvs_has_saved();
}

int hal_net_forget(void)
{
    erase_nvs_creds();
    return hal_net_disconnect();
}

const char *hal_net_ssid(void)
{
    return s_cur_ssid;
}

int hal_net_ip(uint8_t out[4])
{
    if (!out || !s_has_ip || hal_net_state() != HAL_NET_CONNECTED) return -1;
    memcpy(out, s_ip, 4);
    return 0;
}

int hal_net_tcp_connect(const char *host, uint16_t port)
{
    if (!host || !host[0]) return -1;
    char pstr[8];
    snprintf(pstr, sizeof pstr, "%u", (unsigned)port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res) return -1;
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

int hal_net_tcp_send(int fd, const void *buf, size_t len)
{
    if (fd < 0 || (!buf && len)) return -1;
    return (int)send(fd, buf, len, 0);
}

int hal_net_tcp_recv(int fd, void *buf, size_t len)
{
    if (fd < 0 || (!buf && len)) return -1;
    return (int)recv(fd, buf, len, 0);
}

int hal_net_tcp_close(int fd)
{
    if (fd < 0) return -1;
    return close(fd);
}