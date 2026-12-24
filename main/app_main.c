// Monitor SEN66 — Waveshare ESP32-S3-Touch-AMOLED-1.75
//
// Startup order:
//   1. Load settings from NVS (fall back to RAM defaults on an NVS error).
//   2. Initialize the display/LVGL before Wi-Fi to reserve contiguous DMA RAM.
//   3. Allocate history storage (prefer PSRAM after display allocation).
//   4. Initialize RTC and restore system time.
//   5. Initialize and start SEN66 on its dedicated I2C bus.
//   6. Initialize UI, network, web configuration and MQTT.
//
// Sensor commands from the web server are queued and executed only by
// sensor_task. Shared sensor state is protected by s_state_lock.

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "air.h"
#include "boot_policy.h"
#include "diag.h"
#include "display.h"
#include "fw_auth.h"
#include "fw_boot.h"
#include "fw_diag.h"
#include "fw_meta.h"
#include "fw_ota.h"
#include "ha_mqtt.h"
#include "history.h"
#include "i18n.h"
#include "mic.h"
#include "net.h"
#include "pmu_axp2101.h"
#include "rtc_pcf85063.h"
#include "sen66.h"
#include "settings.h"
#include "sound.h"
#include "ui.h"
#include "version.h"
#include "webcfg.h"

static const char *TAG = "app";

#define MQTT_PERIOD_S             10U
#define BATT_MQTT_PERIOD_S        60U
#define SAMPLE_STALE_S            15U
#define SENSOR_DEAD_S             60U
#define SENSOR_RETRY_S            30U
#define VOC_SAVE_PERIOD_S         3600U
#define FAN_CLEAN_PERIOD_S        (7U * 24U * 3600U)
#define BATT_LOG_PERIOD_S         300U
#define PMU_POLL_PERIOD_S         2U
#define SENSOR_POLL_PERIOD_MS     500U
#define SENSOR_COMMAND_QUEUE_LEN  4U

// How often the System page's diagnostics snapshot is refilled. See the comment
// in ui_timer_cb.
#define SYS_SNAPSHOT_PERIOD_S     5U

// How often the sensor task rebuilds the cached system diagnostics the System
// page and the web panel read. Two seconds keeps the page fresh without doing
// the collection on every 500 ms poll; see diag_system_refresh().
#define DIAG_REFRESH_PERIOD_S     2U

#define VALID_EPOCH_MIN           ((time_t)1700000000)

/* -------------------------------------------------------------------------- */
/* Shared state                                                               */
/* -------------------------------------------------------------------------- */

typedef struct {
    air_sample_t sample;
    int64_t last_read_us;
    int64_t measurement_started_us;

    bool sensor_ok; // Sensor initialized and available for commands.
    bool measuring; // Continuous measurement is currently running.
    bool had_reading; // At least one successful sample in this run.
    bool on_battery;
    bool command_pending; // Serializes all sensor maintenance commands.

    char recal_message[96];
} app_state_t;

static air_history_t *s_hist;
static SemaphoreHandle_t s_state_lock;
static QueueHandle_t s_sensor_cmd_queue;
static app_state_t s_state;
static int16_t s_noise_offset_db;

static void sensor_task(void *arg);

static esp_err_t fan_clean_run(void);

static bool state_snapshot(app_state_t *out) {
    if (out == NULL || s_state_lock == NULL) {
        return false;
    }

    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return false;
    }

    *out = s_state;
    xSemaphoreGive(s_state_lock);

    /*
     * The age of the reading is a property of the moment it is read, not of
     * the moment it was stored: s_state.sample.age_s is always zero, because a
     * fresh sample is cleared before it is filled and the SEN66 read does not
     * stamp it. Computing it here -- the one place that has both the lock and
     * the clock -- is what makes the screen's "stale" marker, the status line
     * and the web panel agree on one number instead of three.
     *
     * Only the SEN66 stamps last_read_us. A noise reading deliberately does
     * not: the microphone is a separate subsystem, and its own availability is
     * expressed by mic_level_dbfs() returning NAN when no window arrives.
     */
    if (s_state.last_read_us > 0) {
        const int64_t age_us = esp_timer_get_time() - out->last_read_us;

        out->sample.age_s = age_us > 0 ? (uint32_t) (age_us / 1000000LL) : 0U;
    }

    return true;
}

static void state_set_sensor_offline(void) {
    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    s_state.sensor_ok = false;
    s_state.measuring = false;
    s_state.had_reading = false;
    s_state.last_read_us = 0;
    s_state.measurement_started_us = 0;
    air_sample_clear(&s_state.sample);

    xSemaphoreGive(s_state_lock);
}

static void state_set_measurement_started(void) {
    const int64_t now_us = esp_timer_get_time();

    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    s_state.sensor_ok = true;
    s_state.measuring = true;
    s_state.had_reading = false;
    s_state.last_read_us = 0;
    s_state.measurement_started_us = now_us;
    air_sample_clear(&s_state.sample);

    xSemaphoreGive(s_state_lock);
}

static void state_set_measurement_stopped(void) {
    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    s_state.measuring = false;

    xSemaphoreGive(s_state_lock);
}

static void state_set_sample(const air_sample_t *sample, int64_t timestamp_us) {
    if (sample == NULL || xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    s_state.sample = *sample;
    s_state.last_read_us = timestamp_us;
    s_state.had_reading = true;

    xSemaphoreGive(s_state_lock);
}

// Update only the noise metric of the shared sample.
//
// The microphone is an independent subsystem, so its reading has to reach the
// UI, the history and MQTT even while the SEN66 is unavailable. Touching
// nothing but v[AIR_NOISE] leaves the sensor freshness fields (last_read_us
// and had_reading) untouched, which stall detection and recovery rely on.
static void state_set_noise(float db) {
    if (s_state_lock == NULL ||
        xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    s_state.sample.v[AIR_NOISE] = db;

    xSemaphoreGive(s_state_lock);
}

static void state_set_battery(bool on_battery) {
    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    s_state.on_battery = on_battery;

    xSemaphoreGive(s_state_lock);
}

static void state_set_recal_message(const char *message) {
    if (message == NULL) {
        message = "";
    }

    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    strlcpy(s_state.recal_message, message, sizeof(s_state.recal_message));

    xSemaphoreGive(s_state_lock);
}

static void state_set_command_pending(bool pending) {
    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }

    s_state.command_pending = pending;

    xSemaphoreGive(s_state_lock);
}

/* -------------------------------------------------------------------------- */
/* Settings helpers                                                           */
/* -------------------------------------------------------------------------- */

static esp_err_t settings_update_fan_clean_time(time_t timestamp) {
    if (timestamp < VALID_EPOCH_MIN || (uint64_t) timestamp > UINT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    settings_t cfg;
    esp_err_t err = settings_snapshot(&cfg);
    if (err != ESP_OK) {
        return err;
    }

    cfg.last_fan_clean = (uint32_t) timestamp;

    err = settings_set(&cfg);
    if (err != ESP_OK) {
        return err;
    }

    return settings_save();
}

/* -------------------------------------------------------------------------- */
/* Clock                                                                      */
/* -------------------------------------------------------------------------- */

// Convert a UTC struct tm to epoch seconds without relying on timegm().
static time_t tm_to_utc(const struct tm *t) {
    int year = t->tm_year + 1900;
    const unsigned month = (unsigned) t->tm_mon + 1U;
    year -= month <= 2U;

    const int era = (year >= 0 ? year : year - 399) / 400;
    const unsigned year_of_era = (unsigned) (year - era * 400);
    const unsigned shifted_month = (unsigned) ((int) month + (month > 2U ? -3 : 9));
    const unsigned day_of_year = (153U * shifted_month + 2U) / 5U +
                                 (unsigned) t->tm_mday - 1U;
    const unsigned day_of_era = year_of_era * 365U + year_of_era / 4U -
                                year_of_era / 100U + day_of_year;

    const int64_t days = (int64_t) era * 146097LL + (int64_t) day_of_era - 719468LL;
    const int64_t seconds = days * 86400LL + (int64_t) t->tm_hour * 3600LL +
                            (int64_t) t->tm_min * 60LL + (int64_t) t->tm_sec;

    return (time_t) seconds;
}

static void clock_from_rtc(void) {
    struct tm tm_utc = {0};
    const esp_err_t err = rtc_pcf85063_get(&tm_utc);

    if (err == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "RTC has lost time; waiting for NTP");
        return;
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "RTC unavailable: %s", esp_err_to_name(err));
        return;
    }

    const time_t timestamp = tm_to_utc(&tm_utc);
    if (timestamp < VALID_EPOCH_MIN) {
        ESP_LOGW(TAG, "RTC time is not credible; waiting for NTP");
        return;
    }

    const struct timeval tv = {
        .tv_sec = timestamp,
        .tv_usec = 0,
    };

    if (settimeofday(&tv, NULL) != 0) {
        ESP_LOGW(TAG, "Unable to set system time from RTC");
        return;
    }

    ESP_LOGI(TAG, "System time restored from RTC: %s", asctime(&tm_utc));
}

static void clock_to_rtc(void) {
    const time_t now = time(NULL);
    if (now < VALID_EPOCH_MIN) {
        ESP_LOGW(TAG, "Skipping RTC update: system time is not valid");
        return;
    }

    struct tm tm_utc;
    if (gmtime_r(&now, &tm_utc) == NULL) {
        ESP_LOGW(TAG, "gmtime_r failed; RTC was not updated");
        return;
    }

    const esp_err_t err = rtc_pcf85063_set(&tm_utc);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "RTC synchronized from system time");
    } else {
        ESP_LOGW(TAG, "RTC update failed: %s", esp_err_to_name(err));
    }
}

/* -------------------------------------------------------------------------- */
/* SEN66 configuration and VOC persistence                                    */
/* -------------------------------------------------------------------------- */

static void voc_state_restore(void) {
    uint8_t state[SEN66_VOC_STATE_LEN];

    if (settings_load_voc_state(state, sizeof(state)) != ESP_OK) {
        ESP_LOGI(TAG, "No saved VOC state; algorithm will start learning from scratch");
        return;
    }

    if (sen66_set_voc_state(state) == ESP_OK) {
        ESP_LOGI(TAG, "VOC algorithm state restored");
    } else {
        ESP_LOGW(TAG, "Unable to restore VOC algorithm state");
    }
}

static void voc_state_save(void) {
    uint8_t state[SEN66_VOC_STATE_LEN];

    if (sen66_get_voc_state(state) != ESP_OK) {
        return;
    }

    const int64_t started_us = esp_timer_get_time();
    const esp_err_t err = settings_save_voc_state(state, sizeof(state));

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "VOC state saved in %lld ms",
                 (long long)((esp_timer_get_time() - started_us) / 1000LL));
    } else {
        ESP_LOGW(TAG, "VOC state save failed: %s", esp_err_to_name(err));
    }
}

static void sensor_configure(void) {
    settings_t cfg;
    if (settings_snapshot(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Unable to snapshot settings for SEN66 configuration");
        return;
    }

    char serial[36] = "?";
    uint8_t major = 0;
    uint8_t minor = 0;

    if (sen66_serial(serial, sizeof(serial)) == ESP_OK &&
        sen66_version(&major, &minor) == ESP_OK) {
        ESP_LOGI(TAG, "SEN66 serial %s, firmware %u.%u", serial, major, minor);
    }

    if (cfg.temp_offset_dc != 0) {
        const esp_err_t err = sen66_set_temp_offset(cfg.temp_offset_dc / 10.0f);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Temperature offset: %+.1f C",
                     cfg.temp_offset_dc / 10.0f);
        } else {
            ESP_LOGW(TAG, "Unable to set temperature offset: %s", esp_err_to_name(err));
        }
    }

    if (cfg.altitude_m != 0U) {
        const esp_err_t err = sen66_set_altitude(cfg.altitude_m);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Unable to set altitude: %s", esp_err_to_name(err));
        }
    }

    const esp_err_t asc_err = sen66_set_co2_asc(cfg.co2_asc);
    if (asc_err != ESP_OK) {
        ESP_LOGW(TAG, "Unable to set CO2 ASC: %s", esp_err_to_name(asc_err));
    }
}

/* -------------------------------------------------------------------------- */
/* Sensor command queue                                                       */
/* -------------------------------------------------------------------------- */

typedef enum {
    SENSOR_CMD_RECALIBRATE = 0,
    SENSOR_CMD_FAN_CLEAN,
    SENSOR_CMD_FAN_START,
    SENSOR_CMD_FAN_STOP,
} sensor_cmd_type_t;

typedef struct {
    sensor_cmd_type_t type;
    uint16_t ppm;
} sensor_cmd_t;

static bool sensor_command_submit(const sensor_cmd_t *command) {
    if (command == NULL || s_sensor_cmd_queue == NULL || s_state_lock == NULL) {
        return false;
    }

    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return false;
    }

    bool allowed = s_state.sensor_ok && !s_state.command_pending;

    switch (command->type) {
        case SENSOR_CMD_RECALIBRATE:
        case SENSOR_CMD_FAN_CLEAN:
        case SENSOR_CMD_FAN_STOP:
            allowed = allowed && s_state.measuring;
            break;

        case SENSOR_CMD_FAN_START:
            allowed = allowed && !s_state.measuring;
            break;

        default:
            allowed = false;
            break;
    }

    if (allowed) {
        // Reserve the command slot before releasing the mutex. This prevents
        // two HTTP requests from passing the availability check concurrently.
        s_state.command_pending = true;
    }

    xSemaphoreGive(s_state_lock);

    if (!allowed) {
        return false;
    }

    if (xQueueSend(s_sensor_cmd_queue, command, 0) != pdTRUE) {
        state_set_command_pending(false);
        return false;
    }

    return true;
}

static bool recal_request(uint16_t ppm) {
    if (ppm < 400U || ppm > 2000U) {
        return false;
    }

    const sensor_cmd_t command = {
        .type = SENSOR_CMD_RECALIBRATE,
        .ppm = ppm,
    };

    if (!sensor_command_submit(&command)) {
        return false;
    }

    state_set_recal_message("CO2 recalibration queued...");
    return true;
}

static void recal_status(char *out, size_t len) {
    if (out == NULL || len == 0U) {
        return;
    }

    app_state_t state;
    if (!state_snapshot(&state)) {
        out[0] = '\0';
        return;
    }

    strlcpy(out, state.recal_message, len);
}

static bool fan_request(bool on) {
    const sensor_cmd_t command = {
        .type = on ? SENSOR_CMD_FAN_START : SENSOR_CMD_FAN_STOP,
        .ppm = 0U,
    };

    return sensor_command_submit(&command);
}

static bool fanclean_request(void) {
    const sensor_cmd_t command = {
        .type = SENSOR_CMD_FAN_CLEAN,
        .ppm = 0U,
    };

    return sensor_command_submit(&command);
}

/* -------------------------------------------------------------------------- */
/* Sensor maintenance operations — sensor_task only                           */
/* -------------------------------------------------------------------------- */

static void recal_run(uint16_t ppm) {
    char message[96];
    uint8_t voc_state[SEN66_VOC_STATE_LEN];
    const bool have_voc_state = sen66_get_voc_state(voc_state) == ESP_OK;

    uint16_t raw_correction = 0xFFFFU;
    esp_err_t err = sen66_stop();
    const bool stopped = err == ESP_OK;

    if (stopped) {
        state_set_measurement_stopped();
        vTaskDelay(pdMS_TO_TICKS(600));
        err = sen66_forced_co2_recal(ppm, &raw_correction);
    }

    if (err == ESP_OK && raw_correction != 0xFFFFU) {
        const int correction = (int) raw_correction - 0x8000;
        snprintf(message, sizeof(message),
                 "Recalibrated to %u ppm (offset %+d ppm)", ppm, correction);
        ESP_LOGI(TAG, "%s", message);
    } else {
        snprintf(message, sizeof(message), "CO2 recalibration failed: %s",
                 esp_err_to_name(err));
        ESP_LOGW(TAG, "%s", message);
    }

    if (stopped && have_voc_state) {
        const esp_err_t voc_err = sen66_set_voc_state(voc_state);
        if (voc_err != ESP_OK) {
            ESP_LOGW(TAG, "Unable to restore VOC state after recalibration: %s",
                     esp_err_to_name(voc_err));
        }
    }

    const esp_err_t start_err = sen66_start();
    if (start_err == ESP_OK) {
        state_set_measurement_started();
    } else {
        state_set_sensor_offline();
        strlcat(message, "; sensor failed to restart", sizeof(message));
        ESP_LOGE(TAG, "SEN66 failed to restart after recalibration: %s",
                 esp_err_to_name(start_err));
    }

    state_set_recal_message(message);
}

static esp_err_t fan_clean_run(void) {
    uint8_t voc_state[SEN66_VOC_STATE_LEN];
    const bool have_voc_state = sen66_get_voc_state(voc_state) == ESP_OK;

    esp_err_t err = sen66_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Fan cleaning: unable to stop SEN66: %s", esp_err_to_name(err));
        // The sensor's actual run state is uncertain. Force a clean re-init.
        state_set_sensor_offline();
        return err;
    }

    state_set_measurement_stopped();

    err = sen66_fan_clean();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Fan cleaning command failed: %s", esp_err_to_name(err));
    }

    // The SEN66 fan-cleaning procedure requires at least ten seconds.
    vTaskDelay(pdMS_TO_TICKS(11000));

    if (have_voc_state) {
        const esp_err_t voc_err = sen66_set_voc_state(voc_state);
        if (voc_err != ESP_OK) {
            ESP_LOGW(TAG, "Unable to restore VOC state after fan cleaning: %s",
                     esp_err_to_name(voc_err));
        }
    }

    const esp_err_t start_err = sen66_start();
    if (start_err == ESP_OK) {
        state_set_measurement_started();
    } else {
        state_set_sensor_offline();
        ESP_LOGE(TAG, "SEN66 failed to restart after fan cleaning: %s",
                 esp_err_to_name(start_err));
        return start_err;
    }

    return err;
}

static void sensor_recover(void) {
    ESP_LOGW(TAG, "SEN66 has stopped responding; recovering sensor and I2C bus");

    state_set_sensor_offline();
    sen66_deinit();
    vTaskDelay(pdMS_TO_TICKS(200));

    esp_err_t err = sen66_init(false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SEN66 initialization failed during recovery: %s",
                 esp_err_to_name(err));
        return;
    }

    sensor_configure();
    voc_state_restore();

    err = sen66_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SEN66 start failed during recovery: %s", esp_err_to_name(err));
        sen66_deinit();
        return;
    }

    state_set_measurement_started();
    ESP_LOGI(TAG, "SEN66 recovered; waiting for first sample");
}

static bool sensor_try_reserve_internal_command(void) {
    if (xSemaphoreTake(s_state_lock, portMAX_DELAY) != pdTRUE) {
        return false;
    }

    const bool allowed = s_state.sensor_ok && s_state.measuring &&
                         !s_state.command_pending;
    if (allowed) {
        s_state.command_pending = true;
    }

    xSemaphoreGive(s_state_lock);
    return allowed;
}

static void fan_clean_check(void) {
    const time_t now = time(NULL);
    if (now < VALID_EPOCH_MIN || (uint64_t) now > UINT32_MAX) {
        return;
    }

    settings_t cfg;
    if (settings_snapshot(&cfg) != ESP_OK) {
        ESP_LOGW(TAG, "Unable to read settings for scheduled fan cleaning");
        return;
    }

    if (cfg.last_fan_clean == 0U) {
        // First run: establish the baseline without immediately cleaning.
        const esp_err_t err = settings_update_fan_clean_time(now);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Unable to initialize fan-cleaning timestamp: %s",
                     esp_err_to_name(err));
        }
        return;
    }

    if ((uint32_t) now < cfg.last_fan_clean) {
        ESP_LOGW(TAG, "System clock is earlier than the stored fan-cleaning time");
        return;
    }

    if ((uint32_t) now - cfg.last_fan_clean < FAN_CLEAN_PERIOD_S) {
        return;
    }

    if (!sensor_try_reserve_internal_command()) {
        return;
    }

    ESP_LOGI(TAG, "Starting scheduled weekly fan cleaning");
    const esp_err_t err = fan_clean_run();

    if (err == ESP_OK) {
        const esp_err_t save_err = settings_update_fan_clean_time(now);
        if (save_err != ESP_OK) {
            ESP_LOGW(TAG, "Fan cleaned, but timestamp was not saved: %s",
                     esp_err_to_name(save_err));
        }
    }

    state_set_command_pending(false);
}

static void sensor_command_process(const sensor_cmd_t *command) {
    if (command == NULL) {
        return;
    }

    switch (command->type) {
        case SENSOR_CMD_RECALIBRATE:
            ESP_LOGI(TAG, "Processing forced CO2 recalibration request");
            recal_run(command->ppm);
            break;

        case SENSOR_CMD_FAN_CLEAN: {
            ESP_LOGI(TAG, "Processing manual fan-cleaning request");
            const esp_err_t err = fan_clean_run();
            if (err == ESP_OK) {
                const time_t now = time(NULL);
                if (now >= VALID_EPOCH_MIN) {
                    const esp_err_t save_err = settings_update_fan_clean_time(now);
                    if (save_err != ESP_OK) {
                        ESP_LOGW(TAG, "Unable to save manual fan-cleaning timestamp: %s",
                                 esp_err_to_name(save_err));
                    }
                }
            }
            break;
        }

        case SENSOR_CMD_FAN_START: {
            const esp_err_t err = sen66_start();
            if (err == ESP_OK) {
                state_set_measurement_started();
            } else {
                // The driver's state is uncertain after a failed start.
                // Trigger the normal deinit/init recovery path.
                state_set_sensor_offline();
            }
            ESP_LOGW(TAG, "Manual measurement start: %s", esp_err_to_name(err));
            break;
        }

        case SENSOR_CMD_FAN_STOP: {
            const esp_err_t err = sen66_stop();
            if (err == ESP_OK) {
                state_set_measurement_stopped();
            } else {
                // A failed stop leaves the measurement state unknown.
                state_set_sensor_offline();
            }
            ESP_LOGW(TAG, "Manual measurement stop: %s", esp_err_to_name(err));
            break;
        }

        default:
            ESP_LOGW(TAG, "Ignoring unknown sensor command");
            break;
    }

    state_set_command_pending(false);
}

/* -------------------------------------------------------------------------- */
/* Alarm                                                                      */
/* -------------------------------------------------------------------------- */

static void alarm_check(float co2) {
    static bool alarm_triggered;

    if (isnan(co2) || !sound_available()) {
        return;
    }

    settings_t cfg;
    if (settings_snapshot(&cfg) != ESP_OK || !cfg.alarm_enabled) {
        return;
    }

    if (!alarm_triggered && co2 >= cfg.alarm_co2_ppm) {
        alarm_triggered = true;
        ESP_LOGW(TAG, "CO2 %.0f ppm: alarm", co2);
        sound_play(SOUND_ALERT);
    } else if (alarm_triggered && co2 <= cfg.alarm_clear_ppm) {
        alarm_triggered = false;
        ESP_LOGI(TAG, "CO2 %.0f ppm: alarm cleared", co2);
        sound_play(SOUND_CLEAR);
    }
}

/* -------------------------------------------------------------------------- */
/* Sensor task                                                                */
/* -------------------------------------------------------------------------- */

static void sensor_task(void *arg) {
    (void) arg;

    int64_t next_mqtt_us = 0;
    int64_t next_retry_us = esp_timer_get_time() +
                            (int64_t) SENSOR_RETRY_S * 1000000LL;
    int64_t next_batt_log_us = 0;
    int64_t next_pmu_poll_us = 0;
    int64_t next_voc_save_us = esp_timer_get_time() +
                               (int64_t) VOC_SAVE_PERIOD_S * 1000000LL;
    int64_t next_diag_refresh_us = 0;

    bool on_battery = false;

    for (;;) {
        const int64_t now_us = esp_timer_get_time();

        /* Poll power state independently of the slower battery log cadence. */
        if (pmu_available() && now_us >= next_pmu_poll_us) {
            next_pmu_poll_us = now_us + (int64_t) PMU_POLL_PERIOD_S * 1000000LL;

            pmu_status_t battery;
            if (pmu_read(&battery) == ESP_OK) {
                const bool new_on_battery = battery.present && !battery.vbus;

                if (new_on_battery != on_battery) {
                    on_battery = new_on_battery;
                    ESP_LOGW(TAG, "Power profile: %s", on_battery ? "BATTERY" : "USB/MAINS");
                    net_set_power_save(on_battery);
                    state_set_battery(on_battery);
                }

                if (battery.present && now_us >= next_batt_log_us) {
                    next_batt_log_us = now_us + (int64_t) BATT_LOG_PERIOD_S * 1000000LL;
                    ESP_LOGI(TAG, "Battery %d%% (%u mV)%s",
                             battery.percent,
                             battery.millivolts,
                             battery.charging ? " charging" :
                             battery.vbus ? " on USB" : " ON BATTERY");
                }
            }
        }

        /* All sensor maintenance is serialized here. */
        sensor_cmd_t command;
        if (s_sensor_cmd_queue != NULL &&
            xQueueReceive(s_sensor_cmd_queue, &command, 0) == pdTRUE) {
            sensor_command_process(&command);
        }

        app_state_t state;
        if (!state_snapshot(&state)) {
            vTaskDelay(pdMS_TO_TICKS(SENSOR_POLL_PERIOD_MS));
            continue;
        }

        // Sample the microphone before the sensor. Microphone capture runs on
        // its own I2S path and does not depend on the SEN66, so the noise
        // measurement must be taken even when the sensor is absent or has
        // failed.
        float noise_db = NAN;
        if (mic_available()) {
            const float dbfs = mic_level_dbfs();
            if (!isnan(dbfs)) {
                noise_db = dbfs + (float) s_noise_offset_db;
            }
        }

        air_sample_t fresh;
        air_sample_clear(&fresh);

        bool sensor_reading = false;

        if (state.measuring) {
            const esp_err_t read_err = sen66_read(&fresh);

            if (read_err == ESP_OK) {
                sensor_reading = true;
            } else if (read_err != ESP_ERR_NOT_FINISHED) {
                ESP_LOGW(TAG, "SEN66 read failed: %s", esp_err_to_name(read_err));
            }
        }

        // Noise travels in the same sample so that the UI, the history and
        // MQTT all see it, but it comes from an independent subsystem and must
        // never be mistaken for a sensor reading.
        fresh.v[AIR_NOISE] = noise_db;

        if (sensor_reading) {
            const int64_t read_time_us = esp_timer_get_time();
            state_set_sample(&fresh, read_time_us);
            alarm_check(fresh.v[AIR_CO2]);
        } else if (!isnan(noise_db)) {
            state_set_noise(noise_db);
        }

        // Advance the history every cycle, including when nothing was
        // measured, so missing sensor readings show up as gaps instead of
        // stretching the previous value.
        air_history_push(s_hist, &fresh, time(NULL));

        if (!state_snapshot(&state)) {
            vTaskDelay(pdMS_TO_TICKS(SENSOR_POLL_PERIOD_MS));
            continue;
        }

        bool stalled = false;
        if (state.sensor_ok && state.measuring) {
            const int64_t freshness_reference = state.had_reading
                                                    ? state.last_read_us
                                                    : state.measurement_started_us;
            stalled = freshness_reference > 0 &&
                      (now_us - freshness_reference) >=
                      (int64_t) SENSOR_DEAD_S * 1000000LL;
        }

        if ((!state.sensor_ok || stalled) && now_us >= next_retry_us) {
            next_retry_us = now_us + (int64_t) SENSOR_RETRY_S * 1000000LL;

            // A stall is a loss too: the sensor stopped delivering while its
            // handle was still open. `was_usable` folds that in, so the pair of
            // events below is one loss and one recovery, never one per retry.
            const bool was_usable = state.sensor_ok && !stalled;

            if (stalled) {
                diag_record(DIAG_CODE_SENSOR_LOST, DIAG_SEV_ERROR, false, 0);
            }

            sensor_recover();
            state_snapshot(&state);

            if (!was_usable && state.sensor_ok) {
                diag_record(DIAG_CODE_SENSOR_FOUND, DIAG_SEV_INFO, false, 0);
            }
        }

        // Sensor freshness only gates the sensor's own maintenance work (VOC
        // state persistence and the scheduled fan cleaning). It no longer
        // decides device availability or whether telemetry is published: the
        // microphone reports noise on its own, and availability belongs to the
        // MQTT client (connect state plus last will).
        const bool sensor_fresh =
                state.sensor_ok && state.measuring && state.had_reading &&
                state.last_read_us > 0 &&
                (now_us - state.last_read_us) <
                (int64_t) SENSOR_DEAD_S * 1000000LL;

        if (sensor_fresh && now_us >= next_voc_save_us) {
            next_voc_save_us = now_us + (int64_t) VOC_SAVE_PERIOD_S * 1000000LL;
            voc_state_save();
            fan_clean_check();
        }

        if (now_us >= next_mqtt_us) {
            const uint32_t period_s = on_battery ? BATT_MQTT_PERIOD_S : MQTT_PERIOD_S;
            next_mqtt_us = now_us + (int64_t) period_s * 1000000LL;

            air_sample_t sample;
            if (state_snapshot(&state)) {
                sample = state.sample;
                ha_mqtt_publish(&sample);
            }
        }

        /* Rebuild the cached system diagnostics: the one blocking collector on
         * this task, and the reason the LVGL timer no longer calls one.
         *
         * It is bounded. The subsystem accessors are flag reads, the PMU goes
         * through its two-second cache and the firmware partitions are read
         * from the table the bootloader already parsed; the settings mutex is
         * deliberately NOT taken, because the UI-owned care values now come
         * from the half the LVGL task publishes (ui_debug_collect()). Worst
         * case is one short SEN66 mutex wait -- this is the task that owns that
         * mutex, so it can never be held against itself here -- and the 100 ms
         * PMU I2C timeout when the two-second cache has expired.
         *
         * It runs LAST, after the acquisition, the history push and the MQTT
         * publish, and the time it takes is subtracted from this iteration's
         * delay. That is what makes "it cannot move the 500 ms acquisition
         * cadence" a property of the code and not a hope: the loop period stays
         * SENSOR_POLL_PERIOD_MS, so the next read starts when it would have
         * anyway. A collection that somehow ran long only slows the loop; it
         * never removes the delay, so it cannot turn into a busy spin. */
        uint32_t poll_delay_ms = SENSOR_POLL_PERIOD_MS;

        if (now_us >= next_diag_refresh_us) {
            next_diag_refresh_us = now_us +
                                   (int64_t) DIAG_REFRESH_PERIOD_S * 1000000LL;

            const int64_t collect_start_us = esp_timer_get_time();
            diag_system_refresh();
            const uint32_t collect_ms =
                    (uint32_t) ((esp_timer_get_time() - collect_start_us + 999) /
                                1000);

            if (collect_ms + 1U < poll_delay_ms) {
                poll_delay_ms -= collect_ms;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(poll_delay_ms));
    }
}

/* -------------------------------------------------------------------------- */
/* Web and UI callbacks                                                       */
/* -------------------------------------------------------------------------- */

static void get_sample_for_web(air_sample_t *out) {
    if (out == NULL) {
        return;
    }

    app_state_t state;
    if (!state_snapshot(&state)) {
        air_sample_clear(out);
        return;
    }

    *out = state.sample;

    // The age refers to how old the sensor reading is, which stays meaningful
    // even when the sample only carries a fresh noise measurement.
    if (state.last_read_us > 0) {
        const int64_t age_us = esp_timer_get_time() - state.last_read_us;
        out->age_s = age_us > 0 ? (uint32_t) (age_us / 1000000LL) : 0U;
    }
}

static void status_message(char *buffer, size_t length) {
    if (buffer == NULL || length == 0U) {
        return;
    }

    app_state_t state;
    if (!state_snapshot(&state)) {
        strlcpy(buffer, T(STR_ST_UNAVAILABLE), length);
        return;
    }

    const uint32_t age_s = state.last_read_us > 0
                               ? (uint32_t) ((esp_timer_get_time() - state.last_read_us) /
                                             1000000LL)
                               : UINT32_MAX;

    if (!state.sensor_ok) {
        snprintf(buffer, length, "%s", T(STR_NO_SENSOR));
    } else if (!state.measuring) {
        strlcpy(buffer, T(STR_MEAS_STOPPED), length);
    } else if (!state.had_reading) {
        snprintf(buffer, length, "%s", T(STR_WARMING));
    } else if (age_s > SAMPLE_STALE_S) {
        snprintf(buffer, length, "%s", T(STR_NOT_RESPONDING));
    } else if (net_state() == NET_PORTAL) {
        snprintf(buffer, length, T(STR_SETUP_AT), net_ap_ssid());
    } else {
        buffer[0] = '\0';
    }
}

// -----------------------------------------------------------------------------
// Power-state log
//
// The panel state machine lives in ui.c, which cannot log: it includes nothing
// from ESP-IDF. This side asks for the state once per second and writes a line
// only when something changed, plus one a minute while the panel is not at
// full power. Two lines a minute are enough to answer "why is the screen still
// on": the state, the reason for the last transition, how long the panel has
// been idle, the configured timeout, the power source, whether the sleep
// command was actually sent, and what woke it up last.
// -----------------------------------------------------------------------------

static const char *power_state_name(uint8_t state) {
    switch (state) {
        case UI_PWR_DIMMED: return "dimmed";
        case UI_PWR_SLEEP:  return "sleep";
        default:            return "active";
    }
}

static const char *power_reason_name(uint8_t reason) {
    switch (reason) {
        case UI_REASON_TIMEOUT:     return "screen timeout";
        case UI_REASON_DIM_TIMEOUT: return "dim timeout";
        case UI_REASON_BATTERY:     return "battery";
        default:                    return "none";
    }
}

static const char *power_wake_name(uint8_t wake) {
    switch (wake) {
        case UI_WAKE_TOUCH:      return "touch";
        case UI_WAKE_USB:        return "usb";
        case UI_WAKE_BRIGHTNESS: return "brightness";
        case UI_WAKE_EXPLICIT:   return "explicit";
        default:                 return "none";
    }
}

static void power_state_log(void) {
    // 0xFF is not a power state: it forces the first line.
    static uint8_t last_state = 0xFF;
    static int64_t last_log_us = 0;
    static uint32_t last_shifts = 0;

    ui_power_debug_t power;
    ui_power_debug(&power);

    oled_care_stats_t care;
    ui_care_debug(&care);

    const int64_t now_us = esp_timer_get_time();

    const bool changed = (power.state != last_state);
    const bool shifted = (care.shifts != last_shifts);
    const bool heartbeat = (!changed && !shifted &&
                            power.state != UI_PWR_ACTIVE &&
                            (now_us - last_log_us) >= 60LL * 1000000LL);

    if (!changed && !shifted && !heartbeat) {
        return;
    }

    last_state = power.state;
    last_shifts = care.shifts;
    last_log_us = now_us;

    ESP_LOGI(TAG,
             "Power: %s (reason=%s, wake=%s, idle=%us, timeout=%us, %s, "
             "brightness=%u, dim=%u%%, care=%s, shift=%+d,%+d, shifts=%u, "
             "panel sleep sent=%d)",
             power_state_name(power.state),
             power_reason_name(power.reason),
             power_wake_name(power.wake),
             (unsigned) power.idle_s,
             (unsigned) power.timeout_s,
             power.on_battery ? "battery" : "external",
             (unsigned) power.brightness,
             (unsigned) power.dim_percent,
             power.care_enabled ? "on" : "off",
             (int) care.offset.x,
             (int) care.offset.y,
             (unsigned) care.shifts,
             power.panel_sleep_issued ? 1 : 0);
}

static void ui_timer_cb(lv_timer_t *timer) {
    (void) timer;

    app_state_t state;
    if (!state_snapshot(&state)) {
        return;
    }

    char time_string[8] = "--:--";
    const time_t now = time(NULL);
    if (now > VALID_EPOCH_MIN) {
        struct tm local_time;
        if (localtime_r(&now, &local_time) != NULL) {
            strftime(time_string, sizeof(time_string), "%H:%M", &local_time);
        }
    }

    char message[48];
    status_message(message, sizeof(message));

    ui_update(&state.sample);

    int battery_percent = -1;
    bool charging = false;
    pmu_status_t battery;
    if (pmu_available() && pmu_read(&battery) == ESP_OK && battery.present) {
        battery_percent = battery.percent;
        charging = battery.charging;
    }

    char ip[48] = "";
    const char *current_ip = net_ip();
    if (current_ip != NULL) {
        strlcpy(ip, current_ip, sizeof(ip));
    }

    ui_set_ip(ip);

    // One event per transition, not one per second. The LVGL tick is the only
    // place that already polls both, so it is where the change is noticed;
    // diag_record() is a short critical section and a fixed-size copy, which is
    // all the LVGL task should be doing here. A value that has not been seen
    // before records nothing: the initial state is not a transition, and an
    // unconfigured broker must not log an event on every boot.
    static bool net_known;
    static net_state_t net_last;
    static bool mqtt_known;
    static bool mqtt_last;

    const net_state_t ns = net_state();
    const bool mq = ha_mqtt_connected();

    if (net_known && ns != net_last) {
        if (ns == NET_CONNECTED) {
            diag_record(DIAG_CODE_NET_UP, DIAG_SEV_INFO, false, 0);
        } else if (ns == NET_PORTAL) {
            diag_record(DIAG_CODE_NET_PORTAL, DIAG_SEV_WARNING, false, 0);
        } else {
            diag_record(DIAG_CODE_NET_DOWN, DIAG_SEV_WARNING, false, 0);
        }
    }

    if (mqtt_known && mq != mqtt_last) {
        diag_record(mq ? DIAG_CODE_MQTT_UP : DIAG_CODE_MQTT_DOWN,
                    mq ? DIAG_SEV_INFO : DIAG_SEV_ERROR, false, 0);
    }

    net_known = true;
    net_last = ns;
    mqtt_known = true;
    mqtt_last = mq;

    // The diagnostics split in two, because the two halves are owned by
    // different tasks.
    //
    // This task owns the panel power state and the AMOLED care policy, so it
    // collects its own debug state (a handful of its own variables) and
    // publishes it: the diagnostics endpoints and the support bundle then read
    // THAT copy through diag_collect() instead of reaching into the LVGL
    // statics from another task.
    ui_debug_snapshot_t ui_debug;
    ui_debug_collect(&ui_debug);
    diag_publish_ui_debug(&ui_debug);

    // The System page reads the platform cache the sensor task fills (see
    // diag_system_refresh()), overlaid with the UI half just published.
    // diag_collect() is now two bounded struct copies and a counter read -- no
    // mutex with an infinite timeout, no I2C, no NVS -- so it is safe here and
    // safe while an OTA upload is running.
    //
    // The snapshot lives here rather than on the stack: this is the LVGL task,
    // whose stack is sized for rendering, not for a kilobyte struct.
    static diag_snapshot_t sys_snap;
    static uint8_t sys_ticks;

    if (sys_ticks == 0U) {
        diag_collect(&sys_snap);
        ui_set_system(&sys_snap);
    }

    sys_ticks = (uint8_t) ((sys_ticks + 1U) % SYS_SNAPSHOT_PERIOD_S);

    ui_set_status(time_string, ns == NET_CONNECTED, mq, message, battery_percent,
                  charging);
    ui_set_on_battery(state.on_battery);
    ui_tick_1s();

    power_state_log();

    // The UI is not merely built, it is running. This is the last mandatory
    // check of a pending image, and it is reported from the LVGL task: marking
    // the image valid writes NVS and otadata, so it happens in the confirmation
    // task instead (see boot_confirm_task).
    fw_boot_note(BOOT_COMPONENT_UI_TICK, true);
}

// Confirms (or abandons) a freshly installed image. Created by app_main only
// when the running image is in PENDING_VERIFY.
//
// Why a task: fw_boot_conclude() writes NVS and otadata, and the LVGL task must
// not be the one doing that (the same rule that keeps settings_save() out of
// the UI). It polls until the verdict stops being "still starting up", which is
// bounded by BOOT_CONFIRM_DEADLINE_MS.
static void boot_confirm_task(void *arg) {
    (void) arg;

    for (;;) {
        const boot_verdict_t verdict = fw_boot_verdict();

        if (verdict != BOOT_VERDICT_WAIT) {
            fw_boot_conclude();
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(200));
    }

    vTaskDelete(NULL);
}

/* -------------------------------------------------------------------------- */
/* Application startup                                                        */
/* -------------------------------------------------------------------------- */

void app_main(void) {
    // Boot validation first. It initializes NVS (idempotent, and it does not
    // erase on error, matching the settings policy), reads the update
    // diagnostics and works out whether THIS image still has to confirm itself
    // before the bootloader will stop treating a reset as a failure.
    fw_boot_begin();

    // Reads the running image back from its partition, so a candidate is always
    // compared against what is actually on the device rather than a constant.
    ESP_ERROR_CHECK(fw_ota_init());

    // The event log starts here, after fw_boot_begin() has worked out whether
    // this boot follows a rollback or is still pending confirmation, and before
    // anything that can fail has run. The first two entries describe why this
    // boot happened; every later entry is something that went right or wrong.
    diag_init();

    ESP_LOGI(TAG, "%s running on %s", FW_DEVICE_NAME, FW_PRODUCT_NAME);

    esp_err_t settings_err = settings_load();
    if (settings_err != ESP_OK) {
        // settings_load() leaves RAM defaults available on NVS errors.
        // Do not erase the NVS partition automatically.
        ESP_LOGE(TAG, "Settings load failed: %s; continuing with RAM defaults",
                 esp_err_to_name(settings_err));
    }

    // The configuration is usable either way: it loaded, or the defaults took
    // over and every consumer below has a coherent structure to read. Losing
    // the blob is not a reason to send a working image back.
    fw_boot_note(BOOT_COMPONENT_SETTINGS, true);

    // Before anything can accept a request: the optional upload token. With no
    // token stored this changes nothing (the panel stays open on purpose).
    (void) fw_auth_load();

    settings_t cfg;
    ESP_ERROR_CHECK(settings_snapshot(&cfg));

    i18n_set_lang(i18n_lang_from_code(cfg.lang));
    if (settings_apply_timezone(cfg.tz) != ESP_OK) {
        ESP_LOGW(TAG, "Unable to set timezone; using system default");
    }
    s_noise_offset_db = cfg.noise_offset_db;

    s_state_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_state_lock != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    air_sample_clear(&s_state.sample);
    strlcpy(s_state.recal_message, "", sizeof(s_state.recal_message));

    // Reserve display DMA buffers before networking and before an internal-RAM
    // fallback allocation for history.
    ESP_ERROR_CHECK(display_init());
    fw_boot_note(BOOT_COMPONENT_DISPLAY, true);

    s_hist = heap_caps_malloc(sizeof(air_history_t), MALLOC_CAP_SPIRAM);
    if (s_hist == NULL) {
        ESP_LOGW(TAG, "PSRAM history allocation failed; trying internal RAM after display init");
        s_hist = heap_caps_malloc(sizeof(air_history_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    ESP_ERROR_CHECK(s_hist != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    air_history_init(s_hist, 60);

    // The RTC is an optional peripheral: clock_from_rtc() and clock_to_rtc()
    // already tolerate its absence, and SNTP provides the time instead. A
    // missing or broken RTC must not take down the display, the sensor, the
    // microphone or the network.
    const esp_err_t rtc_err = rtc_pcf85063_init(display_i2c_bus());

    if (rtc_err != ESP_OK) {
        ESP_LOGW(TAG, "RTC unavailable (%s); time will come from NTP only",
                 esp_err_to_name(rtc_err));
        diag_record(DIAG_CODE_INIT_RTC, DIAG_SEV_WARNING, true,
                    (int32_t) rtc_err);
    }

    // Optional hardware is recorded, never decisive: a missing RTC, PMU, audio
    // codec, microphone or SEN66 leaves a perfectly usable device, and rolling
    // back to the previous firmware would not bring any of them back.
    fw_boot_note(BOOT_COMPONENT_RTC, rtc_err == ESP_OK);

    pmu_init(display_i2c_bus()); // The device can operate without the PMU.
    pmu_set_charge_current(500);
    fw_boot_note(BOOT_COMPONENT_PMU, pmu_available());

    if (!pmu_available()) {
        // Not an error: without a battery there is nothing to report, and the
        // device runs from USB. It is still worth one line in the log so a
        // bundle shows whether the PMU was ever seen.
        diag_record(DIAG_CODE_INIT_PMU, DIAG_SEV_WARNING, false, 0);
    }

    // Audio has two independent stages. The shared I2S clock core feeds both
    // the ES8311 speaker and the ES7210 microphones, but the microphone does
    // not need the ES8311 at all: when the output codec fails, the clock core
    // is kept running and the noise measurement still works.
    const esp_err_t sound_err = sound_init(display_i2c_bus());

    if (sound_err != ESP_OK) {
        ESP_LOGW(TAG, "Audio output unavailable (%s); audible alarm disabled",
                 esp_err_to_name(sound_err));
        diag_record(DIAG_CODE_INIT_AUDIO, DIAG_SEV_WARNING, true,
                    (int32_t) sound_err);
    }

    fw_boot_note(BOOT_COMPONENT_AUDIO, sound_err == ESP_OK);

    sound_set_volume(cfg.alarm_volume);

    if (sound_clocks_ready()) {
        const esp_err_t mic_err = mic_init(display_i2c_bus());

        if (mic_err != ESP_OK) {
            ESP_LOGW(TAG, "Microphone unavailable (%s); noise measurement disabled",
                     esp_err_to_name(mic_err));
            diag_record(DIAG_CODE_INIT_MIC, DIAG_SEV_WARNING, true,
                        (int32_t) mic_err);
        }

        fw_boot_note(BOOT_COMPONENT_MIC, mic_err == ESP_OK);
    } else {
        ESP_LOGW(TAG, "Shared I2S clocks unavailable; noise measurement disabled");
        diag_record(DIAG_CODE_INIT_MIC, DIAG_SEV_WARNING, false, 0);
        fw_boot_note(BOOT_COMPONENT_MIC, false);
    }

    clock_from_rtc();
    net_set_time_sync_cb(clock_to_rtc);

    bool sensor_started = false;
    esp_err_t sensor_err = sen66_init(true);
    if (sensor_err == ESP_OK) {
        sensor_configure();
        voc_state_restore();
        sensor_err = sen66_start();
        if (sensor_err == ESP_OK) {
            sensor_started = true;
            state_set_measurement_started();
        } else {
            ESP_LOGE(TAG, "SEN66 measurement start failed: %s", esp_err_to_name(sensor_err));
            sen66_deinit();
        }
    } else {
        ESP_LOGE(TAG, "SEN66 initialization failed: %s", esp_err_to_name(sensor_err));
    }

    if (!sensor_started) {
        state_set_sensor_offline();
        // The error code here is the one sen66_init() or sen66_start()
        // returned, which is what a bundle needs to tell a wiring problem
        // (ESP_ERR_NOT_FOUND) from a bus problem.
        diag_record(DIAG_CODE_INIT_SENSOR, DIAG_SEV_ERROR, true,
                    (int32_t) sensor_err);
    }

    fw_boot_note(BOOT_COMPONENT_SENSOR, sensor_started);

    s_sensor_cmd_queue = xQueueCreate(SENSOR_COMMAND_QUEUE_LEN, sizeof(sensor_cmd_t));
    ESP_ERROR_CHECK(s_sensor_cmd_queue != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    const ui_config_t ui_cfg = {
        .page_dwell_s = cfg.page_dwell_s,
        .pages_mask = cfg.pages_mask,
        .chart_span_min = cfg.chart_span_min,
        .brightness = cfg.brightness,
        .screen_timeout_s = cfg.screen_timeout_s,
        .dim_brightness_percent = cfg.dim_brightness_percent,
        .care_enabled = cfg.oled_care_enabled,
        .care_shift_interval_s = cfg.pixel_shift_interval_s,

        // The same window the sensor task uses to declare a measurement too old
        // to publish. The screen and the MQTT payload then agree on what
        // "current" means.
        .stale_after_s = SAMPLE_STALE_S,
    };

    lvgl_port_lock(0);
    ui_init(s_hist, &ui_cfg, display_set_brightness, display_set_sleep);
    const bool ui_timer_ok = lv_timer_create(ui_timer_cb, 1000, NULL) != NULL;
    if (!ui_timer_ok) {
        ESP_LOGE(TAG, "Unable to create UI timer");
    }
    lvgl_port_unlock();

    // The UI exists. Whether it is ALIVE is decided by BOOT_COMPONENT_UI_TICK,
    // which the timer callback reports on its first run: a UI that was built but
    // never ticks is exactly what this check is for.
    fw_boot_note(BOOT_COMPONENT_UI, ui_timer_ok);

    // One line at boot so a log is enough to know which AMOLED care profile is
    // running. The counters are in /api/state; nothing here repeats.
    ESP_LOGI(TAG,
             "AMOLED care: %s, pixel shift every %us, dim to %u%% of brightness "
             "(brightness=%u)",
             cfg.oled_care_enabled ? "on" : "off",
             (unsigned) cfg.pixel_shift_interval_s,
             (unsigned) cfg.dim_brightness_percent,
             (unsigned) cfg.brightness);

    ESP_ERROR_CHECK(net_init());
    ESP_ERROR_CHECK(net_start());

    // Register callbacks before starting the HTTP server so the first request
    // cannot race callback initialization.
    webcfg_set_co2_recal(recal_request, recal_status);
    webcfg_set_fan(fan_request);
    webcfg_set_fan_clean(fanclean_request);
    ESP_ERROR_CHECK(webcfg_start(get_sample_for_web));

    ha_mqtt_start();

    // Availability describes the device, not one of its sensors: it goes
    // online once the firmware is up and is taken offline by the MQTT last
    // will (or by an explicit stop). A failed SEN66 no longer marks the whole
    // device unavailable while the microphone and the rest keep working.
    ha_mqtt_set_available(true);

    if (pmu_available()) {
        pmu_status_t battery;
        if (pmu_read(&battery) == ESP_OK) {
            ESP_LOGI(TAG, "Battery: %s, %d%%, %u mV%s%s",
                     battery.present ? "present" : "absent",
                     battery.percent,
                     battery.millivolts,
                     battery.charging ? ", charging" : "",
                     battery.vbus ? ", USB connected" : "");
        }

        uint16_t input_limit_ma = 0;
        uint16_t charge_limit_ma = 0;
        if (pmu_charge_limits(&input_limit_ma, &charge_limit_ma) == ESP_OK) {
            ESP_LOGI(TAG, "PMU limits: USB input %u mA, charge %u mA",
                     input_limit_ma, charge_limit_ma);
        }
    }

    const BaseType_t task_result = xTaskCreatePinnedToCore(
        sensor_task,
        "sen66",
        4096,
        NULL,
        5,
        NULL,
        1
    );

    ESP_ERROR_CHECK(task_result == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);

    // The application's own services are up: the web server is listening, the
    // sensor command queue exists and its task is running. Wi-Fi and MQTT are
    // deliberately NOT part of this: a broker that is down must never send a
    // working image back.
    fw_boot_note(BOOT_COMPONENT_SERVICES, true);

    ESP_LOGI(TAG, "Startup complete (internal heap free: %u KB, PSRAM free: %u KB)",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024U));

    // Only a freshly installed image has something to confirm. The task waits
    // for the mandatory checks (the UI timer reports itself on its first tick),
    // then either confirms the image or abandons it. It is a task and not this
    // one because confirming writes NVS and otadata, and the UI task must never
    // be the one that does that.
    fw_boot_info_t boot;
    fw_boot_info(&boot);

    if (boot.pending_verify) {
        const BaseType_t confirm_result = xTaskCreate(boot_confirm_task,
                                                      "fwconfirm",
                                                      3072,
                                                      NULL,
                                                      3,
                                                      NULL);
        if (confirm_result != pdPASS) {
            ESP_LOGE(TAG, "Unable to create the confirmation task; %s stays "
                          "pending and the next reset will abandon it",
                     boot.running_slot);
        }
    }
}
