/*
 * hal_input_esp32.c — the S3 input backend (hal/hal_input.h).
 *
 * Board: Waveshare ESP32-S3-Touch-LCD-3.5. Two real input sources, both wired
 * from the vendor BSP at https://github.com/waveshareteam/ESP32-S3-Touch-LCD-3.5
 * @ c7dc9f78 (long form: dumbphone/docs/board-bringup.md §2.3, §7, §8):
 *
 *   - FT6336U capacitive touch at I2C 0x38 on the shared bus (SDA 8 / SCL 7,
 *     400 kHz). Register-level poll, because the chip has no driver of ours to
 *     lean on and ~60 lines beat a managed component. Status 0x02 (low nibble =
 *     points), point 1 at 0x03: x = ((XH & 0x0F) << 8) | XL, same for y.
 *     Coordinates are used raw: the vendor configures x_max 320 / y_max 480
 *     with swap_xy = mirror_x = mirror_y = 0 at rotation 0.
 *
 *     The interrupt is NOT available to us as a GPIO: TP_INT lands on TCA9554
 *     P2, an expander input, and the vendor's own config sets
 *     int_gpio_num = GPIO_NUM_NC and lets its LVGL port poll. We poll too, at a
 *     10 ms floor. TODO(board): read P2 over I2C to gate the poll if the bus
 *     time ever matters — bsp_board.cpp is the reference for the expander read.
 *
 *   - Two momentary buttons: BOOT on GPIO0 (active-low) and PWR on TCA9554 P6
 *     / SYS_OUT (active-high). The RESET button is wired to CHIP_PU and is not
 *     readable. The key they map to is OUR choice, not the vendor's — BOOT ->
 *     BACK, PWR -> POWER — and lives in one table below.
 *
 * The T9 keypad of Prototype #1 is not on this module, so every keypad_pin_t
 * entry stays -1: the mechanism is the same non-blocking edge detector the host
 * pump uses, and a future keypad only has to fill in the pins.
 *
 * No debounce yet: the vendor uses iot_button with its default timing, ours
 * samples at the poll period. A 10 ms/50 ms floor is enough for a prototype and
 * a TODO for the shell that will actually need it.
 *
 * Compiled, gate green, never run on silicon.
 */

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/usb_serial_jtag.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "dp_board_esp32.h"
#include "hal/hal_display.h"
#include "hal/hal_input.h"

static const char *TAG = "dp-input";

/* FT6336U: address and the two registers this backend needs. The full map is
 * sensorlib/src/REG/FT6X36Constants.h; the factory driver uses the same two
 * (esp_lcd_touch_ft6336.c). */
#define DP_TOUCH_ADDR       0x38
#define DP_TOUCH_REG_STATUS 0x02
#define DP_TOUCH_REG_P1_XH  0x03  /* XH XL YH YL weight area */

/* Poll floors. The UI's indev timer asks every 10 ms, so the touch floor just
 * stops the bus being hammered; the buttons are sampled slower because one of
 * them costs an I2C transaction through the expander. */
#define DP_TOUCH_POLL_MS 10
#define DP_BTN_POLL_MS   50

#define DP_PIN_BOOT 0            /* GPIO0, active-low, also the boot strap */

typedef struct {
    hal_key_t key;
    int       gpio;        /* -1 = no pin assigned (issue #17: the map is out of scope) */
} keypad_pin_t;

/* One row per key in hal_key_t order, so the table cannot drift from the enum.
 * All -1: this module has no T9 keypad. */
static const keypad_pin_t g_keypad[] = {
    { HAL_KEY_HOME,        -1 },
    { HAL_KEY_BACK,        -1 },
    { HAL_KEY_POWER,       -1 },
    { HAL_KEY_VOLUME_UP,   -1 },
    { HAL_KEY_VOLUME_DOWN, -1 },
    { HAL_KEY_MENU,        -1 },
    { HAL_KEY_UP,          -1 },
    { HAL_KEY_DOWN,        -1 },
    { HAL_KEY_LEFT,        -1 },
    { HAL_KEY_RIGHT,       -1 },
    { HAL_KEY_OK,          -1 },
    { HAL_KEY_CALL,        -1 },
    { HAL_KEY_END,         -1 },
    { HAL_KEY_SHOULDER_L,  -1 },
    { HAL_KEY_SHOULDER_R,  -1 },
    { HAL_KEY_DIGIT_0,     -1 },
    { HAL_KEY_DIGIT_1,     -1 },
    { HAL_KEY_DIGIT_2,     -1 },
    { HAL_KEY_DIGIT_3,     -1 },
    { HAL_KEY_DIGIT_4,     -1 },
    { HAL_KEY_DIGIT_5,     -1 },
    { HAL_KEY_DIGIT_6,     -1 },
    { HAL_KEY_DIGIT_7,     -1 },
    { HAL_KEY_DIGIT_8,     -1 },
    { HAL_KEY_DIGIT_9,     -1 },
    { HAL_KEY_STAR,        -1 },
    { HAL_KEY_HASH,        -1 },
};

/* The two buttons this board has. `gpio` >= 0 is read with the GPIO driver;
 * `exio` >= 0 is read from the TCA9554 input register. Exactly one of the two
 * is set. Polarity is the vendor's: BOOT low = pressed, SYS_OUT high = pressed
 * (include/bsp/board.h: "BOOT GPIO0 is active-low; PWR SYS_OUT on TCA9554 EXIO6
 * is active-high"). */
typedef struct {
    hal_key_t key;
    int       gpio;        /* -1 = not a GPIO */
    int       exio;        /* -1 = not an expander pin */
    bool      active_high;
} board_button_t;

static const board_button_t g_buttons[] = {
    { HAL_KEY_BACK,  DP_PIN_BOOT,     -1,               false },
    { HAL_KEY_POWER, -1,              DP_EXIO_SYS_OUT,  true  },
};

#define DP_BUTTONS (sizeof g_buttons / sizeof g_buttons[0])

/* Last observed level per key: the edge detector's memory. Active-low keys read
 * low when pressed, so a falling edge is a key-down. */
static int g_last[ sizeof g_keypad / sizeof g_keypad[0] ];

/* -1 until the first successful sample, so a button held during boot does not
 * emit a spurious press. */
static int g_btn_last[DP_BUTTONS];

static bool    ready;
static bool    keypad_ready;
static bool    usb_keys_ready;

/* USB-Serial-JTAG key injector (dev workaround while no physical T9 keypad is
 * wired to the Waveshare board): reads single bytes or ANSI arrows from
 * /dev/ttyACM0 and synthesises real HAL_INPUT_KEY_DOWN / KEY_UP pairs so T9,
 * D-pad nav, and Wi-Fi password entry work live on glass from a PC keyboard or
 * automated script (tools/key_inject.py).
 *
 * Protocol:
 *   0-9, *, #         -> HAL_KEY_DIGIT_0..9, STAR, HASH
 *   w/k / ESC[A       -> UP      | s/j / ESC[B -> DOWN
 *   a/h / ESC[D       -> LEFT    | d/l / ESC[C -> RIGHT
 *   Space / Enter     -> OK      | q / Backspace / [ -> SHOULDER_L (OPTIONS/DEL)
 *   e / ] / b / ESC   -> SHOULDER_R (BACK)
 *   m -> MENU | H -> HOME | c -> CALL | E -> END | +/- -> VOL | p -> POWER
 *   0x01 <byte>       -> scripted long-press (600 ms hold before KEY_UP)
 *   0x02 <byte>       -> explicit KEY_DOWN (GUI press-and-hold)
 *   0x03 <byte>       -> explicit KEY_UP   (GUI release)
 *
 * Frame-skipping scroll: plain single-byte taps emit KEY_DOWN + KEY_UP with
 * zero inter-key stall so ui_input_poll() drains an entire rapid burst in one
 * iteration and LVGL renders ONLY the final frame instead of every step. */
#define DP_USB_KEY_HOLD_MS  600
#define DP_USB_KEY_Q_CAP    64

typedef struct {
    hal_input_type_t type;
    hal_key_t        key;
    uint32_t         hold_ms;  /* >0 only for scripted 0x01 holds */
} usb_ev_t;

static usb_ev_t  g_usb_q[DP_USB_KEY_Q_CAP];
static int       g_usb_q_head;
static int       g_usb_q_tail;
static int       g_usb_q_count;
static bool      g_usb_key_held;
static hal_key_t g_usb_held_key;
static int64_t   g_usb_release_us;
static uint8_t   g_usb_esc_state;  /* 0=idle, 1=got ESC, 2=got ESC[ */
static uint8_t   g_usb_prefix;     /* 0=tap, 1=hold, 2=down, 3=up */
static int64_t   g_usb_esc_us;     /* bare-ESC disambiguation timer */

static i2c_master_dev_handle_t touch;      /* NULL when the chip is not there */
static int64_t next_touch_us;
static int64_t next_button_us;

/* Touch state machine + 125 Hz Core-0 SPSC ring buffer: FT6336U is polled
 * every 8 ms on Core 0 even while LVGL renders a frame on Core 1, so fast
 * 60-100 ms finger flicks are captured in full instead of turning into taps. */
#define DP_TOUCH_Q_CAP 32
static hal_input_event_t g_touch_q[DP_TOUCH_Q_CAP];
static atomic_uint       g_touch_head;
static atomic_uint       g_touch_tail;
static bool              touch_task_up;

static bool     touch_down;
static uint16_t touch_x, touch_y;

static void touch_q_push(const hal_input_event_t *ev)
{
    unsigned head = atomic_load_explicit(&g_touch_head, memory_order_relaxed);
    unsigned next = (head + 1u) % DP_TOUCH_Q_CAP;
    unsigned tail = atomic_load_explicit(&g_touch_tail, memory_order_acquire);
    if (next == tail) {
        /* Ring full: overwrite newest MOVE in place, never drop DOWN/UP. */
        if (ev->type == HAL_INPUT_TOUCH_MOVE) return;
        unsigned prev = (head + DP_TOUCH_Q_CAP - 1u) % DP_TOUCH_Q_CAP;
        g_touch_q[prev] = *ev;
        return;
    }
    g_touch_q[head] = *ev;
    atomic_store_explicit(&g_touch_head, next, memory_order_release);
}

static bool touch_q_pop(hal_input_event_t *out)
{
    unsigned tail = atomic_load_explicit(&g_touch_tail, memory_order_relaxed);
    unsigned head = atomic_load_explicit(&g_touch_head, memory_order_acquire);
    if (tail == head) return false;
    *out = g_touch_q[tail];
    atomic_store_explicit(&g_touch_tail, (tail + 1u) % DP_TOUCH_Q_CAP,
                          memory_order_release);
    return true;
}

static uint16_t panel_w = 320;   /* replaced from hal_display_info() at init */
static uint16_t panel_h = 480;

static esp_err_t touch_read(uint8_t reg, uint8_t *buf, size_t len)
{
    if (!touch) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(touch, &reg, 1, buf, len, DP_I2C_TIMEOUT_MS);
}

/* One touch sample via a single 5-byte I2C burst (0x02..0x06: TD_STATUS +
 * P1_XH..P1_YL). Returns true when *out was filled. */
static bool touch_poll(hal_input_event_t *out)
{
    if (!touch) return false;

    uint8_t raw[5] = { 0 };
    if (touch_read(DP_TOUCH_REG_STATUS, raw, sizeof raw) != ESP_OK) {
        /* A bus fault must not look like a finger lift. */
        return false;
    }
    uint8_t points = raw[0] & 0x0F;

    if (points > 0) {
        uint16_t x = (uint16_t)(((raw[1] & 0x0F) << 8) | raw[2]);
        uint16_t y = (uint16_t)(((raw[3] & 0x0F) << 8) | raw[4]);
        if (x >= panel_w) x = (uint16_t)(panel_w - 1);
        if (y >= panel_h) y = (uint16_t)(panel_h - 1);

        if (!touch_down) {
            touch_down = true;
            touch_x = x;
            touch_y = y;
            out->type = HAL_INPUT_TOUCH_DOWN;
            out->u.touch.x = x;
            out->u.touch.y = y;
            return true;
        }
        if (x != touch_x || y != touch_y) {
            touch_x = x;
            touch_y = y;
            out->type = HAL_INPUT_TOUCH_MOVE;
            out->u.touch.x = x;
            out->u.touch.y = y;
            return true;
        }
        return false;
    }

    if (!touch_down) return false;
    touch_down = false;
    out->type = HAL_INPUT_TOUCH_UP;
    out->u.touch.x = touch_x;
    out->u.touch.y = touch_y;
    return true;
}

static void touch_sampler_task(void *arg)
{
    (void)arg;
    hal_input_event_t ev;
    for (;;) {
        if (touch_poll(&ev)) {
            touch_q_push(&ev);
        }
        vTaskDelay(pdMS_TO_TICKS(8));   /* 125 Hz sampling on Core 0 */
    }
}

/* One button edge -> at most one event. The expander is read lazily and once
 * per pass, so PWR costs at most one I2C transaction per 50 ms. */
static bool button_poll(hal_input_event_t *out)
{
    uint8_t exio = 0;
    bool    exio_ok = false;

    for (size_t i = 0; i < DP_BUTTONS; i++) {
        const board_button_t *b = &g_buttons[i];
        int level;

        if (b->gpio >= 0) {
            level = gpio_get_level(b->gpio);
        } else {
            if (!exio_ok) {
                if (dp_board_expander_read(&exio) != 0) continue;
                exio_ok = true;
            }
            level = (exio >> b->exio) & 1;
        }

        bool pressed = b->active_high ? (level != 0) : (level == 0);
        if (g_btn_last[i] < 0) {
            g_btn_last[i] = pressed;   /* first sample: latch, do not report */
            continue;
        }
        const bool was = g_btn_last[i] != 0;
        if (pressed == was) continue;
        g_btn_last[i] = pressed;

        out->type = pressed ? HAL_INPUT_KEY_DOWN : HAL_INPUT_KEY_UP;
        out->u.key = b->key;
        return true;
    }
    return false;
}

/* The T9 keypad path: identical to the host pump's edge detector, and empty on
 * this board (every g_keypad entry is -1). Kept because it is the only place a
 * future keypad gets read, and because the loop that skips -1 pins is the same
 * one hal_input_init() configures. */
static bool keypad_poll(hal_input_event_t *out)
{
    for (size_t i = 0; i < sizeof g_keypad / sizeof g_keypad[0]; i++) {
        int pin = g_keypad[i].gpio;
        if (pin < 0) continue;

        int level = gpio_get_level(pin);
        if (level == g_last[i]) continue;
        g_last[i] = level;

        out->type = level ? HAL_INPUT_KEY_UP : HAL_INPUT_KEY_DOWN;
        out->u.key = g_keypad[i].key;
        return true;
    }
    return false;
}

/* USB-Serial-JTAG key-injector helpers. */
static bool usb_key_map(uint8_t ch, hal_key_t *out)
{
    if (ch >= '0' && ch <= '9') {
        *out = (hal_key_t)(HAL_KEY_DIGIT_0 + (ch - '0'));
        return true;
    }
    switch (ch) {
    case '*': *out = HAL_KEY_STAR; return true;
    case '#': *out = HAL_KEY_HASH; return true;
    case 'w': case 'k': *out = HAL_KEY_UP; return true;
    case 's': case 'j': *out = HAL_KEY_DOWN; return true;
    case 'a': case 'h': *out = HAL_KEY_LEFT; return true;
    case 'd': case 'l': *out = HAL_KEY_RIGHT; return true;
    case '\r': case '\n': case ' ': *out = HAL_KEY_OK; return true;
    case 0x7f: case 0x08: case '[': case 'q': *out = HAL_KEY_SHOULDER_L; return true;
    case ']': case 'b': case 'e': *out = HAL_KEY_SHOULDER_R; return true;
    case 'm': *out = HAL_KEY_MENU; return true;
    case 'H': *out = HAL_KEY_HOME; return true;
    case 'c': *out = HAL_KEY_CALL; return true;
    case 'E': *out = HAL_KEY_END; return true;
    case '+': *out = HAL_KEY_VOLUME_UP; return true;
    case '-': *out = HAL_KEY_VOLUME_DOWN; return true;
    case 'p': *out = HAL_KEY_POWER; return true;
    default: return false;
    }
}

static void usb_q_push_ev(hal_input_type_t type, hal_key_t key, uint32_t hold_ms)
{
    if (g_usb_q_count >= DP_USB_KEY_Q_CAP) return;
    g_usb_q[g_usb_q_tail].type = type;
    g_usb_q[g_usb_q_tail].key = key;
    g_usb_q[g_usb_q_tail].hold_ms = hold_ms;
    g_usb_q_tail = (g_usb_q_tail + 1) % DP_USB_KEY_Q_CAP;
    g_usb_q_count++;
}

static void usb_dispatch_key(hal_key_t k, uint8_t mode)
{
    if (mode == 2) {
        usb_q_push_ev(HAL_INPUT_KEY_DOWN, k, 0);
    } else if (mode == 3) {
        usb_q_push_ev(HAL_INPUT_KEY_UP, k, 0);
    } else if (mode == 1) {
        usb_q_push_ev(HAL_INPUT_KEY_DOWN, k, DP_USB_KEY_HOLD_MS);
    } else {
        /* Instant tap: KEY_DOWN + KEY_UP back-to-back with 0 ms stall so
         * ui_input_poll() drains all queued taps before LVGL renders! */
        usb_q_push_ev(HAL_INPUT_KEY_DOWN, k, 0);
        usb_q_push_ev(HAL_INPUT_KEY_UP, k, 0);
    }
}

extern void dp_perf_request_health(void);

static bool usb_serial_poll(hal_input_event_t *out, int64_t now)
{
    if (!usb_keys_ready) return false;

    uint8_t buf[64];
    int n = usb_serial_jtag_read_bytes(buf, sizeof buf, 0);
    for (int i = 0; i < n; i++) {
        uint8_t ch = buf[i];
        if (ch == 0x05) { /* ENQ: HIL harness requests immediate dp-health */
            dp_perf_request_health();
            continue;
        }
        if (g_usb_esc_state == 1) {
            if (ch == '[') {
                g_usb_esc_state = 2;
                continue;
            }
            g_usb_esc_state = 0;
            uint8_t mode = g_usb_prefix;
            g_usb_prefix = 0;
            usb_dispatch_key(HAL_KEY_SHOULDER_R, mode);
        } else if (g_usb_esc_state == 2) {
            g_usb_esc_state = 0;
            uint8_t mode = g_usb_prefix;
            g_usb_prefix = 0;
            if (ch == 'A') usb_dispatch_key(HAL_KEY_UP, mode);
            else if (ch == 'B') usb_dispatch_key(HAL_KEY_DOWN, mode);
            else if (ch == 'C') usb_dispatch_key(HAL_KEY_RIGHT, mode);
            else if (ch == 'D') usb_dispatch_key(HAL_KEY_LEFT, mode);
            continue;
        }
        if (ch == 0x1b) {
            g_usb_esc_state = 1;
            g_usb_esc_us = now;
            continue;
        }
        if (ch == 0x01 || ch == 0x02 || ch == 0x03) {
            g_usb_prefix = ch;
            continue;
        }
        hal_key_t k;
        uint8_t mode = g_usb_prefix;
        g_usb_prefix = 0;
        if (usb_key_map(ch, &k)) {
            usb_dispatch_key(k, mode);
        }
    }

    /* Bare ESC with no '[' within 25 ms -> SHOULDER_R (BACK). */
    if (g_usb_esc_state == 1 && (now - g_usb_esc_us) >= 25000) {
        g_usb_esc_state = 0;
        uint8_t mode = g_usb_prefix;
        g_usb_prefix = 0;
        usb_dispatch_key(HAL_KEY_SHOULDER_R, mode);
    }

    /* Release a scripted 0x01 hold once its duration elapses. */
    if (g_usb_key_held) {
        if (now >= g_usb_release_us) {
            g_usb_key_held = false;
            out->type = HAL_INPUT_KEY_UP;
            out->u.key = g_usb_held_key;
            return true;
        }
        return false;
    }

    /* Pop next queued event immediately. */
    if (g_usb_q_count > 0) {
        usb_ev_t ev = g_usb_q[g_usb_q_head];
        g_usb_q_head = (g_usb_q_head + 1) % DP_USB_KEY_Q_CAP;
        g_usb_q_count--;
        if (ev.type == HAL_INPUT_KEY_DOWN && ev.hold_ms > 0) {
            g_usb_key_held = true;
            g_usb_held_key = ev.key;
            g_usb_release_us = now + (int64_t)ev.hold_ms * 1000;
        }
        out->type = ev.type;
        out->u.key = ev.key;
        return true;
    }
    return false;
}

int hal_input_init(void)
{
    for (size_t i = 0; i < sizeof g_keypad / sizeof g_keypad[0]; i++) {
        int pin = g_keypad[i].gpio;
        if (pin < 0) continue;

        gpio_config_t io = {
            .pin_bit_mask = 1ULL << pin,
            .mode         = GPIO_MODE_INPUT,
            .pull_up_en   = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type    = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&io) != ESP_OK) {
            ESP_LOGW(TAG, "keypad pin %d could not be configured", pin);
            continue;
        }
        g_last[i] = gpio_get_level(pin);
    }
    keypad_ready = true;

    /* BOOT: input with pull-up, active low. GPIO0 is a strapping pin, but it is
     * only read here — the ROM samples it before we exist. */
    gpio_config_t boot = {
        .pin_bit_mask = 1ULL << DP_PIN_BOOT,
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    bool boot_ok = gpio_config(&boot) == ESP_OK;
    if (!boot_ok) ESP_LOGW(TAG, "BOOT button (GPIO%d) not configurable", DP_PIN_BOOT);

    for (size_t i = 0; i < DP_BUTTONS; i++) g_btn_last[i] = -1;

    /* Geometry for the coordinate clamp: the panel's own answer, so the two
     * backends cannot disagree about how wide the glass is. */
    hal_display_info_t info = { 0 };
    hal_display_info(&info);
    if (info.width && info.height) {
        panel_w = info.width;
        panel_h = info.height;
    }

    /* Touch: probe before adding a device, so an absent chip costs one bounded
     * transaction instead of a timeout on every poll (QEMU has no FT6336). The
     * expander pulse in hal_display_init() is what released it from reset — the
     * FT6336's RST is tied to LCD_RST on this board. */
    i2c_master_bus_handle_t bus = dp_board_i2c();
    if (!bus) {
        ESP_LOGW(TAG, "no I2C bus — touch and PWR button unavailable");
    } else if (i2c_master_probe(bus, DP_TOUCH_ADDR, DP_I2C_TIMEOUT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "no FT6336 at 0x%02X — touch unavailable", DP_TOUCH_ADDR);
    } else {
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address  = DP_TOUCH_ADDR,
            .scl_speed_hz    = DP_I2C_FREQ_HZ,
        };
        if (i2c_master_bus_add_device(bus, &cfg, &touch) != ESP_OK) {
            touch = NULL;
            ESP_LOGW(TAG, "FT6336 device add failed");
        } else {
            if (xTaskCreatePinnedToCore(touch_sampler_task, "touch", 2560,
                                        NULL, 4, NULL, 0) == pdPASS) {
                touch_task_up = true;
                ESP_LOGI(TAG, "FT6336 up at 0x%02X (125 Hz Core-0 sampler)",
                         DP_TOUCH_ADDR);
            } else {
                ESP_LOGI(TAG, "FT6336 up at 0x%02X (polled, INT is on TCA9554 P2)",
                         DP_TOUCH_ADDR);
            }
        }
    }

    /* USB-Serial-JTAG key injector (non-blocking RX over /dev/ttyACM0).
     * Harmless if unavailable (e.g. QEMU): logs a warning and stays off. */
    if (usb_serial_jtag_is_driver_installed()) {
        usb_keys_ready = true;
    } else {
        usb_serial_jtag_driver_config_t ucfg = {
            .rx_buffer_size = 256,
            .tx_buffer_size = 256,
        };
        if (usb_serial_jtag_driver_install(&ucfg) == ESP_OK) {
            usb_keys_ready = true;
            ESP_LOGI(TAG, "USB-serial key injector ready (tools/key_inject.py)");
        } else {
            ESP_LOGW(TAG, "USB-serial key injector unavailable");
        }
    }

    ready = true;
    return boot_ok ? 0 : -1;
}

bool hal_input_poll(hal_input_event_t *out)
{
    if (!out || !ready) return false;

    const int64_t now = esp_timer_get_time();

    /* Cheap: no pins on this board, and the table is where a keypad would go. */
    if (keypad_ready && keypad_poll(out)) return true;
    if (usb_serial_poll(out, now)) return true;

    if (touch_task_up) {
        if (touch_q_pop(out)) return true;
    } else if (now >= next_touch_us) {
        next_touch_us = now + (int64_t)DP_TOUCH_POLL_MS * 1000;
        if (touch_poll(out)) return true;
    }
    if (now >= next_button_us) {
        next_button_us = now + (int64_t)DP_BTN_POLL_MS * 1000;
        if (button_poll(out)) return true;
    }
    return false;
}
