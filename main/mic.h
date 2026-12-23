#pragma once

#include <stdbool.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

/**
 * @brief Initializes ES7210 and starts microphone measurement.
 *
 * The shared I2S clock core must already be running (sound_init() creates the
 * TX/RX channels; sound_clocks_ready() reports whether TX is enabled and
 * therefore generating MCLK). The ES8311 output codec is explicitly NOT
 * required: microphone capture works even when audio output has failed.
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
 * Returns NAN until the first complete measurement window is available, and
 * again when the I2S RX path stops delivering windows, so a frozen level is
 * never presented as a live reading.
 */
float mic_level_dbfs(void);

/**
 * @brief Returns the peak level of the last measurement window in dBFS.
 *
 * Returns NAN until the first complete measurement window is available, and
 * again when the I2S RX path stops delivering windows.
 */
float mic_peak_dbfs(void);

/**
 * @brief Returns a short diagnostic status string.
 *
 * Before initialization this contains the last initialization error.
 * After initialization it includes successful read and error counters.
 */
const char *mic_status(void);
