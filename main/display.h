#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "lvgl.h"

/**
 * @brief Initialize the AMOLED CO5300, the CST9217 touch controller and the
 *        LVGL port.
 *
 * Idempotent: calling it again after a successful initialization returns
 * ESP_OK.
 *
 * On error the created resources are rolled back.
 */
esp_err_t display_init(void);

/**
 * @brief Return the LVGL display handle.
 *
 * Returns NULL until initialization has succeeded.
 */
lv_display_t *display_get(void);

/**
 * @brief Return the board's shared I2C bus.
 *
 * Used by the RTC, IMU, PMU and audio codec.
 * The SEN66 is attached to a separate bus.
 *
 * The bus is owned by the display module and lives until the device is
 * powered off.
 */
i2c_master_bus_handle_t display_i2c_bus(void);

/**
 * @brief Control the AMOLED brightness.
 *
 * level == 0 fully turns off the image output (DCS Display OFF).
 * level > 0 brings the panel out of sleep, turns the display on and sets the
 * brightness with command 0x51.
 *
 * Calling it with a non-zero level on a sleeping panel performs Sleep OUT +
 * delay + Display ON by itself, so a separate "wake up" is not needed.
 */
void display_set_brightness(uint8_t level);

/**
 * @brief Put the panel into the deepest safe sleep state.
 *
 * sleep == true: DCS Display OFF (0x28), then DCS Sleep IN (0x10).
 * The panel stops outputting an image and its controller goes to sleep.
 * The panel's own power is NOT removed: this is a state deeper than DISPOFF,
 * but it is not the same as switching off the rail on the AXP2101.
 *
 * sleep == false: DCS Sleep OUT (0x11), delay and Display ON.
 *
 * The GRAM contents are not considered valid after sleep: the caller must
 * redraw the whole screen.
 */
void display_set_sleep(bool sleep);

/**
 * @brief Whether the touch controller was created successfully.
 *
 * Independent of the panel itself: the CST9217 touch driver is created
 * alongside the CO5300, but a touch that failed to initialize must not mark
 * the display as broken. A single pointer read, safe from any task.
 */
bool display_touch_available(void);
