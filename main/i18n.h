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

    // The status line, for the two states that have no measurement to talk
    // about: the shared state cannot be read at all, and the sensor has been
    // stopped on purpose. Both are shown on the panel, so both are translated.
    STR_ST_UNAVAILABLE, // "state unavailable"
    STR_MEAS_STOPPED, // "measurement stopped"

    STR_LBL_TEMP, // short temperature label
    STR_LBL_HUM, // short humidity label

    // Page titles. One per page, shown at the top of the composition.
    STR_PAGE_OVERVIEW, // "Overview"
    STR_PAGE_PARTICLES, // "Particles"
    STR_PAGE_ENVIRONMENT, // "Environment"
    STR_PAGE_HISTORY, // "History"
    STR_PAGE_SYSTEM, // "System"

    // Overview advice. Only shown when a measurement justifies it; the
    // thresholds are the existing air quality level bands, not new ones.
    STR_ADV_VENTILATE, // "ventilate"

    // Environment: the microphone is not a calibrated meter (no A-weighting,
    // a floor of about 43 dB), so the page says so instead of implying a
    // laboratory measurement.
    STR_NOISE_NOTE, // "indicative level, not calibrated"

    // Short technical labels for the system page and the history statistics.
    STR_LBL_MIC, // "Mic"
    STR_LBL_AUDIO, // "Audio"
    STR_LBL_HEAP, // "Heap"
    STR_LBL_UPDATE, // "Update"
    STR_LBL_NOW, // "now"
    STR_LBL_LO, // "lo"  (minimum of the window)
    STR_LBL_HI, // "hi"  (maximum of the window)
    STR_LBL_MIN, // "min" (unit: minutes)

    // Subsystem states. Words, not just colour: nothing is communicated by
    // colour alone.
    STR_ST_OK, // "ok"
    STR_ST_WARN, // "warn"
    STR_ST_OFF, // "off"
    STR_ST_NA, // "n/a"
    STR_ST_STALE, // "stale" (reading older than stale_after_s)

    // History: per series, and they are different states. GAP is "no valid
    // slot at all"; PARTIAL is a window that is only partly filled, which is
    // the normal state of a device that was just started and must NOT be
    // reported as having no data.
    STR_HIST_GAP, // "no data"
    STR_HIST_PARTIAL, // "partial"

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
