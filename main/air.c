#include "air.h"

#include <math.h>
#include <stddef.h>

// -----------------------------------------------------------------------------
// Classification thresholds
//
// Contaminants:
// Four thresholds define five ordered quality levels.
//
// CO2:
// Indoor ventilation quality bands.
//
// Particulate matter:
// Thresholds inspired by the European Air Quality Index (EAQI).
//
// VOC / NOx:
// Sensirion relative indices. VOC index 100 and NOx index 1 represent
// the typical environment learned by the sensor.
//
// Comfort metrics:
// Temperature and humidity are classified by their distance from
// the ideal range, rather than by assuming that higher is always worse.
// -----------------------------------------------------------------------------

typedef struct {
    bool comfort;

    // Increasing contaminant thresholds.
    float b[4];

    // Ideal range for comfort metrics.
    float ideal_lo;
    float ideal_hi;

    // Width of each comfort band outside the ideal range.
    float step;
} band_t;

static const band_t k_bands[AIR_METRIC_COUNT] = {
    [AIR_PM1] = {
        .b = {10, 20, 25, 50}
    },
    [AIR_PM25] = {
        .b = {10, 20, 25, 50}
    },
    [AIR_PM4] = {
        .b = {20, 40, 50, 100}
    },
    [AIR_PM10] = {
        .b = {20, 40, 50, 100}
    },
    [AIR_VOC] = {
        .b = {150, 250, 400, 450}
    },
    [AIR_NOX] = {
        .b = {20, 150, 300, 400}
    },
    [AIR_CO2] = {
        .b = {800, 1000, 1400, 2000}
    },

    // Noise: quiet library, conversation, street, uncomfortable.
    [AIR_NOISE] = {
        .b = {45, 55, 65, 75}
    },

    [AIR_HUM] = {
        .comfort = true,
        .ideal_lo = 40,
        .ideal_hi = 60,
        .step = 10
    },

    [AIR_TEMP] = {
        .comfort = true,
        .ideal_lo = 19,
        .ideal_hi = 25,
        .step = 3
    },
};

// Metrics included in the overall air quality indicator.
//
// The order also defines tie-breaking priority:
// CO2 > PM2.5 > PM10 > VOC > NOx.
static const air_metric_t k_overall[] = {
    AIR_CO2,
    AIR_PM25,
    AIR_PM10,
    AIR_VOC,
    AIR_NOX
};

// -----------------------------------------------------------------------------
// Sample initialization
// -----------------------------------------------------------------------------

void air_sample_clear(air_sample_t *s)
{
    if (s == NULL) {
        return;
    }

    for (int i = 0; i < AIR_METRIC_COUNT; i++) {
        s->v[i] = NAN;
    }

    s->valid = false;
    s->age_s = 0;
}

// -----------------------------------------------------------------------------
// Metric metadata
// -----------------------------------------------------------------------------

const char *air_metric_key(air_metric_t m)
{
    switch (m) {
        case AIR_PM1:    return "pm1";
        case AIR_PM25:   return "pm25";
        case AIR_PM4:    return "pm4";
        case AIR_PM10:   return "pm10";
        case AIR_HUM:    return "humidity";
        case AIR_TEMP:   return "temperature";
        case AIR_VOC:    return "voc";
        case AIR_NOX:    return "nox";
        case AIR_CO2:    return "co2";
        case AIR_NOISE:  return "noise";

        default:
            return "?";
    }
}

const char *air_metric_label(air_metric_t m)
{
    switch (m) {
        case AIR_PM1:    return "PM1.0";
        case AIR_PM25:   return "PM2.5";
        case AIR_PM4:    return "PM4.0";
        case AIR_PM10:   return "PM10";
        case AIR_HUM:    return "Humidity";
        case AIR_TEMP:   return "Temperature";
        case AIR_VOC:    return "VOC";
        case AIR_NOX:    return "NOx";
        case AIR_CO2:    return "CO2";
        case AIR_NOISE:  return "Noise";

        default:
            return "?";
    }
}

const char *air_metric_unit_ui(air_metric_t m)
{
    switch (m) {
        case AIR_PM1:
        case AIR_PM25:
        case AIR_PM4:
        case AIR_PM10:
            return "ug/m3";

        case AIR_HUM:
            return "%";

        case AIR_TEMP:
            return "C";

        case AIR_VOC:
        case AIR_NOX:
            return "idx";

        case AIR_CO2:
            return "ppm";

        case AIR_NOISE:
            return "dB";

        default:
            return "";
    }
}

const char *air_metric_unit_ha(air_metric_t m)
{
    switch (m) {
        case AIR_PM1:
        case AIR_PM25:
        case AIR_PM4:
        case AIR_PM10:
            return "µg/m³";

        case AIR_HUM:
            return "%";

        case AIR_TEMP:
            return "°C";

        case AIR_VOC:
        case AIR_NOX:
            return "";

        case AIR_CO2:
            return "ppm";

        case AIR_NOISE:
            return "dB";

        default:
            return "";
    }
}

int air_metric_decimals(air_metric_t m)
{
    switch (m) {
        case AIR_CO2:
        case AIR_VOC:
        case AIR_NOX:
        case AIR_NOISE:
            return 0;

        case AIR_PM1:
        case AIR_PM25:
        case AIR_PM4:
        case AIR_PM10:
        case AIR_HUM:
        case AIR_TEMP:
            return 1;

        default:
            return 1;
    }
}

// -----------------------------------------------------------------------------
// Metric classification
// -----------------------------------------------------------------------------

air_level_t air_level(air_metric_t m, float value)
{
    if (m < 0 || m >= AIR_METRIC_COUNT || !isfinite(value)) {
        return AIR_LVL_UNKNOWN;
    }

    const band_t *b = &k_bands[m];

    // Comfort classification.
    if (b->comfort) {
        if (b->step <= 0.0f) {
            return AIR_LVL_UNKNOWN;
        }

        float distance = 0.0f;

        if (value < b->ideal_lo) {
            distance = b->ideal_lo - value;
        } else if (value > b->ideal_hi) {
            distance = value - b->ideal_hi;
        }

        if (distance == 0.0f) {
            return AIR_LVL_GOOD;
        }

        // One step outside the ideal range is FAIR.
        // Exact step boundaries belong to the next worse level.
        //
        // Limit the distance before converting to int to avoid overflow.
        const float bad_threshold =
            b->step * (float)(AIR_LVL_BAD - 1);

        if (distance >= bad_threshold) {
            return AIR_LVL_BAD;
        }

        const int level = (int)(distance / b->step) + 1;

        return (air_level_t)level;
    }

    // Contaminant classification.
    for (int i = 0; i < 4; i++) {
        if (value < b->b[i]) {
            return (air_level_t)i;
        }
    }

    return AIR_LVL_BAD;
}

// -----------------------------------------------------------------------------
// Level metadata
// -----------------------------------------------------------------------------

const char *air_level_text(air_level_t lvl)
{
    switch (lvl) {
        case AIR_LVL_GOOD:     return "GOOD";
        case AIR_LVL_FAIR:     return "FAIR";
        case AIR_LVL_MODERATE: return "MODERATE";
        case AIR_LVL_POOR:     return "POOR";
        case AIR_LVL_BAD:      return "VERY POOR";

        default:
            return "---";
    }
}

uint32_t air_level_color(air_level_t lvl)
{
    switch (lvl) {
        case AIR_LVL_GOOD:
            return 0x22C55E;  // Green

        case AIR_LVL_FAIR:
            return 0xA3E635;  // Lime

        case AIR_LVL_MODERATE:
            return 0xFACC15;  // Yellow

        case AIR_LVL_POOR:
            return 0xF97316;  // Orange

        case AIR_LVL_BAD:
            return 0xEF4444;  // Red

        default:
            return 0x475569;  // Gray
    }
}

// -----------------------------------------------------------------------------
// Overall air quality
// -----------------------------------------------------------------------------

// Find the worst valid metric and optionally return its classification.
//
// Returns AIR_METRIC_UNKNOWN if the sample is NULL, invalid or contains
// no valid overall air quality metrics.
static air_metric_t air_overall_find(
    const air_sample_t *s,
    air_level_t *level_out)
{
    if (level_out != NULL) {
        *level_out = AIR_LVL_UNKNOWN;
    }

    if (s == NULL || !s->valid) {
        return AIR_METRIC_UNKNOWN;
    }

    air_level_t worst = AIR_LVL_UNKNOWN;
    air_metric_t driver = AIR_METRIC_UNKNOWN;

    for (size_t i = 0; i < sizeof(k_overall) / sizeof(k_overall[0]); i++) {
        const air_metric_t m = k_overall[i];
        const air_level_t level = air_level(m, s->v[m]);

        if (level == AIR_LVL_UNKNOWN) {
            continue;
        }

        // Strict comparison preserves the priority order in k_overall.
        if (worst == AIR_LVL_UNKNOWN || level > worst) {
            worst = level;
            driver = m;
        }
    }

    if (level_out != NULL) {
        *level_out = worst;
    }

    return driver;
}

air_level_t air_overall(const air_sample_t *s)
{
    air_level_t level;

    air_overall_find(s, &level);

    return level;
}

air_metric_t air_overall_driver(const air_sample_t *s)
{
    return air_overall_find(s, NULL);
}

// -----------------------------------------------------------------------------
// Gauge configuration
// -----------------------------------------------------------------------------

float air_gauge_min(air_metric_t m)
{
    switch (m) {
        case AIR_CO2:
            return 400.0f;  // Typical outdoor CO2 baseline.

        case AIR_NOISE:
            return 30.0f;   // Fan noise establishes the approximate floor.

        case AIR_TEMP:
            return 0.0f;

        default:
            return 0.0f;
    }
}

float air_gauge_max(air_metric_t m)
{
    switch (m) {
        case AIR_PM1:
        case AIR_PM25:
            return 60.0f;

        case AIR_PM4:
        case AIR_PM10:
            return 120.0f;

        case AIR_HUM:
            return 100.0f;

        case AIR_TEMP:
            return 40.0f;

        case AIR_VOC:
        case AIR_NOX:
            return 500.0f;

        case AIR_CO2:
            return 2400.0f;

        case AIR_NOISE:
            return 90.0f;

        default:
            return 100.0f;
    }
}
