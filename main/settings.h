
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

    uint8_t pages_mask;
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
} settings_t;


/*
 * Инициализация настроек значениями по умолчанию.
 * Допускается передача NULL.
 */
void settings_defaults(settings_t *settings);


/*
 * Проверка строки POSIX TZ.
 *
 * Accepta las cadenas ya usadas por el proyecto y variantes POSIX válidas
 * sin caracteres de control.
 */
bool settings_timezone_valid(const char *tz);


/*
 * Aplicación del TZ al proceso actual.
 *
 * Solo afecta a la representación local del tiempo; no toca RTC ni UTC.
 */
esp_err_t settings_apply_timezone(const char *tz);


/*
 * Загрузка настроек из NVS.
 *
 * При отсутствии сохранённой конфигурации возвращает ESP_OK
 * и оставляет значения по умолчанию.
 *
 * При повреждении или неподдерживаемой версии конфигурации
 * возвращает ошибку, не стирая NVS.
 */
esp_err_t settings_load(void);


/*
 * Сохранение текущих настроек в NVS.
 */
esp_err_t settings_save(void);


/*
 * Получение указателя на глобальную структуру настроек.
 *
 * Оставлено для обратной совместимости.
 * Не обеспечивает синхронизацию при прямом изменении полей.
 */
settings_t *settings_get(void);


/*
 * Получение согласованной копии настроек.
 */
esp_err_t settings_snapshot(settings_t *out);


/*
 * Замена глобальной структуры настроек.
 *
 * Изменения сохраняются в RAM.
 * Для записи во Flash необходимо вызвать settings_save().
 */
esp_err_t settings_set(const settings_t *settings);


/*
 * Сохранение состояния VOC-алгоритма в NVS.
 */
esp_err_t settings_save_voc_state(const void *state, size_t len);


/*
 * Загрузка состояния VOC-алгоритма из NVS.
 *
 * Размер загруженного состояния должен совпадать с len.
 */
esp_err_t settings_load_voc_state(void *state, size_t len);


/*
 * Проверка видимости страницы.
 */
static inline bool settings_page_visible(
    const settings_t *settings,
    int page
) {
    if (settings == NULL || page < 0 || page >= SETTINGS_PAGES) {
        return false;
    }

    return (settings->pages_mask & (uint8_t)(1U << page)) != 0U;
}
