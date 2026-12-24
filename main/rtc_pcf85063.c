#include "rtc_pcf85063.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

// -----------------------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------------------

static const char *TAG = "pcf85063";

#define PCF85063_ADDR           0x51
#define PCF85063_I2C_FREQ_HZ    100000

#define REG_CONTROL1            0x00
#define REG_SECONDS             0x04

#define CONTROL1_12_24          (1U << 1)

#define SECONDS_OS_FLAG         0x80

#define YEAR_BASE               2000
#define YEAR_MIN_TM             100
#define YEAR_MAX_TM             199

#define TIME_REG_COUNT          7

// -----------------------------------------------------------------------------
// Internal state
// -----------------------------------------------------------------------------

static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t s_mutex;

// -----------------------------------------------------------------------------
// Mutex
// -----------------------------------------------------------------------------

// Initialize the mutex before tasks start using the RTC.
static esp_err_t ensure_mutex(void) {
    if (s_mutex != NULL) {
        return ESP_OK;
    }

    s_mutex = xSemaphoreCreateMutex();

    if (s_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create RTC mutex");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

#define RTC_LOCK() \
    do { \
        if (s_mutex != NULL) { \
            xSemaphoreTake(s_mutex, portMAX_DELAY); \
        } \
    } while (0)

#define RTC_UNLOCK() \
    do { \
        if (s_mutex != NULL) { \
            xSemaphoreGive(s_mutex); \
        } \
    } while (0)

// -----------------------------------------------------------------------------
// I2C register access
// -----------------------------------------------------------------------------
//
// Internal helpers are called while holding the RTC mutex.
// -----------------------------------------------------------------------------

static esp_err_t read_regs_locked(
    uint8_t reg,
    uint8_t *data,
    size_t len) {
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
    uint8_t *value) {
    return read_regs_locked(reg, value, 1);
}

static esp_err_t write_reg_locked(
    uint8_t reg,
    uint8_t value) {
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

// -----------------------------------------------------------------------------
// BCD conversion
// -----------------------------------------------------------------------------

// Decode a BCD value and verify that both nibbles and the resulting
// decimal number are valid.
static bool bcd_to_dec(
    uint8_t raw,
    uint8_t mask,
    uint8_t max_value,
    uint8_t *out) {
    if (out == NULL) {
        return false;
    }

    const uint8_t value = raw & mask;

    const uint8_t tens = (value >> 4) & 0x0F;
    const uint8_t units = value & 0x0F;

    if (tens > 9 || units > 9) {
        return false;
    }

    const uint8_t decoded = (uint8_t) (tens * 10 + units);

    if (decoded > max_value) {
        return false;
    }

    *out = decoded;

    return true;
}

// Encode a decimal value into BCD.
static uint8_t dec_to_bcd(uint8_t value) {
    return (uint8_t) (
        ((value / 10) << 4) |
        (value % 10)
    );
}

// -----------------------------------------------------------------------------
// Calendar validation
// -----------------------------------------------------------------------------

static bool is_leap_year(int year) {
    return (year % 4) == 0;
}

static uint8_t days_in_month(int year, int month) {
    static const uint8_t month_days[] = {
        31, 28, 31, 30, 31, 30,
        31, 31, 30, 31, 30, 31
    };

    if (month < 0 || month >= 12) {
        return 0;
    }

    if (month == 1 && is_leap_year(year)) {
        return 29;
    }

    return month_days[month];
}

// Calculate the weekday using the Gregorian calendar.
//
// Result follows struct tm convention:
//   0 = Sunday
//   1 = Monday
//   ...
//   6 = Saturday
//
// The RTC uses the same weekday assignments.
static uint8_t calculate_weekday(
    int year,
    int month,
    int day) {
    static const int offsets[] = {
        0, 3, 2, 5, 0, 3,
        5, 1, 4, 6, 2, 4
    };

    if (month < 2) {
        year--;
    }

    return (uint8_t) (
        (year +
         year / 4 -
         year / 100 +
         year / 400 +
         offsets[month] +
         day) % 7
    );
}

static uint16_t calculate_yday(
    int year,
    int month,
    int day) {
    uint16_t result = 0;

    for (int i = 0; i < month; i++) {
        result += days_in_month(year, i);
    }

    result += (uint16_t) (day - 1);

    return result;
}

// Validate the input struct tm.
// Supported years are 2000..2099.
static bool validate_time(const struct tm *t) {
    if (t == NULL) {
        return false;
    }

    if (t->tm_year < YEAR_MIN_TM ||
        t->tm_year > YEAR_MAX_TM) {
        return false;
    }

    if (t->tm_mon < 0 || t->tm_mon > 11) {
        return false;
    }

    if (t->tm_sec < 0 || t->tm_sec > 59) {
        return false;
    }

    if (t->tm_min < 0 || t->tm_min > 59) {
        return false;
    }

    if (t->tm_hour < 0 || t->tm_hour > 23) {
        return false;
    }

    const int year = t->tm_year + 1900;

    const uint8_t max_day = days_in_month(
        year,
        t->tm_mon
    );

    if (t->tm_mday < 1 || t->tm_mday > max_day) {
        return false;
    }

    return true;
}

// -----------------------------------------------------------------------------
// Device lifecycle
// -----------------------------------------------------------------------------

static esp_err_t remove_device_locked(void) {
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

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Initialization
// -----------------------------------------------------------------------------

esp_err_t rtc_pcf85063_init(i2c_master_bus_handle_t bus) {
    if (bus == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = ensure_mutex();

    if (err != ESP_OK) {
        return err;
    }

    RTC_LOCK();

    // Remove a previously registered device before reinitialization.
    err = remove_device_locked();

    if (err != ESP_OK) {
        RTC_UNLOCK();
        return err;
    }

    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PCF85063_ADDR,
        .scl_speed_hz = PCF85063_I2C_FREQ_HZ,
    };

    err = i2c_master_bus_add_device(
        bus,
        &cfg,
        &s_dev
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to register RTC on I2C bus: %s",
            esp_err_to_name(err)
        );

        s_dev = NULL;
        RTC_UNLOCK();

        return err;
    }

    // Explicitly configure 24-hour mode.
    // Preserve all other Control_1 bits, including STOP and CAP_SEL.
    uint8_t control1;

    err = read_reg_locked(
        REG_CONTROL1,
        &control1
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to read Control_1: %s",
            esp_err_to_name(err)
        );

        goto fail;
    }

    const uint8_t updated_control1 =
            control1 & (uint8_t) ~CONTROL1_12_24;

    if (updated_control1 != control1) {
        err = write_reg_locked(
            REG_CONTROL1,
            updated_control1
        );

        if (err != ESP_OK) {
            ESP_LOGE(
                TAG,
                "Failed to configure 24-hour mode: %s",
                esp_err_to_name(err)
            );

            goto fail;
        }
    }

    RTC_UNLOCK();

    ESP_LOGI(
        TAG,
        "PCF85063 initialized (I2C 0x%02X, 24-hour mode)",
        PCF85063_ADDR
    );

    return ESP_OK;

fail: {
        const esp_err_t original_err = err;

        esp_err_t cleanup_err = remove_device_locked();

        if (cleanup_err != ESP_OK) {
            ESP_LOGE(TAG, "RTC device cleanup failed");
        }

        RTC_UNLOCK();

        return original_err;
    }
}

// -----------------------------------------------------------------------------
// Deinitialization
// -----------------------------------------------------------------------------

esp_err_t rtc_pcf85063_deinit(void) {
    if (s_mutex == NULL) {
        return ESP_OK;
    }

    RTC_LOCK();

    esp_err_t err = remove_device_locked();

    RTC_UNLOCK();

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "PCF85063 deinitialized");
    }

    return err;
}

bool rtc_pcf85063_available(void) {
    return s_dev != NULL;
}

// -----------------------------------------------------------------------------
// Read calendar
// -----------------------------------------------------------------------------

esp_err_t rtc_pcf85063_get(struct tm *out) {
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out, 0, sizeof(*out));

    RTC_LOCK();

    if (s_dev == NULL) {
        RTC_UNLOCK();
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t data[TIME_REG_COUNT];

    // Read all time and date registers in one I2C transaction.
    esp_err_t err = read_regs_locked(
        REG_SECONDS,
        data,
        sizeof(data)
    );

    if (err != ESP_OK) {
        RTC_UNLOCK();
        ESP_LOGE(TAG, "Failed to read RTC calendar: %s",
                 esp_err_to_name(err));
        return err;
    }

    RTC_UNLOCK();

    // The OS flag indicates that clock integrity is not guaranteed.
    if (data[0] & SECONDS_OS_FLAG) {
        ESP_LOGW(TAG, "RTC oscillator-stop flag is set; time is invalid");
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t second;
    uint8_t minute;
    uint8_t hour;
    uint8_t day;
    uint8_t weekday;
    uint8_t month;
    uint8_t year;

    const bool valid =
            bcd_to_dec(data[0], 0x7F, 59, &second) &&
            bcd_to_dec(data[1], 0x7F, 59, &minute) &&
            bcd_to_dec(data[2], 0x3F, 23, &hour) &&
            bcd_to_dec(data[3], 0x3F, 31, &day) &&
            (data[4] & 0x07) <= 6 &&
            bcd_to_dec(data[5], 0x1F, 12, &month) &&
            bcd_to_dec(data[6], 0xFF, 99, &year);

    if (!valid || day == 0 || month == 0) {
        ESP_LOGE(TAG, "RTC returned invalid BCD calendar data");
        return ESP_ERR_INVALID_RESPONSE;
    }

    const int full_year = YEAR_BASE + year;
    const int tm_month = month - 1;

    // Verify the day exists in the specified month.
    if (day > days_in_month(full_year, tm_month)) {
        ESP_LOGE(TAG, "RTC returned an invalid calendar date");
        return ESP_ERR_INVALID_RESPONSE;
    }

    struct tm result = {
        .tm_sec = second,
        .tm_min = minute,
        .tm_hour = hour,
        .tm_mday = day,
        .tm_wday = weekday = data[4] & 0x07,
        .tm_mon = tm_month,
        .tm_year = full_year - 1900,
        .tm_yday = calculate_yday(
            full_year,
            tm_month,
            day
        ),
        .tm_isdst = -1,
    };

    *out = result;

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Set calendar
// -----------------------------------------------------------------------------

esp_err_t rtc_pcf85063_set(const struct tm *t) {
    if (!validate_time(t)) {
        ESP_LOGW(TAG, "Rejected invalid date or time");
        return ESP_ERR_INVALID_ARG;
    }

    const int year = t->tm_year + 1900;

    // Calculate the weekday instead of trusting caller-provided tm_wday.
    const uint8_t weekday = calculate_weekday(
        year,
        t->tm_mon,
        t->tm_mday
    );

    const uint8_t data[8] = {
        REG_SECONDS,

        // OS = 0: request clearing the oscillator-stop flag.
        dec_to_bcd((uint8_t) t->tm_sec),

        dec_to_bcd((uint8_t) t->tm_min),
        dec_to_bcd((uint8_t) t->tm_hour),
        dec_to_bcd((uint8_t) t->tm_mday),

        weekday,

        dec_to_bcd((uint8_t) (t->tm_mon + 1)),
        dec_to_bcd((uint8_t) (year - YEAR_BASE)),
    };

    RTC_LOCK();

    if (s_dev == NULL) {
        RTC_UNLOCK();
        return ESP_ERR_INVALID_STATE;
    }

    // Write all time and date registers in one I2C transaction.
    // The RTC freezes its calendar counters during this access.
    esp_err_t err = i2c_master_transmit(
        s_dev,
        data,
        sizeof(data),
        100
    );

    RTC_UNLOCK();

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to set RTC calendar: %s",
            esp_err_to_name(err)
        );

        return err;
    }

    ESP_LOGI(
        TAG,
        "RTC time set to %04d-%02d-%02d %02d:%02d:%02d",
        year,
        t->tm_mon + 1,
        t->tm_mday,
        t->tm_hour,
        t->tm_min,
        t->tm_sec
    );

    return ESP_OK;
}
