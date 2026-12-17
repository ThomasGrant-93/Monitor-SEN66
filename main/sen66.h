#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "air.h"

// -----------------------------------------------------------------------------
// Sensirion SEN66 I2C driver
//
// I2C address: 0x6B
// Maximum I2C frequency: 100 kHz
//
// The SEN66 shares its I2C address with the QMI8658 IMU on the board.
// Therefore, this driver creates and manages a dedicated I2C bus
// (BOARD_SEN66_I2C_PORT) using the expansion header pins.
//
// The protocol has been verified against the official Sensirion driver:
// github.com/Sensirion/raspberry-pi-i2c-sen66
// generated from model version 1.7.3.
//
// Initialize the driver before starting tasks that access the sensor.
// Complete I2C transactions are serialized internally using a mutex.
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
// Device status bits
//
// Bit definitions for sen66_read_status().
// -----------------------------------------------------------------------------

#define SEN66_ST_FAN_ERROR    (1u << 4)
#define SEN66_ST_RHT_ERROR    (1u << 6)
#define SEN66_ST_GAS_ERROR    (1u << 7)
#define SEN66_ST_CO2_2_ERROR  (1u << 9)
#define SEN66_ST_HCHO_ERROR   (1u << 10)
#define SEN66_ST_PM_ERROR     (1u << 11)
#define SEN66_ST_CO2_1_ERROR  (1u << 12)
#define SEN66_ST_FAN_WARNING  (1u << 21)

// -----------------------------------------------------------------------------
// VOC algorithm state
// -----------------------------------------------------------------------------

// Size of the VOC algorithm state in bytes.
#define SEN66_VOC_STATE_LEN 8

// -----------------------------------------------------------------------------
// Initialization and lifecycle
// -----------------------------------------------------------------------------

/**
 * @brief Initialize the I2C bus and detect the SEN66.
 *
 * Uses the default GPIO pins defined in board.h.
 *
 * When autodetect is true, scans additional candidate GPIO pairs
 * defined by BOARD_SEN66_CANDIDATES if the sensor is not found
 * on the default pins.
 *
 * The detected GPIO pair is available through sen66_pins().
 *
 * Call once during application initialization, before starting
 * tasks that access the driver.
 *
 * @param autodetect Enable scanning of alternative GPIO pairs.
 *
 * @return ESP_OK if the SEN66 was detected and initialized.
 *         ESP_ERR_NO_MEM if the driver mutex could not be created.
 *         ESP_ERR_NOT_FOUND if the sensor was not detected.
 *         Other ESP-IDF error codes on initialization failure.
 */
esp_err_t sen66_init(bool autodetect);

/**
 * @brief Deinitialize the driver and release the I2C bus.
 *
 * The driver can be initialized again using sen66_init().
 */
void sen66_deinit(void);

/**
 * @brief Get the GPIO pins currently used by the SEN66 I2C bus.
 *
 * @param sda Optional pointer to receive the SDA GPIO number.
 * @param scl Optional pointer to receive the SCL GPIO number.
 *
 * Either pointer may be NULL.
 * Returns -1 for a pin that has not been initialized.
 */
void sen66_pins(int *sda, int *scl);

/**
 * @brief Check whether the SEN66 was successfully detected.
 *
 * @return true if the sensor is present, false otherwise.
 */
bool sen66_present(void);

// -----------------------------------------------------------------------------
// Sensor configuration
// -----------------------------------------------------------------------------

/**
 * @brief Set the temperature offset.
 *
 * The offset is encoded in units of 1/200 degree Celsius.
 *
 * This command can be executed during measurement.
 *
 * @param celsius Temperature offset in degrees Celsius.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if the value is not finite or cannot
 *         be represented as a signed 16-bit protocol value.
 */
esp_err_t sen66_set_temp_offset(float celsius);

/**
 * @brief Set the sensor altitude.
 *
 * Altitude is specified in meters.
 *
 * This command must be executed while measurement is stopped.
 *
 * @param meters Sensor altitude in meters.
 *
 * @return ESP_OK on success, otherwise an ESP-IDF error code.
 */
esp_err_t sen66_set_altitude(uint16_t meters);

/**
 * @brief Enable or disable CO2 Automatic Self Calibration (ASC).
 *
 * This command must be executed while measurement is stopped.
 *
 * @param enabled true to enable ASC, false to disable it.
 *
 * @return ESP_OK on success, otherwise an ESP-IDF error code.
 */
esp_err_t sen66_set_co2_asc(bool enabled);

// -----------------------------------------------------------------------------
// VOC algorithm state
//
// The VOC index is a relative measurement. The sensor learns the ambient
// conditions over time and uses this information to calculate the index.
//
// Saving and restoring the algorithm state prevents the sensor from losing
// its accumulated learning after a power cycle.
//
// Reading the state is allowed during measurement.
// Writing the state is only supported while measurement is stopped.
// Restore the state before calling sen66_start().
// -----------------------------------------------------------------------------

/**
 * @brief Read the VOC algorithm state.
 *
 * Can be called during measurement.
 *
 * @param state Output buffer of SEN66_VOC_STATE_LEN bytes.
 *
 * @return ESP_OK on success, otherwise an ESP-IDF error code.
 */
esp_err_t sen66_get_voc_state(uint8_t state[SEN66_VOC_STATE_LEN]);

/**
 * @brief Restore the VOC algorithm state.
 *
 * Must be called while measurement is stopped.
 * The restored state takes effect when measurement starts again.
 *
 * @param state Input buffer containing SEN66_VOC_STATE_LEN bytes.
 *
 * @return ESP_OK on success, otherwise an ESP-IDF error code.
 */
esp_err_t sen66_set_voc_state(const uint8_t state[SEN66_VOC_STATE_LEN]);

// -----------------------------------------------------------------------------
// Measurement control
// -----------------------------------------------------------------------------

/**
 * @brief Start continuous measurement.
 *
 * @return ESP_OK on success, otherwise an ESP-IDF error code.
 */
esp_err_t sen66_start(void);

/**
 * @brief Stop measurement.
 *
 * The command may take approximately 1400 ms to complete.
 *
 * @return ESP_OK on success, otherwise an ESP-IDF error code.
 */
esp_err_t sen66_stop(void);

/**
 * @brief Read the latest measurement values.
 *
 * Checks the Data Ready flag before reading the measurement registers.
 * The SEN66 produces new measurement data approximately once per second.
 *
 * On success, the output sample is marked valid and its age is set to zero.
 *
 * @param out Pointer to the output air_sample_t structure.
 *
 * @return ESP_OK if new measurement data was read successfully.
 *         ESP_ERR_NOT_FINISHED if new data is not available yet.
 *         ESP_ERR_INVALID_ARG if out is NULL.
 *         Other ESP-IDF error codes on I2C or CRC failure.
 */
esp_err_t sen66_read(air_sample_t *out);

// -----------------------------------------------------------------------------
// Device information
// -----------------------------------------------------------------------------

/**
 * @brief Read the sensor serial number.
 *
 * The result is returned as a null-terminated ASCII string.
 *
 * @param buf Output character buffer.
 * @param len Size of the output buffer in bytes, including the terminator.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if the buffer is NULL or len is zero.
 *         Other ESP-IDF error codes on I2C or CRC failure.
 */
esp_err_t sen66_serial(char *buf, size_t len);

/**
 * @brief Read the sensor product name.
 *
 * The result is returned as a null-terminated ASCII string.
 *
 * @param buf Output character buffer.
 * @param len Size of the output buffer in bytes, including the terminator.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if the buffer is NULL or len is zero.
 *         Other ESP-IDF error codes on I2C or CRC failure.
 */
esp_err_t sen66_product_name(char *buf, size_t len);

/**
 * @brief Read the sensor firmware version.
 *
 * @param major Pointer to receive the major version.
 * @param minor Pointer to receive the minor version.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if either pointer is NULL.
 *         Other ESP-IDF error codes on I2C or CRC failure.
 */
esp_err_t sen66_version(uint8_t *major, uint8_t *minor);

/**
 * @brief Read the 32-bit device status register.
 *
 * Status bits are defined by the SEN66_ST_* constants.
 *
 * @param status Pointer to receive the device status.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if status is NULL.
 *         Other ESP-IDF error codes on I2C or CRC failure.
 */
esp_err_t sen66_read_status(uint32_t *status);

// -----------------------------------------------------------------------------
// Maintenance
// -----------------------------------------------------------------------------

/**
 * @brief Reset the SEN66.
 *
 * The reset command takes approximately 1200 ms to complete.
 * The sensor may need additional time before it responds to I2C commands.
 *
 * @return ESP_OK on successful command transmission.
 *         Other ESP-IDF error codes on I2C failure.
 */
esp_err_t sen66_reset(void);

/**
 * @brief Start fan cleaning.
 *
 * Available only in Idle mode (measurement stopped).
 *
 * The fan cleaning operation runs the fan at maximum speed
 * for approximately 10 seconds.
 *
 * Wait at least 10 seconds before starting a new measurement.
 * Weekly cleaning is recommended by the manufacturer.
 *
 * @return ESP_OK on successful command transmission.
 *         Other ESP-IDF error codes on I2C failure.
 */
esp_err_t sen66_fan_clean(void);

/**
 * @brief Perform forced CO2 recalibration.
 *
 * Recalibrates the CO2 sensor against a known reference concentration,
 * for example 420 ppm in fresh outdoor air.
 *
 * This command must be executed while measurement is stopped.
 *
 * @param target_ppm Known reference CO2 concentration in ppm.
 * @param correction Optional pointer to receive the applied correction.
 *
 * A correction value of 0xFFFF indicates recalibration failure.
 *
 * @return ESP_OK if recalibration succeeded.
 *         ESP_FAIL if the sensor reported recalibration failure.
 *         Other ESP-IDF error codes on I2C or CRC failure.
 */
esp_err_t sen66_forced_co2_recal(
    uint16_t target_ppm,
    uint16_t *correction
);

// -----------------------------------------------------------------------------
// Status formatting
// -----------------------------------------------------------------------------

/**
 * @brief Convert the device status bitmask into a human-readable string.
 *
 * Known status bits are converted into comma-separated error descriptions.
 * Returns "OK" if no known or unknown status bits are set.
 * Unknown bits are reported as a hexadecimal bitmask.
 *
 * The output is truncated safely when the buffer is too small.
 *
 * @param status 32-bit status returned by sen66_read_status().
 * @param buf Output character buffer.
 * @param len Size of the output buffer in bytes.
 */
void sen66_status_text(uint32_t status, char *buf, size_t len);
