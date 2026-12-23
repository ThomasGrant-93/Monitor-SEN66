// UI text in several languages.
//
// Pure logic, no ESP-IDF and no LVGL: firmware and simulator share it.
//
// CAREFUL about what is written here: the LVGL Montserrat fonts only carry
// ASCII (0x20-0x7F) plus the degree sign. German needs ÄÖÜäöüß, which live in
// a separate fallback font (see fonts/). Spanish is deliberately written
// WITHOUT accents: "Particulas", not "Partículas".
#pragma once

#include "air.h"

typedef enum { LANG_ES = 0, LANG_EN, LANG_DE, LANG_RU, LANG_COUNT } lang_t;

typedef enum {
    STR_PAGE_GASES, // "Gases"
    STR_PAGE_CLIMATE, // "Clima"
    STR_PAGE_NOISE, // "Ruido"
    STR_ALL_OK, // "todo en orden" (Spanish for "all clear")
    STR_DRIVEN_BY, // "manda el %s"  (takes a %s)  [Spanish for "driven by %s"]
    STR_WAITING, // "esperando datos"  [Spanish for "waiting for data"]
    STR_GAS_HINT, // "100 = ambiente habitual"  [Spanish for "100 = typical air"]
    STR_NO_SENSOR, // "sin sensor - revisa el I2C"  [Spanish for "no sensor - check I2C"]
    STR_WARMING, // "sensor calentando"  [Spanish for "sensor warming up"]
    STR_NOT_RESPONDING, // "sensor no responde"  [Spanish for "sensor not responding"]
    STR_SETUP_AT, // "configura en %s"  (takes a %s)  [Spanish for "set up at %s"]
    STR_NO_WIFI, // "sin wifi"  [Spanish for "no wifi"]
    STR_LBL_TEMP, // short temperature label
    STR_LBL_HUM, // short humidity label
    STR_COUNT,
} str_id_t;

void i18n_set_lang(lang_t lang);

lang_t i18n_get_lang(void);

const char *i18n_lang_code(lang_t lang); // "es", "en", "de", "ru"
lang_t i18n_lang_from_code(const char *code);

// Text in the active language.
const char *T(str_id_t id);

// Name of the air quality level in the active language.
const char *i18n_level(air_level_t lvl);

// Name of a metric. Particulate metrics are not translated (PM2.5 is PM2.5
// everywhere); the others are.
const char *i18n_metric(air_metric_t m);
