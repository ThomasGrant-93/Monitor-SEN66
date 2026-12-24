#pragma once

#include <time.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

// -----------------------------------------------------------------------------
// PCF85063 RTC driver
//
// I2C address: 0x51
// I2C frequency: 100 kHz
//
// Time convention:
//   The RTC stores local time, not UTC.
//
// The driver uses 24-hour mode and supports years 2000..2099.
// Daylight saving time and timezone conversion are handled by the application.
//
// The driver manages its own I2C device handle but does not own the
// I2C master bus passed to rtc_pcf85063_init().
// -----------------------------------------------------------------------------

/**
 * @brief Initialize the RTC driver.
 *
 * Registers the PCF85063 on an existing I2C master bus.
 * Configures the RTC to use 24-hour mode while preserving other
 * Control_1 register settings.
 *
 * Must be called before tasks start accessing the RTC.
 *
 * @param bus Existing I2C master bus.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if bus is NULL.
 *         ESP_ERR_NO_MEM if the mutex cannot be created.
 *         Other ESP-IDF error codes on I2C failure.
 */
esp_err_t rtc_pcf85063_init(i2c_master_bus_handle_t bus);

/**
 * @brief Release the RTC I2C device handle.
 *
 * Does not delete the shared I2C master bus.
 * Safe to call more than once.
 */
esp_err_t rtc_pcf85063_deinit(void);

/**
 * @brief Whether the RTC is registered and usable.
 *
 * A single pointer read: true only after a successful rtc_pcf85063_init()
 * that has not been undone by deinit() or by a failed configuration. Used by
 * the diagnostics; a missing RTC is never an error, only an unavailable
 * subsystem.
 */
bool rtc_pcf85063_available(void);

/**
 * @brief Read the current local date and time.
 *
 * The RTC oscillator-stop (OS) flag is checked before returning the time.
 *
 * @param out Output struct tm.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if out is NULL.
 *         ESP_ERR_INVALID_STATE if the oscillator-stop flag is set
 *         or the driver is not initialized.
 *         ESP_ERR_INVALID_RESPONSE if the calendar data is invalid.
 *         Other ESP-IDF error codes on I2C failure.
 */
esp_err_t rtc_pcf85063_get(struct tm *out);

/**
 * @brief Set the local date and time.
 *
 * Supports years 2000..2099.
 *
 * The weekday is calculated from the calendar date. The tm_wday
 * field supplied by the caller is ignored.
 *
 * Writing the seconds register with OS = 0 clears the oscillator-stop
 * flag when the oscillator is stable.
 *
 * @param t Input date and time.
 *
 * @return ESP_OK on successful write.
 *         ESP_ERR_INVALID_ARG if the date or time is invalid.
 *         ESP_ERR_INVALID_STATE if the driver is not initialized.
 *         Other ESP-IDF error codes on I2C failure.
 */
esp_err_t rtc_pcf85063_set(const struct tm *t);
