/*
 * hal_net.h — network interface (Prototype #1: WiFi-only, no cellular).
 * Declarations only; backends come later: esp_wifi/lwIP on the S3, plain
 * POSIX sockets on the host simulator.
 *
 * The Wi-Fi seam (2026-12-13): scan / connect / disconnect / forget plus
 * the credential store. The contract is ASYNC on purpose — the radio's
 * scan and association take seconds, and the UI thread must never wait on
 * them:
 *
 *   hal_net_scan_start()      kick a scan (radio comes up if it is down)
 *   hal_net_scan_done()       poll: are finished results waiting?
 *   hal_net_scan_results()    copy them out (deduplicated, signal order)
 *
 *   hal_net_connect(ssid, pass, remember)   begin an association
 *   hal_net_state()           poll: CONNECTING -> CONNECTED | FAILED
 *   hal_net_disconnect()      user-initiated down (no auto-reconnect)
 *
 * The credential store: `remember` associates the choice with the store
 * (NVS on the device, the host backend's own store); a successful connect
 * (GOT_IP) persists SSID + password so hal_net_init() auto-reconnects on
 * the next power-up. Passwords are never logged. hal_net_forget() erases
 * the store and drops the link.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HAL_NET_DISCONNECTED = 0,
    HAL_NET_CONNECTING,
    HAL_NET_CONNECTED,
    /* The last connect attempt failed at the radio level (wrong password,
     * handshake timeout, ...). The UI reads this as "check the password". */
    HAL_NET_FAILED,
} hal_net_state_t;

/* ---- scan ---------------------------------------------------------- */

#define HAL_NET_SSID_MAX 33    /* 802.11 SSID field: 32 bytes + NUL */
#define HAL_NET_SCAN_MAX 16    /* results the contract hands out     */

typedef struct {
    char   ssid[HAL_NET_SSID_MAX];
    int8_t rssi;       /* dBm of the (strongest) BSS for this SSID */
    bool   secured;    /* auth mode is not OPEN                    */
    bool   saved;      /* this SSID's credentials are in the store */
} hal_net_ap_t;

/* Kick an async scan (brings the radio up if it is down). Returns:
 *  0 = scan started · 1 = a scan is already running · -1 = radio error. */
int  hal_net_scan_start(void);
/* True while finished scan results are waiting to be read. */
bool hal_net_scan_done(void);
/* Copy the finished results (deduplicated by SSID, strongest first) into
 * out (max entries). Returns the count copied, or -1 when no scan has
 * finished (or out is NULL). Reading consumes the results. */
int  hal_net_scan_results(hal_net_ap_t *out, int max);

/* ---- connect / forget ---------------------------------------------- */

/* Begin associating to ssid with pass. remember=true persists the pair to
 * the store once the link is up (GOT_IP), so the next boot reconnects.
 * Returns 0 = attempt started, -1 = bad argument / radio down / error. */
int  hal_net_connect(const char *ssid, const char *pass, bool remember);
/* User-initiated down: drops the link and stops the auto-reconnect loop. */
int  hal_net_disconnect(void);
/* True while the store holds a network's credentials. */
bool hal_net_has_saved(void);
/* Erase the stored credentials and drop the link. 0 on success. */
int  hal_net_forget(void);

/* The live link: the connected (or last attempted) SSID and its IPv4.
 * hal_net_ssid() returns "" when nothing was ever attempted;
 * hal_net_ip() returns 0 and fills out[4] when an address is held,
 * -1 otherwise. */
const char *hal_net_ssid(void);
int hal_net_ip(uint8_t out[4]);

/* ---- lifecycle + sockets ------------------------------------------- */

int  hal_net_init(void);

hal_net_state_t hal_net_state(void);

/* Open a TCP connection to host:port. Returns fd >= 0 on success, <0 on error. */
int  hal_net_tcp_connect(const char *host, uint16_t port);
int  hal_net_tcp_send(int fd, const void *buf, size_t len);
int  hal_net_tcp_recv(int fd, void *buf, size_t len);
int  hal_net_tcp_close(int fd);

#ifdef __cplusplus
}
#endif