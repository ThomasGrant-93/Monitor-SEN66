
#pragma once

#include <stdbool.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

/**
 * @brief Initializes ES7210 and starts microphone measurement.
 *
 * sound_init() must be called first. It creates the shared I2S TX/RX
 * channels and starts the clocks.
 *
 * This module owns only the ES7210 I2C device handle.
 * The RX I2S channel remains owned by sound.c.
 */
esp_err_t mic_init(i2c_master_bus_handle_t bus);

/**
 * @brief Returns true after successful codec and task initialization.
 */
bool mic_available(void);

/**
 * @brief Returns the RMS level of the last measurement window in dBFS.
 *
 * Returns NAN until the first complete measurement window is available.
 */
float mic_level_dbfs(void);

/**
 * @brief Returns the peak level of the last measurement window in dBFS.
 *
 * Returns NAN until the first complete measurement window is available.
 */
float mic_peak_dbfs(void);

/**
 * @brief Returns a short diagnostic status string.
 *
 * Before initialization this contains the last initialization error.
 * After initialization it includes successful read and error counters.
 */
const char *mic_status(void);
