#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// -----------------------------------------------------------------------------
// Air quality metrics
// -----------------------------------------------------------------------------

typedef enum {
    AIR_PM1 = 0, // µg/m³
    AIR_PM25, // µg/m³
    AIR_PM4, // µg/m³
    AIR_PM10, // µg/m³
    AIR_HUM, // %RH
    AIR_TEMP, // °C
    AIR_VOC, // Sensirion VOC index (1..500, 100 = typical environment)
    AIR_NOX, // Sensirion NOx index (1..500, 1 = typical environment)
    AIR_CO2, // ppm
    AIR_NOISE, // Approximate dB(A); excluded from overall air quality
    AIR_METRIC_COUNT,

    AIR_METRIC_UNKNOWN = AIR_METRIC_COUNT,
} air_metric_t;

// -----------------------------------------------------------------------------
// Air quality levels
//
// Five ordered levels from best to worst, followed by unknown.
// -----------------------------------------------------------------------------

typedef enum {
    AIR_LVL_GOOD = 0,
    AIR_LVL_FAIR,
    AIR_LVL_MODERATE,
    AIR_LVL_POOR,
    AIR_LVL_BAD,
    AIR_LVL_COUNT,

    AIR_LVL_UNKNOWN = AIR_LVL_COUNT,
} air_level_t;

// -----------------------------------------------------------------------------
// Measurement sample
// -----------------------------------------------------------------------------

typedef struct {
    // Current value of each metric. NAN means "not available".
    //
    // Availability is per metric, because different metrics come from
    // different subsystems: the air quality values come from the SEN66 while
    // AIR_NOISE comes from the microphone. A sample can therefore carry a
    // fresh noise value with every air quality metric unavailable.
    float v[AIR_METRIC_COUNT];

    // True after at least one successful air quality sensor measurement.
    // It gates the overall air quality level, not the individual metrics.
    bool valid;

    // Seconds since the last successful sensor measurement.
    uint32_t age_s;
} air_sample_t;

// Initialize all metric values to NAN and mark the sample invalid.
void air_sample_clear(air_sample_t *s);

// -----------------------------------------------------------------------------
// Metric metadata
// -----------------------------------------------------------------------------

// Stable metric identifiers used in MQTT and web API JSON.
const char *air_metric_key(air_metric_t m);

// Human-readable labels.
const char *air_metric_label(air_metric_t m);

// UI-friendly units (ASCII only).
// Used by LVGL fonts that do not contain all Unicode symbols.
const char *air_metric_unit_ui(air_metric_t m);

// Home Assistant units (UTF-8).
const char *air_metric_unit_ha(air_metric_t m);

// Number of decimal places used to display a metric.
int air_metric_decimals(air_metric_t m);

// -----------------------------------------------------------------------------
// Air quality classification
// -----------------------------------------------------------------------------

// Classify a metric value.
//
// Contaminants use increasing threshold bands.
// Temperature and humidity are classified by their distance
// from the comfort range.
//
// Returns AIR_LVL_UNKNOWN for invalid metrics or non-finite values.
air_level_t air_level(air_metric_t m, float value);

// Human-readable level description.
const char *air_level_text(air_level_t lvl);

// RGB888 color associated with an air quality level.
uint32_t air_level_color(air_level_t lvl);

// -----------------------------------------------------------------------------
// Overall air quality
// -----------------------------------------------------------------------------

// Returns the worst level among:
// CO2, PM2.5, PM10, VOC and NOx.
//
// Temperature and humidity are excluded because they represent comfort,
// not air pollution. Noise is also excluded.
//
// Invalid samples return AIR_LVL_UNKNOWN.
air_level_t air_overall(const air_sample_t *s);

// Returns the metric responsible for the overall air quality level.
//
// Tie-breaking priority:
// CO2 > PM2.5 > PM10 > VOC > NOx.
//
// Returns AIR_METRIC_UNKNOWN if no valid metric is available.
air_metric_t air_overall_driver(const air_sample_t *s);

// -----------------------------------------------------------------------------
// Gauge configuration
// -----------------------------------------------------------------------------

// Minimum value displayed by a metric gauge.
float air_gauge_min(air_metric_t m);

// Maximum value displayed by a metric gauge.
float air_gauge_max(air_metric_t m);
