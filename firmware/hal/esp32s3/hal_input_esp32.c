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

#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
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

static i2c_master_dev_handle_t touch;      /* NULL when the chip is not there */
static int64_t next_touch_us;
static int64_t next_button_us;

/* Touch state machine: the chip reports "N points"; we synthesise DOWN/MOVE/UP
 * from the edge, which is what hal_input.h's consumers expect. */
static bool     touch_down;
static uint16_t touch_x, touch_y;

static uint16_t panel_w = 320;   /* replaced from hal_display_info() at init */
static uint16_t panel_h = 480;

static esp_err_t touch_read(uint8_t reg, uint8_t *buf, size_t len)
{
    if (!touch) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(touch, &reg, 1, buf, len, DP_I2C_TIMEOUT_MS);
}

/* One touch frame -> at most one event. Returns true when *out was filled. */
static bool touch_poll(hal_input_event_t *out)
{
    if (!touch) return false;

    uint8_t points = 0;
    if (touch_read(DP_TOUCH_REG_STATUS, &points, 1) != ESP_OK) {
        /* A bus fault must not look like a finger lift. */
        return false;
    }
    points &= 0x0F;

    if (points > 0) {
        uint8_t p[5] = { 0 };
        if (touch_read(DP_TOUCH_REG_P1_XH, p, sizeof p) != ESP_OK) return false;

        uint16_t x = (uint16_t)(((p[0] & 0x0F) << 8) | p[1]);
        uint16_t y = (uint16_t)(((p[2] & 0x0F) << 8) | p[3]);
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
            ESP_LOGI(TAG, "FT6336 up at 0x%02X (polled, INT is on TCA9554 P2)",
                     DP_TOUCH_ADDR);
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

    if (now >= next_touch_us) {
        next_touch_us = now + (int64_t)DP_TOUCH_POLL_MS * 1000;
        if (touch_poll(out)) return true;
    }
    if (now >= next_button_us) {
        next_button_us = now + (int64_t)DP_BTN_POLL_MS * 1000;
        if (button_poll(out)) return true;
    }
    return false;
}
