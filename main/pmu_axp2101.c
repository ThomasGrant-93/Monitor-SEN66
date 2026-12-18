
#include "pmu_axp2101.h"

#include <stddef.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// -----------------------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------------------

static const char *TAG = "axp2101";

#define AXP_ADDR                  0x34

// Device status.
#define REG_STATUS1               0x00
#define REG_STATUS2               0x01
#define REG_IC_TYPE               0x03

// Charger and fuel gauge.
#define REG_INPUT_CUR_LIMIT        0x16
#define REG_MODULE_EN              0x18
#define REG_ADC_CHANNEL_CTRL       0x30
#define REG_ADC_DATA0              0x34
#define REG_BAT_DET_CTRL           0x68
#define REG_BAT_PERCENT            0xA4
#define REG_ICC_CHG_SET            0x62

// STATUS1 bits.
#define STATUS1_BAT_PRESENT        (1U << 3)
#define STATUS1_VBUS_GOOD          (1U << 5)

// STATUS2 bits.
#define STATUS2_BAT_CURRENT_MASK   (3U << 5)
#define STATUS2_BAT_CHARGING       (1U << 5)

// Enable bits.
#define BAT_DET_ENABLE             (1U << 0)
#define VBAT_ADC_ENABLE            (1U << 0)
#define FUEL_GAUGE_ENABLE          (1U << 3)

// Charging current field.
#define ICC_CHG_MASK               0x1FU

// Input current field.
#define INPUT_CUR_MASK             0x07U

#define CACHE_US                   ((int64_t)PMU_CACHE_MS * 1000)

// -----------------------------------------------------------------------------
// Internal state
// -----------------------------------------------------------------------------

static i2c_master_dev_handle_t s_dev;

static SemaphoreHandle_t s_mutex;

static pmu_status_t s_cache;
static int64_t s_cache_us;
static bool s_cache_valid;

// -----------------------------------------------------------------------------
// Mutex
// -----------------------------------------------------------------------------

// The mutex is created during pmu_init(), before application tasks
// start accessing the PMU.
static esp_err_t ensure_mutex(void)
{
    if (s_mutex != NULL) {
        return ESP_OK;
    }

    s_mutex = xSemaphoreCreateMutex();

    if (s_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create PMU mutex");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

#define PMU_LOCK()   \
    do { \
        if (s_mutex != NULL) { \
            xSemaphoreTake(s_mutex, portMAX_DELAY); \
        } \
    } while (0)

#define PMU_UNLOCK() \
    do { \
        if (s_mutex != NULL) { \
            xSemaphoreGive(s_mutex); \
        } \
    } while (0)

// -----------------------------------------------------------------------------
// I2C register access
// -----------------------------------------------------------------------------
//
// Internal helpers are called with the PMU mutex held.
// -----------------------------------------------------------------------------

static esp_err_t read_regs_locked(
    uint8_t reg,
    uint8_t *data,
    size_t len)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (data == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    return i2c_master_transmit_receive(
        s_dev,
        &reg,
        1,
        data,
        len,
        100
    );
}

static esp_err_t read_reg_locked(
    uint8_t reg,
    uint8_t *value)
{
    return read_regs_locked(reg, value, 1);
}

static esp_err_t write_reg_locked(
    uint8_t reg,
    uint8_t value)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t data[2] = {
        reg,
        value
    };

    return i2c_master_transmit(
        s_dev,
        data,
        sizeof(data),
        100
    );
}

// Read-modify-write helper. Preserves all bits outside mask.
static esp_err_t update_bits_locked(
    uint8_t reg,
    uint8_t mask,
    uint8_t value)
{
    uint8_t current;

    esp_err_t err = read_reg_locked(reg, &current);

    if (err != ESP_OK) {
        return err;
    }

    const uint8_t updated =
        (uint8_t)((current & (uint8_t)~mask) | (value & mask));

    if (updated == current) {
        return ESP_OK;
    }

    return write_reg_locked(reg, updated);
}

// Set one register bit without changing other settings.
static esp_err_t set_bit_locked(
    uint8_t reg,
    uint8_t bit)
{
    if (bit > 7) {
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t mask = (uint8_t)(1U << bit);

    return update_bits_locked(reg, mask, mask);
}

// -----------------------------------------------------------------------------
// Device lifecycle
// -----------------------------------------------------------------------------

// Remove only the PMU device handle.
// The shared I2C master bus remains owned by the application.
static esp_err_t remove_device_locked(void)
{
    if (s_dev == NULL) {
        return ESP_OK;
    }

    esp_err_t err = i2c_master_bus_rm_device(s_dev);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to remove I2C device: %s",
            esp_err_to_name(err)
        );

        return err;
    }

    s_dev = NULL;
    s_cache_valid = false;

    memset(&s_cache, 0, sizeof(s_cache));
    s_cache.percent = -1;

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Initialization
// -----------------------------------------------------------------------------

esp_err_t pmu_init(i2c_master_bus_handle_t bus)
{
    if (bus == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = ensure_mutex();

    if (err != ESP_OK) {
        return err;
    }

    PMU_LOCK();

    // Remove a previously registered device before reinitializing.
    err = remove_device_locked();

    if (err != ESP_OK) {
        PMU_UNLOCK();
        return err;
    }

    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP_ADDR,
        .scl_speed_hz = 400000,
    };

    err = i2c_master_bus_add_device(
        bus,
        &cfg,
        &s_dev
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to register PMU on I2C bus: %s",
            esp_err_to_name(err)
        );

        s_dev = NULL;
        PMU_UNLOCK();

        return err;
    }

    uint8_t chip_id = 0;

    err = read_reg_locked(REG_IC_TYPE, &chip_id);

    if (err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "PMU does not respond at I2C address 0x%02X",
            AXP_ADDR
        );

        goto fail;
    }

    ESP_LOGI(
        TAG,
        "PMU detected (IC type 0x%02X)",
        chip_id
    );

    // Enable battery detection.
    err = set_bit_locked(REG_BAT_DET_CTRL, 0);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable battery detection");
        goto fail;
    }

    // Enable battery voltage ADC measurement.
    err = set_bit_locked(REG_ADC_CHANNEL_CTRL, 0);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable battery voltage ADC");
        goto fail;
    }

    // Enable the fuel gauge.
    // REG_MODULE_EN bit 3 controls the gauge, not the watchdog.
    err = set_bit_locked(REG_MODULE_EN, 3);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable fuel gauge");
        goto fail;
    }

    s_cache_valid = false;
    s_cache_us = 0;

    PMU_UNLOCK();

    ESP_LOGI(TAG, "AXP2101 initialized");
    return ESP_OK;

fail:
    {
        const esp_err_t original_err = err;

        esp_err_t cleanup_err = remove_device_locked();

        if (cleanup_err != ESP_OK) {
            ESP_LOGE(
                TAG,
                "Failed to clean up PMU device after initialization error"
            );
        }

        PMU_UNLOCK();

        return original_err;
    }
}

// -----------------------------------------------------------------------------
// Deinitialization
// -----------------------------------------------------------------------------

esp_err_t pmu_deinit(void)
{
    if (s_mutex == NULL) {
        return ESP_OK;
    }

    PMU_LOCK();

    esp_err_t err = remove_device_locked();

    PMU_UNLOCK();

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "AXP2101 deinitialized");
    }

    return err;
}

bool pmu_available(void)
{
    PMU_LOCK();

    const bool available = s_dev != NULL;

    PMU_UNLOCK();

    return available;
}

// -----------------------------------------------------------------------------
// Battery status
// -----------------------------------------------------------------------------

// Read battery voltage from the two consecutive VBAT ADC registers.
//
// REG_ADC_DATA0:
//   bits 5:0 -> VBAT[13:8]
//
// REG_ADC_DATA0 + 1:
//   bits 7:0 -> VBAT[7:0]
//
// Resolution: 1 mV.
static esp_err_t read_battery_voltage_locked(uint16_t *millivolts)
{
    if (millivolts == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t data[2];

    esp_err_t err = read_regs_locked(
        REG_ADC_DATA0,
        data,
        sizeof(data)
    );

    if (err != ESP_OK) {
        return err;
    }

    *millivolts = (uint16_t)(
        ((uint16_t)(data[0] & 0x3F) << 8) |
        data[1]
    );

    return ESP_OK;
}

// Read the battery percentage.
// A value outside the 0..100 range is treated as unavailable.
static esp_err_t read_battery_percent_locked(int8_t *percent)
{
    if (percent == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *percent = -1;

    uint8_t value;

    esp_err_t err = read_reg_locked(
        REG_BAT_PERCENT,
        &value
    );

    if (err != ESP_OK) {
        return err;
    }

    if (value <= 100) {
        *percent = (int8_t)value;
    }

    return ESP_OK;
}

static esp_err_t pmu_read_locked(pmu_status_t *out)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const int64_t now = esp_timer_get_time();

    // Return the cached status when it is still fresh.
    if (s_cache_valid &&
        now >= s_cache_us &&
        (now - s_cache_us) < CACHE_US) {

        *out = s_cache;
        return ESP_OK;
    }

    uint8_t status1;
    uint8_t status2;

    esp_err_t err = read_reg_locked(
        REG_STATUS1,
        &status1
    );

    if (err != ESP_OK) {
        return err;
    }

    err = read_reg_locked(
        REG_STATUS2,
        &status2
    );

    if (err != ESP_OK) {
        return err;
    }

    pmu_status_t status = {
        .present = (status1 & STATUS1_BAT_PRESENT) != 0,
        .charging =
            (status2 & STATUS2_BAT_CURRENT_MASK) ==
            STATUS2_BAT_CHARGING,
        .vbus = (status1 & STATUS1_VBUS_GOOD) != 0,
        .percent = -1,
        .millivolts = 0,
    };

    // Optional battery measurements are read only when a battery exists.
    // Failure to read these does not invalidate the basic power status.
    if (status.present) {
        esp_err_t percent_err =
            read_battery_percent_locked(&status.percent);

        if (percent_err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Failed to read battery percentage: %s",
                esp_err_to_name(percent_err)
            );
        }

        esp_err_t voltage_err =
            read_battery_voltage_locked(&status.millivolts);

        if (voltage_err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Failed to read battery voltage: %s",
                esp_err_to_name(voltage_err)
            );

            status.millivolts = 0;
        }
    }

    // Cache only a successfully collected basic status.
    s_cache = status;
    s_cache_us = now;
    s_cache_valid = true;

    *out = status;

    return ESP_OK;
}

esp_err_t pmu_read(pmu_status_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    PMU_LOCK();

    esp_err_t err = pmu_read_locked(out);

    PMU_UNLOCK();

    return err;
}

// -----------------------------------------------------------------------------
// Charging current tables
// -----------------------------------------------------------------------------

// Input current limit register REG_INPUT_CUR_LIMIT (0x16).
//
// Codes 6 and 7 are reserved.
static const uint16_t INPUT_CURRENT_TABLE[] = {
    100,
    500,
    900,
    1000,
    1500,
    2000,
};

// Battery charging current register REG_ICC_CHG_SET (0x62).
//
// Codes 0..3 are reserved / unsupported.
static const uint16_t CHARGE_CURRENT_TABLE[] = {
    0,      // 0
    0,      // 1
    0,      // 2
    0,      // 3
    100,    // 4
    125,    // 5
    150,    // 6
    175,    // 7
    200,    // 8
    300,    // 9
    400,    // 10
    500,    // 11
    600,    // 12
    700,    // 13
    800,    // 14
    900,    // 15
    1000,   // 16
};

// -----------------------------------------------------------------------------
// Charging diagnostics
// -----------------------------------------------------------------------------

static esp_err_t pmu_charge_limits_locked(
    uint16_t *input_ma,
    uint16_t *charge_ma)
{
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t value;

    // Read the USB input current limit.
    esp_err_t err = read_reg_locked(
        REG_INPUT_CUR_LIMIT,
        &value
    );

    if (err != ESP_OK) {
        return err;
    }

    const uint8_t input_code =
        value & INPUT_CUR_MASK;

    if (input_code >=
        sizeof(INPUT_CURRENT_TABLE) / sizeof(INPUT_CURRENT_TABLE[0])) {

        ESP_LOGW(
            TAG,
            "Reserved input current limit code: %u",
            input_code
        );

        return ESP_ERR_INVALID_RESPONSE;
    }

    const uint16_t input_current =
        INPUT_CURRENT_TABLE[input_code];

    // Read the battery charging current.
    err = read_reg_locked(
        REG_ICC_CHG_SET,
        &value
    );

    if (err != ESP_OK) {
        return err;
    }

    const uint8_t charge_code =
        value & ICC_CHG_MASK;

    if (charge_code >=
        sizeof(CHARGE_CURRENT_TABLE) / sizeof(CHARGE_CURRENT_TABLE[0]) ||
        CHARGE_CURRENT_TABLE[charge_code] == 0) {

        ESP_LOGW(
            TAG,
            "Reserved charging current code: %u",
            charge_code
        );

        return ESP_ERR_INVALID_RESPONSE;
    }

    *input_ma = input_current;
    *charge_ma = CHARGE_CURRENT_TABLE[charge_code];

    return ESP_OK;
}

esp_err_t pmu_charge_limits(
    uint16_t *input_ma,
    uint16_t *charge_ma)
{
    if (input_ma == NULL || charge_ma == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    PMU_LOCK();

    esp_err_t err = pmu_charge_limits_locked(
        input_ma,
        charge_ma
    );

    PMU_UNLOCK();

    return err;
}

// -----------------------------------------------------------------------------
// Charging current configuration
// -----------------------------------------------------------------------------

esp_err_t pmu_set_charge_current(uint16_t ma)
{
    // Reject requests outside the board's configured safety limits.
    if (ma < PMU_MIN_CHARGE_CURRENT_MA ||
        ma > PMU_MAX_CHARGE_CURRENT_MA) {

        ESP_LOGW(
            TAG,
            "Requested charging current %u mA is outside allowed range %u..%u mA",
            ma,
            PMU_MIN_CHARGE_CURRENT_MA,
            PMU_MAX_CHARGE_CURRENT_MA
        );

        return ESP_ERR_INVALID_ARG;
    }

    // Supported charging current steps.
    // Sorted in ascending order.
    static const struct {
        uint8_t code;
        uint16_t ma;
    } table[] = {
        {4, 100},
        {5, 125},
        {6, 150},
        {7, 175},
        {8, 200},
        {9, 300},
        {10, 400},
        {11, 500},
    };

    // Select the highest supported value not exceeding the request.
    uint8_t selected_code = 0;
    uint16_t selected_ma = 0;

    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (table[i].ma > ma) {
            break;
        }

        selected_code = table[i].code;
        selected_ma = table[i].ma;
    }

    if (selected_code == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    PMU_LOCK();

    if (s_dev == NULL) {
        PMU_UNLOCK();
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t current;

    esp_err_t err = read_reg_locked(
        REG_ICC_CHG_SET,
        &current
    );

    if (err != ESP_OK) {
        PMU_UNLOCK();
        return err;
    }

    // Preserve bits outside the charging current field.
    const uint8_t updated = (uint8_t)(
        (current & (uint8_t)~ICC_CHG_MASK) |
        selected_code
    );

    if (updated != current) {
        err = write_reg_locked(
            REG_ICC_CHG_SET,
            updated
        );

        if (err != ESP_OK) {
            PMU_UNLOCK();
            return err;
        }
    }

    // Force the next status request to refresh its cache.
    s_cache_valid = false;

    PMU_UNLOCK();

    ESP_LOGI(
        TAG,
        "Battery charging current set to %u mA (requested %u mA)",
        selected_ma,
        ma
    );

    return ESP_OK;
}
