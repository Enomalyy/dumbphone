/*
 * hal_input_esp32.c — the S3 input backend (hal/hal_input.h).
 *
 * The mechanism is complete; the map is not. Two sources:
 *
 *   - The T9 keypad: one input GPIO per key, edge-detected into KEY_DOWN /
 *     KEY_UP through the same non-blocking poll the host pump uses. Issue #17
 *     puts the physical keypad's GPIO map out of scope, so every entry below is
 *     unassigned (-1) — a key with no pin can never produce an event, and the
 *     day a real board arrives the table is the only thing that changes.
 *   - The GT911 touch panel over I2C: no device backend yet, so poll() never
 *     reports a touch. The host build gets its touches from SDL events.
 *
 * Nothing here touches LVGL: events reach the UI through hal_input_poll(), the
 * single input path (ui_input.c drains it on the UI task).
 */

#include <stddef.h>

#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"

#include "hal/hal_input.h"

static const char *TAG = "dp-input";

typedef struct {
    hal_key_t key;
    int       gpio;   /* -1 = no pin assigned (issue #17: the map is out of scope) */
} keypad_pin_t;

/* One row per key in hal_key_t order, so the table cannot drift from the enum. */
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

/* Last observed level per key: the edge detector's memory. Active-low keys read
 * low when pressed, so a falling edge is a key-down. */
static int g_last[ sizeof g_keypad / sizeof g_keypad[0] ];
static bool keypad_ready;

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
    return 0;
}

bool hal_input_poll(hal_input_event_t *out)
{
    if (!out || !keypad_ready) return false;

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
