/*
 * dp_board_esp32.h — the bits of the Waveshare ESP32-S3-Touch-LCD-3.5 board
 * that more than one HAL backend needs: the shared I2C bus and the TCA9554PWR
 * IO expander that owns the panel reset line.
 *
 * Everything here mirrors the vendor BSP at
 * https://github.com/waveshareteam/ESP32-S3-Touch-LCD-3.5 @ c7dc9f78, chiefly
 * examples/factory/components/esp32_s3_touch_lcd_3_5/{bsp_board.cpp,
 * include/bsp/esp32_s3_touch_lcd_3_5.h} and the schematic PDF the wiki links
 * (U5 net list: EXIO1 = LCD_RST, EXIO2 = TP_INT, EXIO6 = SYS_OUT,
 * EXIO7 = PA_CTRL). dumbphone/docs/board-bringup.md is the long version.
 *
 * Compiled, gate green, never run on silicon.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One shared bus on the board: expander, PMU, RTC, IMU, touch, codec, SCCB.
 * SDA/SCL and the 400 kHz rate are the vendor's BSP_I2C_* constants. */
#define DP_I2C_PORT       I2C_NUM_0
#define DP_PIN_I2C_SDA    8
#define DP_PIN_I2C_SCL    7
#define DP_I2C_FREQ_HZ    400000
#define DP_I2C_TIMEOUT_MS 100

/* TCA9554 address: A0..A2 tied to GND on the schematic, so 0x20 — the same
 * value as esp_io_expander's ESP_IO_EXPANDER_I2C_TCA9554_ADDRESS_000. */
#define DP_TCA9554_ADDR 0x20

/* Expander pin → net (schematic net list). Only P1/P6 are driven or read here;
 * the rest are named so the table in the doc and this file agree. */
#define DP_EXIO_CAM_PWDN 0
#define DP_EXIO_LCD_RST  1 /* output: panel reset, and the FT6336's reset */
#define DP_EXIO_TP_INT   2 /* input: touch INT (vendor never reads it) */
#define DP_EXIO_SD_CS    3 /* unowned */
#define DP_EXIO_RTC_INT  4
#define DP_EXIO_AXP_IRQ  5
#define DP_EXIO_SYS_OUT  6 /* input: PWR button, high = pressed */
#define DP_EXIO_PA_CTRL  7 /* output: speaker-amp enable (not driven here) */

/* The shared bus, created on first use. NULL when the bus cannot be brought
 * up (a target without I2C — QEMU — must not stop here). */
i2c_master_bus_handle_t dp_board_i2c(void);

/* Configure the expander and pulse the panel reset: P1 low for 100 ms, then
 * high, exactly as bsp_board.cpp's bsp_io_expander_init() does (P7 is left
 * alone on purpose — see docs/board-bringup.md §3.1). 0 on success. */
int dp_board_expander_reset_panel(void);

/* Read the expander input register (bit n = pin n). 0 on success. */
int dp_board_expander_read(uint8_t *pins);

#ifdef __cplusplus
}
#endif
