/*
 * dp_board_esp32.c — shared board services for the Waveshare 3.5" module:
 * the I2C0 bus and the TCA9554PWR expander that holds the panel reset.
 *
 * Why this is its own file: both the display backend (which must pulse the
 * reset before the first SPI byte) and the input backend (touch at 0x38, PWR
 * button on P6) need the same bus, and exactly one of them may create it.
 *
 * Vendor facts implemented here, all from
 * https://github.com/waveshareteam/ESP32-S3-Touch-LCD-3.5 @ c7dc9f78:
 *   - I2C0 / SDA 8 / SCL 7 / 400 kHz / internal pull-ups:
 *     include/bsp/esp32_s3_touch_lcd_3_5.h (BSP_I2C_*) and the matching
 *     i2c_master_bus_config_t in esp32_s3_touch_lcd_3_5.cpp.
 *   - TCA9554 at 0x20: schematic U5 (A0..A2 to GND); bsp_board.cpp asks for
 *     ESP_IO_EXPANDER_I2C_TCA9554_ADDRESS_000 and probes before use.
 *   - P1 = LCD_RST, output; P6 = SYS_OUT, input: bsp_board.cpp
 *     bsp_io_expander_init().
 *   - the pulse: P1 low, 100 ms, P1 high, 100 ms (same function).
 *   - register map 0x00 input / 0x01 output / 0x03 configuration, 1 = input:
 *     examples/arduino/libraries/TCA9554/TCA9554.cpp.
 *
 * Deliberate deviation: the vendor raises P7 (PA_CTRL, speaker-amp enable) in
 * the same write that releases P1. This backend leaves P7 as the input it is
 * after power-on, because enabling the amplifier before the ES8311 exists is a
 * pop. TODO(board): drive PA_CTRL when the audio path lands —
 * bsp_board.cpp bsp_io_expander_init().
 *
 * Compiled, gate green, never run on silicon.
 */

#include <stddef.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "dp_board_esp32.h"
#include "dp_delay.h"

static const char *TAG = "dp-board";

#define EXIO_REG_INPUT   0x00
#define EXIO_REG_OUTPUT  0x01
#define EXIO_REG_CONFIG  0x03 /* 1 = input */

static i2c_master_bus_handle_t i2c_bus;
static i2c_master_dev_handle_t exio;
static bool exio_ready;
static bool exio_absent;   /* a failed probe is final: do not pay the timeout
                            * again on every poll (QEMU has no expander) */

i2c_master_bus_handle_t dp_board_i2c(void)
{
    if (i2c_bus) return i2c_bus;

    /* intr_priority 0 and trans_queue_depth 0 stay zero on purpose: IDF's
     * driver treats them as "pick a default". clk_source is NOT optional:
     * since IDF 5.5 a zero clk_source fails i2c_param_master_config with
     * "unknown clk src" (esp_clk_tree_src_get_freq_hz rejects 0; the enum
     * starts at 1). First silicon boot 2026-12-13 proved it. */
    i2c_master_bus_config_t cfg = {
        .i2c_port             = DP_I2C_PORT,
        .sda_io_num           = DP_PIN_I2C_SDA,
        .scl_io_num           = DP_PIN_I2C_SCL,
        .clk_source           = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt    = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&cfg, &i2c_bus);
    if (err != ESP_OK) {
        i2c_bus = NULL;
        ESP_LOGW(TAG, "I2C%d on SDA %d / SCL %d failed (%s) — no expander, no touch",
                 (int)DP_I2C_PORT, DP_PIN_I2C_SDA, DP_PIN_I2C_SCL, esp_err_to_name(err));
    }
    return i2c_bus;
}

static esp_err_t exio_write(uint8_t reg, uint8_t value)
{
    if (!exio) return ESP_ERR_INVALID_STATE;
    const uint8_t buf[2] = { reg, value };
    return i2c_master_transmit(exio, buf, sizeof buf, DP_I2C_TIMEOUT_MS);
}

static esp_err_t exio_read(uint8_t reg, uint8_t *value)
{
    if (!exio || !value) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(exio, &reg, 1, value, 1, DP_I2C_TIMEOUT_MS);
}

/* Read-modify-write one register: the expander's other pins belong to other
 * peripherals (camera PWDN, RTC/AXP IRQs, SD_CS) and must keep their state. */
static esp_err_t exio_update(uint8_t reg, uint8_t mask, uint8_t value)
{
    uint8_t old;
    esp_err_t err = exio_read(reg, &old);
    if (err != ESP_OK) return err;
    uint8_t next = (uint8_t)((old & (uint8_t)~mask) | (value & mask));
    if (next == old) return ESP_OK;
    return exio_write(reg, next);
}

static int expander_open(void)
{
    if (exio_ready) return 0;
    if (exio_absent) return -1;

    i2c_master_bus_handle_t bus = dp_board_i2c();
    if (!bus) return -1;

    if (!exio) {
        /* Probe first: adding a device for something that is not there makes
         * every later transaction pay the full timeout (QEMU, unpopulated
         * board, a dead expander). */
        esp_err_t err = i2c_master_probe(bus, DP_TCA9554_ADDR, DP_I2C_TIMEOUT_MS);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "no TCA9554 at 0x%02X (%s)", DP_TCA9554_ADDR, esp_err_to_name(err));
            exio_absent = true;
            return -1;
        }
        i2c_device_config_t cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address  = DP_TCA9554_ADDR,
            .scl_speed_hz    = DP_I2C_FREQ_HZ,
        };
        err = i2c_master_bus_add_device(bus, &cfg, &exio);
        if (err != ESP_OK) {
            exio = NULL;
            exio_absent = true;
            ESP_LOGW(TAG, "TCA9554 device add failed (%s)", esp_err_to_name(err));
            return -1;
        }
    }
    return 0;
}

int dp_board_expander_reset_panel(void)
{
    if (expander_open() != 0) return -1;

    const uint8_t rst = (uint8_t)(1u << DP_EXIO_LCD_RST);
    const uint8_t pwr = (uint8_t)(1u << DP_EXIO_SYS_OUT);

    /* P1 output, P6 input, everything else untouched (power-on default is
     * input, which is what the vendor ends up with too). */
    esp_err_t err = exio_update(EXIO_REG_CONFIG, (uint8_t)(rst | pwr), pwr);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "expander direction write failed (%s)", esp_err_to_name(err));
        return -1;
    }

    /* The vendor's pulse: low 100 ms, then release and wait 100 ms. LCD_RST
     * also holds the FT6336 in reset, so the touch chip only comes alive here. */
    err = exio_update(EXIO_REG_OUTPUT, rst, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "expander reset low failed (%s)", esp_err_to_name(err));
        return -1;
    }
    DP_TASK_DELAY_MS(100);   /* B3: tick-safe */
    err = exio_update(EXIO_REG_OUTPUT, rst, rst);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "expander reset high failed (%s)", esp_err_to_name(err));
        return -1;
    }
    DP_TASK_DELAY_MS(100);   /* B3: tick-safe */

    exio_ready = true;
    ESP_LOGI(TAG, "TCA9554 up; panel+touch released from reset");
    return 0;
}

int dp_board_expander_read(uint8_t *pins)
{
    if (!pins) return -1;
    if (expander_open() != 0) return -1;
    return exio_read(EXIO_REG_INPUT, pins) == ESP_OK ? 0 : -1;
}
