#include "settings.h"

#include <ctype.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "oled_care.h"
#include "cfg_compat.h"
#include "fw_meta.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/portmacro.h"


#define NVS_NS              "sen66"

#define NVS_KEY             "cfg"
#define NVS_KEY_VERSION     "ver"
#define NVS_KEY_VOC         "voc"

#define CFG_VERSION         1U

/*
 * The schema this firmware reads and writes is one number, stated once: the OTA
 * path compares a candidate's reported schema (FW_CONFIG_SCHEMA, from fw_meta.h)
 * against it, and settings_load() compares it against what is in NVS. If the two
 * ever disagree the update acceptance would be lying, so it does not compile.
 */
_Static_assert(CFG_VERSION == FW_CONFIG_SCHEMA,
               "CFG_VERSION and FW_CONFIG_SCHEMA must be the same number");

/*
 * The mask translation in cfg_compat.c is written against CFG_PAGE_COUNT bits.
 * If the page count ever changes again, both would have to change together.
 */
_Static_assert(SETTINGS_PAGES == CFG_PAGE_COUNT,
               "the page count and the page mask translation must agree");

#define PAGE_MASK_ALL       ((uint8_t)((1U << SETTINGS_PAGES) - 1U))

#define SETTINGS_TZ_DEFAULT \
    "CET-1CEST,M3.5.0,M10.5.0/3"

#define SETTINGS_MIN_BLOB_SIZE \
    (offsetof(settings_t, pages_mask) + sizeof(((settings_t *)0)->pages_mask))

/*
 * Size of the settings blob written before AMOLED care existed. A blob at most
 * this long carries no care fields, so the dim percentage has to be derived
 * from the absolute night brightness it does carry.
 */
#define SETTINGS_OLED_CARE_OFFSET offsetof(settings_t, oled_care_enabled)


static const char *TAG = "settings";

static settings_t s_cfg;
static bool s_cfg_initialized;

static bool s_nvs_ready;


/*
 * Lazy initialization of the mutex.
 *
 * The critical section protects only mutex creation.
 * NVS operations themselves are performed under a FreeRTOS mutex.
 */
static portMUX_TYPE s_mutex_guard = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_mutex;


static SemaphoreHandle_t settings_mutex_get(void) {
    SemaphoreHandle_t mutex;

    portENTER_CRITICAL(&s_mutex_guard);
    mutex = s_mutex;
    portEXIT_CRITICAL(&s_mutex_guard);

    if (mutex != NULL) {
        return mutex;
    }

    SemaphoreHandle_t candidate = xSemaphoreCreateMutex();

    if (candidate == NULL) {
        return NULL;
    }

    portENTER_CRITICAL(&s_mutex_guard);

    if (s_mutex == NULL) {
        s_mutex = candidate;
    }

    mutex = s_mutex;

    portEXIT_CRITICAL(&s_mutex_guard);

    if (candidate != mutex) {
        vSemaphoreDelete(candidate);
    }

    return mutex;
}


static esp_err_t settings_lock(void) {
    SemaphoreHandle_t mutex = settings_mutex_get();

    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}


static void settings_unlock(void) {
    SemaphoreHandle_t mutex = settings_mutex_get();

    if (mutex != NULL) {
        xSemaphoreGive(mutex);
    }
}


static void copy_string(
    char *dst,
    size_t dst_size,
    const char *src
) {
    if (dst == NULL || dst_size == 0U) {
        return;
    }

    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    size_t len = strlen(src);

    if (len >= dst_size) {
        len = dst_size - 1U;
    }

    memcpy(dst, src, len);
    dst[len] = '\0';
}


static bool parse_uint(
    const char **p,
    unsigned min_digits,
    unsigned max_digits,
    unsigned min_value,
    unsigned max_value,
    unsigned *out) {
    if (p == NULL || *p == NULL || out == NULL || min_digits == 0U ||
        max_digits < min_digits) {
        return false;
    }

    const char *s = *p;
    unsigned value = 0U;
    unsigned digits = 0U;

    while (digits < max_digits && *s >= '0' && *s <= '9') {
        value = value * 10U + (unsigned) (*s - '0');
        s++;
        digits++;
    }

    if (digits < min_digits || (*s >= '0' && *s <= '9')) {
        return false;
    }

    if (value < min_value || value > max_value) {
        return false;
    }

    *p = s;
    *out = value;
    return true;
}


static bool parse_tz_name(const char **p) {
    if (p == NULL || *p == NULL) {
        return false;
    }

    const char *s = *p;
    unsigned len = 0U;

    while ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) {
        s++;
        len++;
    }

    if (len < 3U) {
        return false;
    }

    *p = s;
    return true;
}


static bool parse_tz_offset(const char **p) {
    if (p == NULL || *p == NULL) {
        return false;
    }

    const char *s = *p;

    if (*s == '+' || *s == '-') {
        s++;
    }

    unsigned hour;
    if (!parse_uint(&s, 1U, 2U, 0U, 24U, &hour)) {
        return false;
    }
    (void) hour;

    if (*s == ':') {
        s++;

        unsigned minute;
        if (!parse_uint(&s, 2U, 2U, 0U, 59U, &minute)) {
            return false;
        }
        (void) minute;

        if (*s == ':') {
            s++;

            unsigned second;
            if (!parse_uint(&s, 2U, 2U, 0U, 59U, &second)) {
                return false;
            }
            (void) second;
        }
    }

    *p = s;
    return true;
}


static bool parse_tz_time(const char **p) {
    if (p == NULL || *p == NULL) {
        return false;
    }

    const char *s = *p;

    if (*s == '+' || *s == '-') {
        s++;
    }

    unsigned hour;
    if (!parse_uint(&s, 1U, 2U, 0U, 24U, &hour)) {
        return false;
    }
    (void) hour;

    if (*s == ':') {
        s++;

        unsigned minute;
        if (!parse_uint(&s, 2U, 2U, 0U, 59U, &minute)) {
            return false;
        }
        (void) minute;

        if (*s == ':') {
            s++;

            unsigned second;
            if (!parse_uint(&s, 2U, 2U, 0U, 59U, &second)) {
                return false;
            }
            (void) second;
        }
    }

    *p = s;
    return true;
}


static bool parse_tz_rule(const char **p) {
    if (p == NULL || *p == NULL) {
        return false;
    }

    const char *s = *p;
    unsigned value;

    if (*s == 'M') {
        s++;
        if (!parse_uint(&s, 1U, 2U, 1U, 12U, &value) || *s != '.') {
            return false;
        }

        s++;
        if (!parse_uint(&s, 1U, 2U, 1U, 5U, &value) || *s != '.') {
            return false;
        }

        s++;
        if (!parse_uint(&s, 1U, 2U, 0U, 6U, &value)) {
            return false;
        }
    } else if (*s == 'J') {
        s++;
        if (!parse_uint(&s, 1U, 3U, 1U, 365U, &value)) {
            return false;
        }
    } else if (*s >= '0' && *s <= '9') {
        if (!parse_uint(&s, 1U, 3U, 0U, 365U, &value)) {
            return false;
        }
    } else {
        return false;
    }

    if (*s == '/') {
        s++;
        if (!parse_tz_time(&s)) {
            return false;
        }
    }

    *p = s;
    return true;
}


static bool timezone_valid(const char *tz) {
    if (tz == NULL || tz[0] == '\0') {
        return false;
    }

    for (const unsigned char *p = (const unsigned char *) tz; *p != '\0'; p++) {
        if (*p < 0x20U || *p > 0x7EU) {
            return false;
        }
    }

    const char *p = tz;

    if (!parse_tz_name(&p) || !parse_tz_offset(&p)) {
        return false;
    }

    if (*p == '\0') {
        return true;
    }

    if (!parse_tz_name(&p)) {
        return false;
    }

    if (*p == '\0') {
        return true;
    }

    if (*p != ',') {
        if (!parse_tz_offset(&p)) {
            return false;
        }

        if (*p == '\0') {
            return true;
        }
    }

    if (*p != ',') {
        return false;
    }

    p++;

    if (!parse_tz_rule(&p) || *p != ',') {
        return false;
    }

    p++;

    if (!parse_tz_rule(&p)) {
        return false;
    }

    return *p == '\0';
}


bool settings_timezone_valid(const char *tz) {
    return timezone_valid(tz);
}


esp_err_t settings_apply_timezone(const char *tz) {
    if (!timezone_valid(tz)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (setenv("TZ", tz, 1) != 0) {
        return ESP_FAIL;
    }

    tzset();
    return ESP_OK;
}


static void settings_ensure_defaults_locked(void) {
    if (!s_cfg_initialized) {
        settings_defaults(&s_cfg);
        s_cfg_initialized = true;
    }
}


/*
 * Initialize the default NVS partition.
 *
 * Intentionally does not erase NVS automatically.
 */
static esp_err_t settings_nvs_init_locked(void) {
    if (s_nvs_ready) {
        return ESP_OK;
    }

    esp_err_t err = nvs_flash_init();

    if (err == ESP_OK) {
        s_nvs_ready = true;
        return ESP_OK;
    }

    if (err == ESP_ERR_NVS_NO_FREE_PAGES) {
        ESP_LOGE(
            TAG,
            "NVS has no free pages. Automatic erase is disabled."
        );
    } else if (err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(
            TAG,
            "NVS contains data from a newer format. "
            "Automatic erase is disabled."
        );
    } else {
        ESP_LOGE(
            TAG,
            "NVS initialization failed: %s",
            esp_err_to_name(err)
        );
    }

    return err;
}


static bool string_has_control_chars(const char *str) {
    if (str == NULL) {
        return true;
    }

    for (size_t i = 0U; str[i] != '\0'; i++) {
        unsigned char c = (unsigned char) str[i];

        if (c < 0x20U || c == 0x7FU) {
            return true;
        }
    }

    return false;
}


static bool mqtt_prefix_valid(const char *prefix) {
    if (prefix == NULL || prefix[0] == '\0') {
        return false;
    }

    for (size_t i = 0U; prefix[i] != '\0'; i++) {
        unsigned char c = (unsigned char) prefix[i];

        /*
         * MQTT wildcards are not valid in a topic name
         * used as a discovery prefix.
         */
        if (c == '#' || c == '+') {
            return false;
        }

        if (c < 0x20U || c == 0x7FU) {
            return false;
        }
    }

    return true;
}


static bool language_valid(const char *lang) {
    if (lang == NULL || lang[0] == '\0') {
        return false;
    }

    size_t len = strlen(lang);

    if (len == 0U || len > 3U) {
        return false;
    }

    for (size_t i = 0U; i < len; i++) {
        unsigned char c = (unsigned char) lang[i];

        if (!isalnum(c) && c != '-') {
            return false;
        }
    }

    return true;
}


/*
 * Normalize settings loaded from NVS or supplied by a caller.
 *
 * This function never accesses global state and must be called
 * with a writable settings structure.
 */
/*
 * Convert the pre-AMOLED-care absolute night brightness into a percentage of
 * the configured brightness, so an upgraded installation keeps the dim level
 * it already had. With the factory values (brightness 180, night 20) this
 * yields 11 %, which reproduces the old level of 20.
 */
static void settings_derive_dim_percent(settings_t *s) {
    if (s == NULL) {
        return;
    }

    const unsigned active = (s->brightness != 0U) ? s->brightness : 1U;

    unsigned percent =
            ((unsigned) s->night_brightness * 100U + active / 2U) / active;

    if (percent < OLED_CARE_DIM_PERCENT_MIN) {
        percent = OLED_CARE_DIM_PERCENT_MIN;
    }

    if (percent > OLED_CARE_DIM_PERCENT_MAX) {
        percent = OLED_CARE_DIM_PERCENT_MAX;
    }

    s->dim_brightness_percent = (uint8_t) percent;
}

static void settings_sanitize(settings_t *s) {
    if (s == NULL) {
        return;
    }
    /*
     * Ensure that all fixed-size strings are terminated.
     */
    s->wifi_ssid[sizeof(s->wifi_ssid) - 1U] = '\0';
    s->wifi_pass[sizeof(s->wifi_pass) - 1U] = '\0';

    s->mqtt_uri[sizeof(s->mqtt_uri) - 1U] = '\0';
    s->mqtt_user[sizeof(s->mqtt_user) - 1U] = '\0';
    s->mqtt_pass[sizeof(s->mqtt_pass) - 1U] = '\0';
    s->mqtt_prefix[sizeof(s->mqtt_prefix) - 1U] = '\0';

    s->device_name[sizeof(s->device_name) - 1U] = '\0';
    s->tz[sizeof(s->tz) - 1U] = '\0';
    s->ntp[sizeof(s->ntp) - 1U] = '\0';

    s->lang[sizeof(s->lang) - 1U] = '\0';

    /*
     * Default values for mandatory strings.
     */
    if (s->mqtt_prefix[0] == '\0' ||
        !mqtt_prefix_valid(s->mqtt_prefix)) {
        copy_string(
            s->mqtt_prefix,
            sizeof(s->mqtt_prefix),
            "homeassistant"
        );
    }

    if (s->device_name[0] == '\0' ||
        string_has_control_chars(s->device_name)) {
        copy_string(
            s->device_name,
            sizeof(s->device_name),
            "Monitor SEN66"
        );
    }

    if (s->tz[0] == '\0' ||
        !timezone_valid(s->tz)) {
        copy_string(
            s->tz,
            sizeof(s->tz),
            SETTINGS_TZ_DEFAULT
        );
    }

    if (s->ntp[0] == '\0' ||
        string_has_control_chars(s->ntp)) {
        copy_string(
            s->ntp,
            sizeof(s->ntp),
            "pool.ntp.org"
        );
    }

    if (!language_valid(s->lang)) {
        copy_string(s->lang, sizeof(s->lang), "en");
    }

    /*
     * Page mask.
     */
    s->pages_mask &= PAGE_MASK_ALL;

    if (s->pages_mask == 0U) {
        s->pages_mask = PAGE_MASK_ALL;
    }

    if (s->page_dwell_s > 3600U) {
        s->page_dwell_s = 12U;
    }

    /*
     * History chart range.
     */
    if (s->chart_span_min == 0U ||
        s->chart_span_min > 1440U) {
        s->chart_span_min = 60U;
    }

    /*
     * Sensor altitude.
     */
    if (s->altitude_m > 10000U) {
        s->altitude_m = 0U;
    }

    /*
     * CO2 alarm thresholds.
     */
    if (s->alarm_co2_ppm < 400U ||
        s->alarm_co2_ppm > 10000U ||
        s->alarm_clear_ppm < 400U ||
        s->alarm_clear_ppm >= s->alarm_co2_ppm) {
        s->alarm_co2_ppm = 1200U;
        s->alarm_clear_ppm = 1000U;
    }

    if (s->alarm_volume > 100U) {
        s->alarm_volume = 60U;
    }

    /*
     * Noise calibration.
     */
    if (s->noise_offset_db < 0 ||
        s->noise_offset_db > 200) {
        s->noise_offset_db = 112;
    }

    /*
     * AMOLED care. The policy module owns the bounds, so the same sanitizer
     * that clamps a runtime configuration also validates what comes out of
     * NVS. Zero means "unset" for the interval and the percentage and is
     * replaced by the default profile.
     */
    oled_care_config_t care = {
        .enabled = s->oled_care_enabled,
        .shift_interval_s = s->pixel_shift_interval_s,
        .dim_percent = s->dim_brightness_percent,
        .active_brightness = s->brightness,
    };

    oled_care_config_sanitize(&care);

    s->oled_care_enabled = care.enabled;
    s->pixel_shift_interval_s = care.shift_interval_s;
    s->dim_brightness_percent = care.dim_percent;
}


/* -------------------------------------------------------------------------- */
/* Defaults                                                                   */
/* -------------------------------------------------------------------------- */

void settings_defaults(settings_t *s) {
    if (s == NULL) {
        return;
    }

    memset(s, 0, sizeof(*s));

    copy_string(
        s->mqtt_prefix,
        sizeof(s->mqtt_prefix),
        "homeassistant"
    );

    copy_string(
        s->device_name,
        sizeof(s->device_name),
        "Monitor SEN66"
    );

    copy_string(
        s->tz,
        sizeof(s->tz),
        SETTINGS_TZ_DEFAULT
    );

    copy_string(
        s->ntp,
        sizeof(s->ntp),
        "pool.ntp.org"
    );

    s->brightness = 180U;
    s->night_brightness = 20U;

    // Zero means "never": out of the box the screen stays on, because this is
    // a monitor and the readings are meant to be readable at a glance.
    s->screen_timeout_s = 0U;
    s->page_dwell_s = 12U;

    s->pages_mask = PAGE_MASK_ALL;
    s->chart_span_min = 60U;

    s->temp_offset_dc = 0;
    s->altitude_m = 0U;

    s->co2_asc = true;

    s->alarm_enabled = true;
    s->alarm_co2_ppm = 1200U;
    s->alarm_clear_ppm = 1000U;
    s->alarm_volume = 60U;

    s->last_fan_clean = 0U;

    copy_string(s->lang, sizeof(s->lang), "en");

    s->noise_offset_db = 112;

    // AMOLED care, Balanced profile: pixel shifting on, every 5 minutes, and
    // the dimmed state at a quarter of the configured brightness.
    s->oled_care_enabled = true;
    s->pixel_shift_interval_s = OLED_CARE_SHIFT_INTERVAL_DEFAULT_S;
    s->dim_brightness_percent = OLED_CARE_DIM_PERCENT_DEFAULT;
}


/* -------------------------------------------------------------------------- */
/* Load                                                                       */
/* -------------------------------------------------------------------------- */

esp_err_t settings_load(void) {
    esp_err_t err = settings_lock();

    if (err != ESP_OK) {
        return err;
    }

    settings_defaults(&s_cfg);
    s_cfg_initialized = true;

    err = settings_nvs_init_locked();

    if (err != ESP_OK) {
        settings_unlock();
        return err;
    }

    nvs_handle_t handle;

    err = nvs_open(NVS_NS, NVS_READONLY, &handle);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No saved settings, using defaults");
        settings_unlock();
        return ESP_OK;
    }

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Unable to open NVS namespace: %s",
            esp_err_to_name(err)
        );

        settings_unlock();
        return err;
    }

    uint32_t version = 0U;

    err = nvs_get_u32(handle, NVS_KEY_VERSION, &version);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        /*
         * Distinguish a completely empty namespace from
         * an incomplete or inconsistent configuration.
         */
        size_t existing_len = 0U;

        esp_err_t blob_err = nvs_get_blob(
            handle,
            NVS_KEY,
            NULL,
            &existing_len
        );

        nvs_close(handle);

        if (blob_err == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGI(TAG, "No saved settings, using defaults");
            settings_unlock();
            return ESP_OK;
        }

        ESP_LOGE(
            TAG,
            "Settings blob exists but version key is missing"
        );

        settings_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Unable to read settings version: %s",
            esp_err_to_name(err)
        );

        nvs_close(handle);
        settings_unlock();
        return err;
    }

    /*
     * The compatibility verdict is reached from the stored length alone, which
     * is read from the NVS metadata without copying the blob. The policy itself
     * is in cfg_compat.c (pure and host-tested); this only applies it.
     *
     * Length before read matters for one case in particular: a blob written by
     * a NEWER firmware is longer than this structure. Asking for it with a
     * smaller buffer would fail with ESP_ERR_NVS_INVALID_LENGTH after a partial
     * copy; refusing it by length never reads a byte of it, and nothing is
     * erased, so a firmware that can read it still finds it in flash.
     */
    size_t stored_len = 0U;

    err = nvs_get_blob(handle, NVS_KEY, NULL, &stored_len);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Unable to read the settings length: %s",
            esp_err_to_name(err)
        );

        nvs_close(handle);
        settings_unlock();
        return err;
    }

    const cfg_verdict_t verdict = cfg_blob_verdict(
        version,
        stored_len,
        CFG_VERSION,
        SETTINGS_MIN_BLOB_SIZE,
        sizeof(settings_t)
    );

    if (verdict != CFG_VERDICT_OK) {
        ESP_LOGE(
            TAG,
            "Settings not loaded (%s): schema %lu, %zu bytes. %s",
            cfg_verdict_key(verdict),
            (unsigned long)version,
            stored_len,
            cfg_verdict_text(verdict)
        );

        nvs_close(handle);
        settings_unlock();

        return verdict == CFG_VERDICT_VERSION
                   ? ESP_ERR_NOT_SUPPORTED
                   : ESP_ERR_INVALID_SIZE;
    }

    /*
     * Start from defaults so fields appended after this
     * structure was written retain their default values.
     */
    settings_t tmp;
    settings_defaults(&tmp);

    size_t len = sizeof(tmp);

    err = nvs_get_blob(
        handle,
        NVS_KEY,
        &tmp,
        &len
    );

    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Unable to read settings blob: %s",
            esp_err_to_name(err)
        );

        settings_unlock();
        return err;
    }

    if (cfg_blob_missing_tail(len, sizeof(tmp))) {
        ESP_LOGW(
            TAG,
            "Settings blob is smaller than the current structure "
            "(%zu/%zu bytes); the fields it does not cover keep their defaults",
            len,
            sizeof(tmp)
        );
    }

    /*
     * Migration:
     * the page bits were reorganised when the display was redesigned, so the
     * stored mask is translated from the legacy layout into the current one
     * here, in RAM only. Nothing is written back: the blob keeps the layout
     * every firmware can read, and the translation is applied once, on load.
     *
     * This also covers "0x1F means all pages", which previous firmware
     * versions needed for the five-page era: 0x1F decodes to every page.
     */
    tmp.pages_mask = cfg_page_mask_decode(tmp.pages_mask);

    /*
     * A blob no longer than the pre-AMOLED-care structure carries no care
     * fields: derive the dim percentage from the night brightness it does
     * carry so the panel does not change level on upgrade.
     */
    if (len <= SETTINGS_OLED_CARE_OFFSET) {
        settings_derive_dim_percent(&tmp);
    }

    settings_sanitize(&tmp);

    s_cfg = tmp;
    s_cfg_initialized = true;

    ESP_LOGI(
        TAG,
        "Settings loaded successfully (%zu bytes)",
        len
    );

    settings_unlock();

    return ESP_OK;
}


/* -------------------------------------------------------------------------- */
/* Save                                                                       */
/* -------------------------------------------------------------------------- */

esp_err_t settings_save(void) {
    esp_err_t err = settings_lock();

    if (err != ESP_OK) {
        return err;
    }

    settings_ensure_defaults_locked();

    settings_t tmp = s_cfg;
    settings_sanitize(&tmp);

    /*
     * Keep RAM consistent with the normalized structure.
     */
    s_cfg = tmp;

    err = settings_nvs_init_locked();

    if (err != ESP_OK) {
        settings_unlock();
        return err;
    }

    nvs_handle_t handle;

    err = nvs_open(NVS_NS, NVS_READWRITE, &handle);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Unable to open NVS for writing: %s",
            esp_err_to_name(err)
        );

        settings_unlock();
        return err;
    }

    /*
     * The in-RAM mask is in the current layout; the blob keeps the legacy one
     * (see cfg_compat.h). Only the byte written changes: the structure, its
     * size and CFG_VERSION stay exactly as they were, so an older firmware
     * still reads this blob, and no other field is touched.
     */
    settings_t blob = tmp;
    blob.pages_mask = cfg_page_mask_encode(tmp.pages_mask);

    err = nvs_set_blob(
        handle,
        NVS_KEY,
        &blob,
        sizeof(blob)
    );

    if (err == ESP_OK) {
        err = nvs_set_u32(
            handle,
            NVS_KEY_VERSION,
            CFG_VERSION
        );
    }

    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }

    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Unable to save settings: %s",
            esp_err_to_name(err)
        );
    } else {
        ESP_LOGI(TAG, "Settings saved");
    }

    settings_unlock();

    return err;
}


/* -------------------------------------------------------------------------- */
/* Access                                                                     */
/* -------------------------------------------------------------------------- */

settings_t *settings_get(void) {
    if (settings_lock() != ESP_OK) {
        return &s_cfg;
    }

    settings_ensure_defaults_locked();

    settings_unlock();

    /*
     * Legacy API: the returned pointer is not protected
     * after this function returns.
     */
    return &s_cfg;
}


esp_err_t settings_snapshot(settings_t *out) {
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = settings_lock();

    if (err != ESP_OK) {
        return err;
    }

    settings_ensure_defaults_locked();

    *out = s_cfg;

    settings_unlock();

    return ESP_OK;
}


esp_err_t settings_set(const settings_t *settings) {
    if (settings == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    settings_t tmp = *settings;
    settings_sanitize(&tmp);

    esp_err_t err = settings_lock();

    if (err != ESP_OK) {
        return err;
    }

    s_cfg = tmp;
    s_cfg_initialized = true;

    settings_unlock();

    return ESP_OK;
}


/* -------------------------------------------------------------------------- */
/* VOC state                                                                  */
/* -------------------------------------------------------------------------- */

esp_err_t settings_save_voc_state(
    const void *state,
    size_t len
) {
    if (state == NULL || len == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = settings_lock();

    if (err != ESP_OK) {
        return err;
    }

    err = settings_nvs_init_locked();

    if (err != ESP_OK) {
        settings_unlock();
        return err;
    }

    nvs_handle_t handle;

    err = nvs_open(NVS_NS, NVS_READWRITE, &handle);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Unable to open NVS for VOC state: %s",
            esp_err_to_name(err)
        );

        settings_unlock();
        return err;
    }

    err = nvs_set_blob(
        handle,
        NVS_KEY_VOC,
        state,
        len
    );

    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }

    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Unable to save VOC state: %s",
            esp_err_to_name(err)
        );
    }

    settings_unlock();

    return err;
}


esp_err_t settings_load_voc_state(
    void *state,
    size_t len
) {
    if (state == NULL || len == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = settings_lock();

    if (err != ESP_OK) {
        return err;
    }

    err = settings_nvs_init_locked();

    if (err != ESP_OK) {
        settings_unlock();
        return err;
    }

    nvs_handle_t handle;

    err = nvs_open(NVS_NS, NVS_READONLY, &handle);

    if (err != ESP_OK) {
        settings_unlock();
        return err;
    }

    size_t stored_len = len;

    err = nvs_get_blob(
        handle,
        NVS_KEY_VOC,
        state,
        &stored_len
    );

    nvs_close(handle);

    if (err == ESP_OK && stored_len != len) {
        ESP_LOGE(
            TAG,
            "VOC state size mismatch: stored=%zu expected=%zu",
            stored_len,
            len
        );

        err = ESP_ERR_INVALID_SIZE;
    }

    settings_unlock();

    return err;
}
