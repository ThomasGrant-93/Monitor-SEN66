
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"

// -----------------------------------------------------------------------------
// AXP2101 power management driver
//
// I2C address: 0x34
//
// This driver provides:
//   - Battery presence detection
//   - USB VBUS detection
//   - Charging state
//   - Battery percentage and voltage
//   - Input and battery charging current limits
//
// Power rail configuration is intentionally not exposed.
// The board firmware configures the power rails during startup.
// Changing them can disable critical peripherals such as the AMOLED.
//
// The driver manages its own I2C device handle but does not own the
// I2C master bus passed to pmu_init().
// -----------------------------------------------------------------------------

// Board-specific charging safety limits.
//
// Based on the project's 1000 mAh battery and a maximum charging rate
// of 0.5C. Adjust when the installed battery specification changes.
#ifndef PMU_MIN_CHARGE_CURRENT_MA
#define PMU_MIN_CHARGE_CURRENT_MA 100
#endif

#ifndef PMU_MAX_CHARGE_CURRENT_MA
#define PMU_MAX_CHARGE_CURRENT_MA 500
#endif

#define PMU_CACHE_MS 2000

typedef struct {
    bool present;       // Battery detected.
    bool charging;      // Battery current direction indicates charging.
    bool vbus;          // Valid external USB power detected.

    int8_t percent;     // Battery percentage, 0..100; -1 if unavailable.
    uint16_t millivolts; // Battery voltage in mV; 0 if unavailable.
} pmu_status_t;

// -----------------------------------------------------------------------------
// Lifecycle
// -----------------------------------------------------------------------------

/**
 * @brief Initialize the PMU driver.
 *
 * Registers the AXP2101 on an existing I2C master bus.
 *
 * Enables only the battery detection, battery voltage ADC and fuel gauge
 * functions required by this driver. Does not change power rail settings
 * or charging current.
 *
 * Must be called once during application initialization, before tasks
 * start using the PMU API.
 *
 * Repeated initialization replaces the previously registered device handle.
 *
 * @param bus Existing I2C master bus.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if bus is NULL.
 *         ESP_ERR_NO_MEM if mutex allocation fails.
 *         ESP_ERR_NOT_FOUND if the PMU does not respond.
 *         Other ESP-IDF error codes on initialization failure.
 */
esp_err_t pmu_init(i2c_master_bus_handle_t bus);

/**
 * @brief Release the PMU I2C device handle.
 *
 * Does not delete the shared I2C master bus.
 * Safe to call more than once.
 *
 * @return ESP_OK on success, otherwise an ESP-IDF error code.
 */
esp_err_t pmu_deinit(void);

/**
 * @brief Check whether the PMU is initialized and available.
 */
bool pmu_available(void);

// -----------------------------------------------------------------------------
// Battery status
// -----------------------------------------------------------------------------

/**
 * @brief Read the current battery and power supply status.
 *
 * Results are cached for PMU_CACHE_MS milliseconds to avoid unnecessary
 * I2C transactions.
 *
 * When a battery is present, the driver also reads its voltage and
 * percentage. If either optional measurement fails, its output remains
 * unavailable (0 mV or -1%).
 *
 * @param out Output status structure.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if out is NULL.
 *         ESP_ERR_INVALID_STATE if the PMU is not initialized.
 *         Other ESP-IDF error codes if the status registers cannot be read.
 */
esp_err_t pmu_read(pmu_status_t *out);

// -----------------------------------------------------------------------------
// Charging configuration and diagnostics
// -----------------------------------------------------------------------------

/**
 * @brief Read configured USB input and battery charging current limits.
 *
 * The values represent configured hardware limits, not instantaneous
 * measured current.
 *
 * @param input_ma USB input current limit in mA.
 * @param charge_ma Battery charging current limit in mA.
 *
 * Both output pointers are required.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if an output pointer is NULL.
 *         ESP_ERR_INVALID_RESPONSE if a reserved register code is detected.
 *         Other ESP-IDF error codes on I2C failure.
 */
esp_err_t pmu_charge_limits(
    uint16_t *input_ma,
    uint16_t *charge_ma
);

/**
 * @brief Set the battery charging current limit.
 *
 * The requested value is rounded down to the nearest supported hardware
 * step. The configured current never exceeds the requested value.
 *
 * Supported range is limited by PMU_MAX_CHARGE_CURRENT_MA.
 *
 * For the default 1000 mAh battery configuration, the maximum is 500 mA.
 *
 * Examples:
 *   250 mA -> 200 mA
 *   280 mA -> 200 mA
 *   500 mA -> 500 mA
 *   550 mA -> ESP_ERR_INVALID_ARG
 *
 * @param ma Requested charging current in mA.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if the requested value is outside
 *         the configured safety range.
 *         ESP_ERR_INVALID_STATE if the PMU is not initialized.
 *         Other ESP-IDF error codes on I2C failure.
 */
esp_err_t pmu_set_charge_current(uint16_t ma);
