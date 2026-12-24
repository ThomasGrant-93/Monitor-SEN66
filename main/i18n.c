#include "i18n.h"

#include <string.h>

static lang_t s_lang = LANG_EN;

// Column order: ES, EN, DE, RU.
static const char *const TBL[STR_COUNT][LANG_COUNT] = {
    [STR_PAGE_GASES] = {"Gases", "Gases", "Gase", "Газы"},
    [STR_PAGE_CLIMATE] = {"Clima", "Climate", "Klima", "Климат"},
    [STR_PAGE_NOISE] = {"Ruido", "Noise", "Lärm", "Шум"},
    [STR_ALL_OK] = {
        "todo en orden", "all clear", "alles in Ordnung",
        "всё в норме"
    },
    [STR_DRIVEN_BY] = {
        "manda el %s", "driven by %s", "bestimmt durch %s",
        "определяется: %s"
    },
    [STR_WAITING] = {
        "esperando datos", "waiting for data", "warte auf Daten",
        "ожидание данных"
    },
    [STR_GAS_HINT] = {
        "100 = ambiente habitual", "100 = typical air",
        "100 = normale Umgebung", "100 = обычный воздух"
    },
    [STR_NO_SENSOR] = {
        "sin sensor - revisa el I2C", "no sensor - check I2C",
        "kein Sensor - I2C prüfen", "нет датчика - проверьте I2C"
    },
    [STR_WARMING] = {
        "sensor calentando", "sensor warming up",
        "Sensor heizt auf", "датчик прогревается"
    },
    [STR_NOT_RESPONDING] = {
        "sensor no responde", "sensor not responding",
        "Sensor antwortet nicht", "датчик не отвечает"
    },
    [STR_SETUP_AT] = {
        "configura en %s", "set up at %s", "einrichten unter %s",
        "настройте по адресу %s"
    },
    [STR_NO_WIFI] = {"sin wifi", "no wifi", "kein WLAN", "нет Wi-Fi"},
    [STR_ST_UNAVAILABLE] = {
        "estado no disponible", "state unavailable", "Status nicht verfügbar",
        "нет данных о состоянии"
    },
    [STR_MEAS_STOPPED] = {
        "medicion parada", "measurement stopped", "Messung gestoppt",
        "измерение остановлено"
    },
    [STR_LBL_TEMP] = {"Temp", "Temp", "Temp", "Темп."},
    [STR_LBL_HUM] = {"Humedad", "Humidity", "Feuchte", "Влажность"},
    [STR_PAGE_OVERVIEW] = {"Resumen", "Overview", "Übersicht", "Обзор"},
    [STR_PAGE_PARTICLES] = {"Particulas", "Particles", "Partikel", "Частицы"},
    [STR_PAGE_ENVIRONMENT] = {"Entorno", "Environment", "Umgebung", "Среда"},
    [STR_PAGE_HISTORY] = {"Historial", "History", "Verlauf", "История"},
    [STR_PAGE_SYSTEM] = {"Sistema", "System", "System", "Система"},
    [STR_ADV_VENTILATE] = {"ventilar", "ventilate", "lüften", "проветрить"},
    [STR_NOISE_NOTE] = {
        "nivel indicativo, no calibrado", "indicative level, not calibrated",
        "Richtwert, nicht kalibriert", "ориентировочно, не калибровано"
    },
    [STR_LBL_MIC] = {"Micro", "Mic", "Mikro", "Микрофон"},
    [STR_LBL_AUDIO] = {"Audio", "Audio", "Audio", "Аудио"},
    [STR_LBL_HEAP] = {"Memoria", "Heap", "Heap", "Память"},
    [STR_LBL_UPDATE] = {"Actualizacion", "Update", "Update", "Обновление"},
    [STR_LBL_NOW] = {"ahora", "now", "jetzt", "сейчас"},
    // "low"/"high" as words, not "min"/"max": the History page already shows
    // the window as "60 min", and in Spanish, German and Russian the
    // abbreviation for minimum is the same word as the unit, which read as two
    // different "min" values on the same page.
    [STR_LBL_LO] = {"bajo", "low", "tief", "низ"},
    [STR_LBL_HI] = {"alto", "high", "hoch", "верх"},
    [STR_LBL_MIN] = {"min", "min", "min", "мин"},
    [STR_ST_OK] = {"ok", "ok", "ok", "ок"},
    [STR_ST_WARN] = {"aviso", "warn", "warn", "предуп"},
    [STR_ST_OFF] = {"apagado", "off", "aus", "выкл"},
    [STR_ST_NA] = {"n/d", "n/a", "n/v", "н/д"},
    [STR_ST_STALE] = {"antiguo", "stale", "veraltet", "устарело"},
    // History, per series: no valid slot at all vs. a window that is only
    // partly filled. Only the first is "no data".
    [STR_HIST_GAP] = {"sin datos", "no data", "keine Daten", "нет данных"},
    [STR_HIST_PARTIAL] = {"parcial", "partial", "teilweise", "частично"},
};

// Air quality levels: ES, EN, DE, RU.
static const char *const NIVELES[AIR_LVL_COUNT][LANG_COUNT] = {
    {"BUENO", "GOOD", "GUT", "ХОРОШО"},
    {"ACEPTABLE", "FAIR", "MÄSSIG", "ПРИЕМЛЕМО"},
    {"REGULAR", "MODERATE", "MITTEL", "СРЕДНЕ"},
    {"MALO", "POOR", "SCHLECHT", "ПЛОХО"},
    {"MUY MALO", "VERY POOR", "SEHR SCHLECHT", "ОЧЕНЬ ПЛОХО"},
};

static const char *const METRICAS[AIR_METRIC_COUNT][LANG_COUNT] = {
    [AIR_PM1] = {"PM1.0", "PM1.0", "PM1.0", "PM1.0"},
    [AIR_PM25] = {"PM2.5", "PM2.5", "PM2.5", "PM2.5"},
    [AIR_PM4] = {"PM4.0", "PM4.0", "PM4.0", "PM4.0"},
    [AIR_PM10] = {"PM10", "PM10", "PM10", "PM10"},
    [AIR_HUM] = {"Humedad", "Humidity", "Feuchte", "Влажность"},
    [AIR_TEMP] = {"Temperatura", "Temperature", "Temperatur", "Температура"},
    [AIR_VOC] = {"VOC", "VOC", "VOC", "ЛОС"},
    [AIR_NOX] = {"NOx", "NOx", "NOx", "NOx"},
    [AIR_CO2] = {"CO2", "CO2", "CO2", "CO2"},
    [AIR_NOISE] = {"Ruido", "Noise", "Lärm", "Шум"},
};

void i18n_set_lang(lang_t lang) {
    if (lang >= 0 && lang < LANG_COUNT) {
        s_lang = lang;
    }
}

lang_t i18n_get_lang(void) {
    return s_lang;
}

const char *i18n_lang_code(lang_t lang) {
    switch (lang) {
        case LANG_EN: return "en";
        case LANG_DE: return "de";
        case LANG_RU: return "ru";
        default: return "es";
    }
}

lang_t i18n_lang_from_code(const char *code) {
    if (!code) return LANG_EN;
    if (strncmp(code, "es", 2) == 0) return LANG_ES;
    if (strncmp(code, "de", 2) == 0) return LANG_DE;
    if (strncmp(code, "ru", 2) == 0) return LANG_RU;
    return LANG_EN;
}

const char *T(str_id_t id) {
    if (id < 0 || id >= STR_COUNT) return "?";
    return TBL[id][s_lang];
}

const char *i18n_level(air_level_t lvl) {
    if (lvl < 0 || lvl >= AIR_LVL_COUNT) return "---";
    return NIVELES[lvl][s_lang];
}

const char *i18n_metric(air_metric_t m) {
    if (m < 0 || m >= AIR_METRIC_COUNT) return "?";
    return METRICAS[m][s_lang];
}
