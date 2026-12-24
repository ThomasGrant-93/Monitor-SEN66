#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define SETTINGS_PAGES 6

typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];

    char mqtt_uri[96];
    char mqtt_user[33];
    char mqtt_pass[65];
    char mqtt_prefix[32];

    char device_name[32];
    char tz[48];
    char ntp[64];

    uint8_t brightness;
    uint8_t night_brightness;

    uint16_t screen_timeout_s;
    uint16_t page_dwell_s;

    uint8_t pages_mask; // bit i = page i visible, in the CURRENT layout
    uint16_t chart_span_min;

    int16_t temp_offset_dc;
    uint16_t altitude_m;

    bool co2_asc;

    bool alarm_enabled;
    uint16_t alarm_co2_ppm;
    uint16_t alarm_clear_ppm;
    uint8_t alarm_volume;

    uint32_t last_fan_clean;

    char lang[4];

    int16_t noise_offset_db;

    /*
     * AMOLED care ("Balanced" profile).
     *
     * These fields were appended after noise_offset_db, so the NVS blob keeps
     * loading into older installations: the loader starts from the defaults
     * and only requires the blob to cover up to pages_mask. `night_brightness`
     * stays where it is (removing it would move every offset after it) and is
     * read only once, to derive dim_brightness_percent from the old absolute
     * dim level.
     */
    bool oled_care_enabled;
    uint16_t pixel_shift_interval_s;
    uint8_t dim_brightness_percent;
} settings_t;


/*
 * Initialize settings with their default values.
 * Passing NULL is allowed.
 */
void settings_defaults(settings_t *settings);


/*
 * Validate a POSIX TZ string.
 *
 * Accepts the strings already used by the project and valid POSIX variants
 * without control characters.
 */
bool settings_timezone_valid(const char *tz);


/*
 * Apply the TZ to the current process.
 *
 * Only affects the local representation of time; it does not touch the RTC
 * or UTC.
 */
esp_err_t settings_apply_timezone(const char *tz);


/*
 * Load settings from NVS.
 *
 * When there is no saved configuration it returns ESP_OK and leaves the
 * default values in place.
 *
 * On a corrupted or unsupported configuration version it returns an error
 * without erasing NVS.
 */
esp_err_t settings_load(void);


/*
 * Save the current settings to NVS.
 */
esp_err_t settings_save(void);


/*
 * Get a pointer to the global settings structure.
 *
 * Kept for backward compatibility.
 * It does not provide synchronization when fields are modified directly.
 */
settings_t *settings_get(void);


/*
 * Get a consistent copy of the settings.
 */
esp_err_t settings_snapshot(settings_t *out);


/*
 * Replace the global settings structure.
 *
 * Changes are kept in RAM.
 * To write them to flash you must call settings_save().
 */
esp_err_t settings_set(const settings_t *settings);


/*
 * Save the VOC algorithm state to NVS.
 */
esp_err_t settings_save_voc_state(const void *state, size_t len);


/*
 * Load the VOC algorithm state from NVS.
 *
 * The size of the loaded state must match len.
 */
esp_err_t settings_load_voc_state(void *state, size_t len);


/*
 * Check whether a page is visible.
 *
 * `pages_mask` is always in the CURRENT page layout, in RAM: settings_load()
 * translates the stored (legacy) bits with cfg_page_mask_decode() and
 * settings_save() translates them back with cfg_page_mask_encode(), so every
 * caller here, the web panel and the backup file all speak the same layout.
 * See cfg_compat.h for the mapping and why it is not a schema bump.
 */
static inline bool settings_page_visible(
    const settings_t *settings,
    int page
) {
    if (settings == NULL || page < 0 || page >= SETTINGS_PAGES) {
        return false;
    }

    return (settings->pages_mask & (uint8_t) (1U << page)) != 0U;
}
