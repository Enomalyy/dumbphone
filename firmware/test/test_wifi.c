/*
 * test_wifi.c — the hal_net contract on the host simulator backend.
 *
 * The Wi-Fi menu (ui/ui_wifi.c) and the golden frames exercise the contract
 * shapes; this test pins the contract itself on the host backend
 * (host/src/hal_stubs.c): scan order + dedupe + saved markers, the
 * wrong-password failure state, remember/forget, and the argument guards.
 * The ESP32 backend (hal/esp32s3/hal_net_esp32.c) implements the same
 * contract over esp_wifi + NVS; its scan/connect paths are verified on
 * silicon (docs/bringup-2026-12-13.md).
 */
#include "test_host_internal.h"
#include "hal/hal_net.h"

void test_hal_net_contracts(void)
{
    /* Start from a known-clean link: earlier tests in the same binary share
     * the backend's globals. */
    hal_net_init();
    hal_net_forget();
    CHECK(hal_net_state() == HAL_NET_DISCONNECTED,
          "clean start is disconnected");

    /* ---- scan -------------------------------------------------------- */
    CHECK(hal_net_scan_start() == 0, "scan start returns 0");
    CHECK(hal_net_scan_done(), "host scan finishes synchronously");

    hal_net_ap_t aps[HAL_NET_SCAN_MAX];
    int n = hal_net_scan_results(aps, HAL_NET_SCAN_MAX);
    CHECK(n == 3, "three fake APs come back");
    if (n == 3) {
        CHECK(strcmp(aps[0].ssid, "HomeNet-2G") == 0 && aps[0].rssi == -47
                  && aps[0].secured, "strongest AP first, secured");
        CHECK(strcmp(aps[1].ssid, "Cafe_Guest") == 0 && aps[1].rssi == -68
                  && !aps[1].secured, "open AP in signal order");
        CHECK(strcmp(aps[2].ssid, "Apartment-3B") == 0 && aps[2].rssi == -79
                  && aps[2].secured, "weakest AP last");
    }
    /* Reading consumes the results: a second read without a new scan fails. */
    CHECK(hal_net_scan_results(aps, HAL_NET_SCAN_MAX) == -1,
          "results are consumed on read");
    CHECK(!hal_net_scan_done(), "scan-done clears with the read");

    /* ---- connect: wrong password ------------------------------------- */
    CHECK(hal_net_connect("HomeNet-2G", "wrongpass", true) == 0,
          "connect attempt starts");
    CHECK(hal_net_state() == HAL_NET_FAILED,
          "wrong password lands in FAILED, not an endless CONNECTING");
    uint8_t ip[4];
    CHECK(hal_net_ip(ip) == -1, "no address after a failed link");

    /* ---- connect: good password, remember ----------------------------- */
    CHECK(hal_net_connect("HomeNet-2G", "hunter2", true) == 0,
          "good connect starts");
    CHECK(hal_net_state() == HAL_NET_CONNECTED, "link is up");
    CHECK(hal_net_has_saved(), "remember=true stores the credentials");
    CHECK(strcmp(hal_net_ssid(), "HomeNet-2G") == 0, "live SSID reported");
    CHECK(hal_net_ip(ip) == 0 && ip[0] == 192 && ip[1] == 168 && ip[2] == 1
              && ip[3] == 42, "fixed host address 192.168.1.42");

    /* The saved marker shows up in the next scan, on the stored SSID only. */
    hal_net_scan_start();
    n = hal_net_scan_results(aps, HAL_NET_SCAN_MAX);
    CHECK(n == 3, "rescan after save");
    if (n == 3) {
        CHECK(aps[0].saved, "saved SSID is marked in the scan");
        CHECK(!aps[1].saved && !aps[2].saved,
              "other APs are not marked saved");
    }

    /* ---- disconnect ---------------------------------------------------- */
    CHECK(hal_net_disconnect() == 0, "disconnect returns 0");
    CHECK(hal_net_state() == HAL_NET_DISCONNECTED, "link is down");
    CHECK(hal_net_ip(ip) == -1, "no address after disconnect");
    CHECK(hal_net_has_saved(), "forget is a separate act from disconnect");

    /* ---- forget -------------------------------------------------------- */
    CHECK(hal_net_forget() == 0, "forget returns 0");
    CHECK(!hal_net_has_saved(), "store is empty after forget");
    hal_net_scan_start();
    n = hal_net_scan_results(aps, HAL_NET_SCAN_MAX);
    CHECK(n == 3, "scan after forget");
    if (n == 3) {
        CHECK(!aps[0].saved, "no saved marker after forget");
    }

    /* ---- argument guards ------------------------------------------------ */
    CHECK(hal_net_connect(NULL, "x", false) == -1, "NULL ssid refused");
    CHECK(hal_net_connect("", "x", false) == -1, "empty ssid refused");
    CHECK(hal_net_scan_results(NULL, HAL_NET_SCAN_MAX) == -1,
          "NULL out refused");
    CHECK(hal_net_scan_results(aps, 0) == -1, "zero max refused");
}