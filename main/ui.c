#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "lvgl.h"
#include "fonts/fonts.h"
#include "i18n.h"

#define SCR_W 466
#define SCR_H 466
#define CHART_POINTS 60

// Keep all UI elements away from the curved display edges.
#define EDGE 34

// Large gauge diameter.
#define RING_D 380

// The noise page is last to preserve existing pages_mask bit assignments.
enum {
    PAGE_SUMMARY = 0,
    PAGE_CO2,
    PAGE_PM,
    PAGE_GAS,
    PAGE_CLIMATE,
    PAGE_NOISE
};

// -----------------------------------------------------------------------------
// Gauge
// -----------------------------------------------------------------------------

typedef struct {
    lv_obj_t *arc;
    lv_obj_t *value;
    lv_obj_t *unit;
    lv_obj_t *caption;
} gauge_t;

// -----------------------------------------------------------------------------
// Global UI state
// -----------------------------------------------------------------------------

static air_history_t *s_hist;
static ui_config_t s_cfg;

static void (*s_set_brightness)(uint8_t);

static void (*s_set_sleep)(bool);

static lv_obj_t *s_tv;
static lv_obj_t *s_status_time;
static lv_obj_t *s_status_msg;
static lv_obj_t *s_status_net;
static lv_obj_t *s_status_bat;

// Idle view displayed when the user is inactive.
static lv_obj_t *s_idle_panel;
static lv_obj_t *s_idle_val[AIR_METRIC_COUNT];
static lv_obj_t *s_idle_level;
static lv_obj_t *s_idle_noise_name;
static lv_obj_t *s_idle_ip;

static bool s_idle_shown;
static lv_obj_t *s_dots[UI_PAGE_COUNT];

// Page index -> tileview column. -1 means hidden.
static int s_page_col[UI_PAGE_COUNT];

static int s_cols;
static int s_cur_col;

// Gauges.
static gauge_t s_g_summary;
static gauge_t s_g_co2;
static gauge_t s_g_pm;
static gauge_t s_g_voc;
static gauge_t s_g_nox;
static gauge_t s_g_noise;

// Summary page.
static lv_obj_t *s_sum_center;
static lv_obj_t *s_sum_sub;
static lv_obj_t *s_sum_name[4];
static lv_obj_t *s_sum_val[4];

// PM page.
static lv_obj_t *s_pm_level;
static lv_obj_t *s_pm_name[3];
static lv_obj_t *s_pm_val[3];

// CO2 page.
static lv_obj_t *s_co2_level;
static lv_obj_t *s_co2_chart;
static lv_chart_series_t *s_co2_ser;

// PM chart.
static lv_obj_t *s_pm_chart;
static lv_chart_series_t *s_pm_ser;

// Noise page.
static lv_obj_t *s_noise_level;
static lv_obj_t *s_noise_chart;
static lv_chart_series_t *s_noise_ser;

// Climate page.
static lv_obj_t *s_cl_temp;
static lv_obj_t *s_cl_hum;
static lv_obj_t *s_cl_chart;
static lv_chart_series_t *s_cl_ser;
static lv_chart_series_t *s_cl_ser_hum;

// Gas page.
static lv_obj_t *s_gas_chart;
static lv_chart_series_t *s_gas_ser_voc;
static lv_chart_series_t *s_gas_ser_nox;

// Idle and power management.
static uint32_t s_idle_s;
static bool s_on_battery;
static bool s_inv_off;

// Panel power state. A single state machine instead of several flags: ACTIVE
// shows it in full, DIMMED shows it at the night brightness and SLEEP stops
// drawing and puts the controller to sleep.
typedef enum {
    UI_PWR_ACTIVE = 0,
    UI_PWR_DIMMED,
    UI_PWR_SLEEP
} ui_pwr_t;

static ui_pwr_t s_pwr;

#define UI_BATTERY_TIMEOUT_S 30

// Extra idle seconds after dimming before the panel is put to sleep.
// On battery DIMMED is skipped: it goes straight to sleep.
#define UI_SLEEP_AFTER_DIM_S 30

// Activity window: LVGL refreshes its inactivity counter on every touch, even
// with invalidation disabled, so "a touch just happened" is the wake signal.
#define UI_ACTIVITY_WINDOW_MS 1500U

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

static lv_color_t col(uint32_t rgb) {
    return lv_color_hex(rgb);
}

// Set a label's text only when it actually differs.
static void label_set_text(lv_obj_t *label, const char *text) {
    if (label == NULL || text == NULL) {
        return;
    }

    const char *current = lv_label_get_text(label);

    if (current != NULL && strcmp(current, text) == 0) {
        return;
    }

    lv_label_set_text(label, text);
}

// Set a label's text colour only when it actually differs.
static void label_set_color(lv_obj_t *label, uint32_t rgb) {
    if (label == NULL) {
        return;
    }

    const lv_color_t want = col(rgb);

    if (lv_color_eq(lv_obj_get_style_text_color(label, 0), want)) {
        return;
    }

    lv_obj_set_style_text_color(label, want, 0);
}

// Set an arc indicator colour only when it actually differs.
static void arc_set_color(lv_obj_t *arc, uint32_t rgb) {
    if (arc == NULL) {
        return;
    }

    const lv_color_t want = col(rgb);

    if (lv_color_eq(
            lv_obj_get_style_arc_color(arc, LV_PART_INDICATOR),
            want)) {
        return;
    }

    lv_obj_set_style_arc_color(arc, want, LV_PART_INDICATOR);
}

// Set a background colour only when it actually differs.
static void bg_set_color(lv_obj_t *obj, uint32_t rgb) {
    if (obj == NULL) {
        return;
    }

    const lv_color_t want = col(rgb);

    if (lv_color_eq(lv_obj_get_style_bg_color(obj, 0), want)) {
        return;
    }

    lv_obj_set_style_bg_color(obj, want, 0);
}

// Return the metric value, or NAN when it is not available.
//
// Availability is decided per metric. An invalid sample holds no air quality
// reading, but it can still carry a valid noise measurement, because the
// microphone is an independent subsystem.
static float sample_value(const air_sample_t *sample, air_metric_t metric) {
    if (sample == NULL ||
        metric < 0 ||
        metric >= AIR_METRIC_COUNT) {
        return NAN;
    }

    return sample->v[metric];
}

static void fmt_value(char *buf, size_t len, air_metric_t metric, float value) {
    if (buf == NULL || len == 0) {
        return;
    }

    if (!isfinite(value)) {
        snprintf(buf, len, "--");
        return;
    }

    snprintf(
        buf,
        len,
        "%.*f",
        air_metric_decimals(metric),
        value
    );
}

// Create a plain container without inherited styling or scrolling.
static lv_obj_t *plain(lv_obj_t *parent) {
    lv_obj_t *obj = lv_obj_create(parent);

    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);

    // Allow input events to propagate to the screen activity handler.
    lv_obj_set_event_bubble(obj, true);

    return obj;
}

static lv_obj_t *make_label(
    lv_obj_t *parent,
    const lv_font_t *font,
    uint32_t color) {
    lv_obj_t *label = lv_label_create(parent);

    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, col(color), 0);
    lv_label_set_text(label, "");

    // Allow input events to propagate to the screen activity handler.
    lv_obj_set_event_bubble(label, true);

    return label;
}

// Create a secondary metric: a small caption above its value.
static void mini_create(
    lv_obj_t *parent,
    lv_obj_t **name,
    lv_obj_t **value,
    int dx,
    int dy,
    const lv_font_t *font_value) {
    *name = make_label(parent, &ui_font_14, 0x64748b);
    lv_obj_set_style_text_align(*name, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(*name, LV_ALIGN_CENTER, dx, dy);

    *value = make_label(parent, font_value, 0xffffff);
    lv_obj_set_style_text_align(*value, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(*value, LV_ALIGN_CENTER, dx, dy + 22);
}

// -----------------------------------------------------------------------------
// Gauge creation and updates
// -----------------------------------------------------------------------------

static void gauge_create(
    gauge_t *g,
    lv_obj_t *parent,
    int size,
    int thickness,
    const lv_font_t *font_value,
    const lv_font_t *font_small) {
    g->arc = lv_arc_create(parent);

    lv_obj_set_size(g->arc, size, size);
    lv_obj_center(g->arc);

    lv_arc_set_rotation(g->arc, 0);
    lv_arc_set_bg_angles(g->arc, 135, 45);
    lv_arc_set_range(g->arc, 0, 1000);
    lv_arc_set_value(g->arc, 0);

    lv_obj_remove_style(g->arc, NULL, LV_PART_KNOB);
    lv_obj_set_clickable(g->arc, false);

    lv_obj_set_style_arc_width(
        g->arc,
        thickness,
        LV_PART_MAIN
    );

    // A thinner indicator gives the gauge a more refined appearance.
    lv_obj_set_style_arc_width(
        g->arc,
        thickness > 16 ? thickness - 8 : thickness - 4,
        LV_PART_INDICATOR
    );

    lv_obj_set_style_arc_color(
        g->arc,
        col(0x1e293b),
        LV_PART_MAIN
    );

    lv_obj_set_style_arc_color(
        g->arc,
        col(0x22c55e),
        LV_PART_INDICATOR
    );

    lv_obj_set_style_arc_rounded(
        g->arc,
        true,
        LV_PART_INDICATOR
    );

    lv_obj_set_event_bubble(g->arc, true);

    g->value = make_label(parent, font_value, 0xffffff);
    lv_obj_align(g->value, LV_ALIGN_CENTER, 0, -10);

    g->unit = make_label(parent, font_small, 0x94a3b8);
    lv_obj_align_to(
        g->unit,
        g->value,
        LV_ALIGN_OUT_BOTTOM_MID,
        0,
        2
    );

    g->caption = make_label(parent, font_small, 0x64748b);
    lv_obj_align(
        g->caption,
        LV_ALIGN_CENTER,
        0,
        -size / 2 + thickness + 22
    );
}

static void gauge_update(gauge_t *g, air_metric_t metric, float value) {
    if (g == NULL || g->arc == NULL) {
        return;
    }

    const air_level_t level = air_level(metric, value);

    arc_set_color(
        g->arc,
        air_level_color(level)
    );

    const float lo = air_gauge_min(metric);
    const float hi = air_gauge_max(metric);

    int32_t pos = 0;

    if (isfinite(value) &&
        isfinite(lo) &&
        isfinite(hi) &&
        hi > lo) {
        float fraction = (value - lo) / (hi - lo);

        if (fraction < 0.0f) {
            fraction = 0.0f;
        }

        if (fraction > 1.0f) {
            fraction = 1.0f;
        }

        pos = (int32_t) (fraction * 1000.0f);
    }

    lv_arc_set_value(g->arc, pos);

    char buf[16];

    fmt_value(buf, sizeof(buf), metric, value);
    label_set_text(g->value, buf);

    label_set_text(
        g->unit,
        air_metric_unit_ui(metric)
    );

    label_set_text(
        g->caption,
        i18n_metric(metric)
    );

    // The value width may change; keep the unit centered below it.
    lv_obj_align_to(
        g->unit,
        g->value,
        LV_ALIGN_OUT_BOTTOM_MID,
        0,
        2
    );
}

// -----------------------------------------------------------------------------
// Charts
// -----------------------------------------------------------------------------

static void chart_create(
    lv_obj_t **out_chart,
    lv_chart_series_t **out_ser,
    lv_obj_t *parent,
    int width,
    int height,
    uint32_t color) {
    lv_obj_t *chart = lv_chart_create(parent);

    lv_obj_set_size(chart, width, height);

    lv_chart_set_type(chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(chart, CHART_POINTS);

    lv_chart_set_div_line_count(chart, 0, 0);
    lv_chart_set_update_mode(
        chart,
        LV_CHART_UPDATE_MODE_SHIFT
    );

    lv_obj_set_style_bg_opa(chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(chart, 0, 0);
    lv_obj_set_style_pad_all(chart, 0, 0);

    lv_obj_set_style_line_color(
        chart,
        col(0x1e293b),
        LV_PART_MAIN
    );

    lv_obj_set_style_line_width(
        chart,
        2,
        LV_PART_ITEMS
    );

    // Do not draw point indicators.
    lv_obj_set_style_width(
        chart,
        0,
        LV_PART_INDICATOR
    );

    lv_obj_set_style_height(
        chart,
        0,
        LV_PART_INDICATOR
    );

    *out_ser = lv_chart_add_series(
        chart,
        col(color),
        LV_CHART_AXIS_PRIMARY_Y
    );

    lv_obj_set_event_bubble(chart, true);

    *out_chart = chart;
}

// Add a second data series using its own vertical scale.
static lv_chart_series_t *chart_add_secondary(
    lv_obj_t *chart,
    uint32_t color) {
    return lv_chart_add_series(
        chart,
        col(color),
        LV_CHART_AXIS_SECONDARY_Y
    );
}

// LVGL charts use integer values, so fractional metrics are scaled by x10.
// A missing sample is stored as LV_CHART_POINT_NONE to break the line.
static int32_t chart_point(float value, float scale) {
    return isfinite(value)
               ? (int32_t) lrintf(value * scale)
               : LV_CHART_POINT_NONE;
}

// Refresh a chart from the history window.
static void chart_refresh_axis(
    lv_obj_t *chart,
    lv_chart_series_t *ser,
    air_metric_t metric,
    lv_chart_axis_t axis) {
    if (chart == NULL || ser == NULL || s_hist == NULL) {
        return;
    }

    const uint32_t span =
            (uint32_t) s_cfg.chart_span_min * 60U;

    float points[CHART_POINTS];

    air_history_series(
        s_hist,
        metric,
        span,
        points,
        CHART_POINTS
    );

    float lo;
    float hi;

    if (!air_history_range(s_hist, metric, span, &lo, &hi) ||
        !isfinite(lo) ||
        !isfinite(hi) ||
        hi < lo) {
        lo = air_gauge_min(metric);
        hi = air_gauge_max(metric);
    }

    // LVGL charts use integer values. Scale fractional metrics by x10.
    const float scale =
            air_metric_decimals(metric) ? 10.0f : 1.0f;

    // Rewriting a series has a cost out of all proportion to what changed: the
    // chart is in SHIFT update mode, so every single point write invalidates
    // the whole object, and it also costs a history scan and a chart refresh.
    // The series only changes when the history does, so an identical one --
    // a steady reading, or a metric with no sensor at all -- can be skipped.
    int32_t *current = lv_chart_get_series_y_array(chart, ser);
    bool unchanged = current != NULL;

    for (int i = 0; unchanged && i < CHART_POINTS; i++) {
        unchanged = current[i] == chart_point(points[i], scale);
    }

    if (unchanged) {
        return;
    }

    // Add 10% padding and a minimum range for flat lines.
    float pad = (hi - lo) * 0.1f;

    if (!isfinite(pad) || pad < 0.5f) {
        pad = 0.5f;
    }

    const float range_min = (lo - pad) * scale;
    const float range_max = (hi + pad) * scale;

    lv_chart_set_range(
        chart,
        axis,
        (int32_t) floorf(range_min),
        (int32_t) ceilf(range_max)
    );

    for (int i = 0; i < CHART_POINTS; i++) {
        lv_chart_set_value_by_id(
            chart,
            ser,
            i,
            chart_point(points[i], scale)
        );
    }
}

static void chart_refresh(
    lv_obj_t *chart,
    lv_chart_series_t *ser,
    air_metric_t metric) {
    chart_refresh_axis(
        chart,
        ser,
        metric,
        LV_CHART_AXIS_PRIMARY_Y
    );
}

// -----------------------------------------------------------------------------
// Page construction
// -----------------------------------------------------------------------------

static void build_summary(lv_obj_t *tile) {
    gauge_create(
        &s_g_summary,
        tile,
        RING_D,
        22,
        &ui_font_28,
        &ui_font_16
    );

    // The summary gauge is a status indicator, not a numeric gauge.
    lv_obj_set_hidden(s_g_summary.value, true);
    lv_obj_set_hidden(s_g_summary.unit, true);
    lv_obj_set_hidden(s_g_summary.caption, true);

    // Fill the entire track when displaying the overall status.
    lv_obj_set_style_arc_width(
        s_g_summary.arc,
        22,
        LV_PART_INDICATOR
    );

    s_sum_center = make_label(
        tile,
        &ui_font_28,
        0xffffff
    );

    lv_obj_align(
        s_sum_center,
        LV_ALIGN_CENTER,
        0,
        -66
    );

    s_sum_sub = make_label(
        tile,
        &ui_font_16,
        0x94a3b8
    );

    lv_obj_align(
        s_sum_sub,
        LV_ALIGN_CENTER,
        0,
        -32
    );

    // 2x2 grid of secondary metrics.
    static const int dx[4] = {-74, 74, -74, 74};
    static const int dy[4] = {8, 8, 68, 68};

    for (int i = 0; i < 4; i++) {
        mini_create(
            tile,
            &s_sum_name[i],
            &s_sum_val[i],
            dx[i],
            dy[i],
            &ui_font_22
        );
    }
}

static void build_co2(lv_obj_t *tile) {
    // Create the chart first so that the gauge appears above it.
    chart_create(
        &s_co2_chart,
        &s_co2_ser,
        tile,
        430,
        90,
        0x38bdf8
    );

    lv_obj_align(
        s_co2_chart,
        LV_ALIGN_CENTER,
        0,
        100
    );

    gauge_create(
        &s_g_co2,
        tile,
        RING_D,
        22,
        &ui_font_48,
        &ui_font_16
    );

    lv_obj_align(
        s_g_co2.value,
        LV_ALIGN_CENTER,
        0,
        -44
    );

    lv_obj_align(
        s_g_co2.caption,
        LV_ALIGN_CENTER,
        0,
        -96
    );

    s_co2_level = make_label(
        tile,
        &ui_font_22,
        0xffffff
    );

    lv_obj_align(
        s_co2_level,
        LV_ALIGN_CENTER,
        0,
        26
    );
}

// PM chart color.
#define PM_COL 0x2dd4bf

static void build_pm(lv_obj_t *tile) {
    // Create the chart first so that it appears below the gauge.
    chart_create(
        &s_pm_chart,
        &s_pm_ser,
        tile,
        430,
        90,
        PM_COL
    );

    lv_obj_align(
        s_pm_chart,
        LV_ALIGN_CENTER,
        0,
        100
    );

    gauge_create(
        &s_g_pm,
        tile,
        RING_D,
        22,
        &ui_font_48,
        &ui_font_16
    );

    lv_obj_align(
        s_g_pm.value,
        LV_ALIGN_CENTER,
        0,
        -48
    );

    lv_obj_align(
        s_g_pm.caption,
        LV_ALIGN_CENTER,
        0,
        -100
    );

    s_pm_level = make_label(
        tile,
        &ui_font_22,
        0xffffff
    );

    lv_obj_align(
        s_pm_level,
        LV_ALIGN_CENTER,
        0,
        22
    );

    static const int dx[3] = {-95, 0, 95};

    for (int i = 0; i < 3; i++) {
        mini_create(
            tile,
            &s_pm_name[i],
            &s_pm_val[i],
            dx[i],
            64,
            &ui_font_22
        );

        // Keep the values readable above the chart line.
        lv_obj_set_style_bg_color(
            s_pm_name[i],
            col(0x000000),
            0
        );

        lv_obj_set_style_bg_opa(
            s_pm_name[i],
            LV_OPA_COVER,
            0
        );

        lv_obj_set_style_pad_hor(
            s_pm_name[i],
            5,
            0
        );

        lv_obj_set_style_bg_color(
            s_pm_val[i],
            col(0x000000),
            0
        );

        lv_obj_set_style_bg_opa(
            s_pm_val[i],
            LV_OPA_COVER,
            0
        );

        lv_obj_set_style_pad_hor(
            s_pm_val[i],
            5,
            0
        );
    }
}

// Gas metric colors.
#define GAS_COL_VOC 0xa78bfa
#define GAS_COL_NOX 0x38bdf8

static void build_gas(lv_obj_t *tile) {
    // The chart is below both gauges.
    chart_create(
        &s_gas_chart,
        &s_gas_ser_voc,
        tile,
        430,
        90,
        GAS_COL_VOC
    );

    s_gas_ser_nox = chart_add_secondary(
        s_gas_chart,
        GAS_COL_NOX
    );

    lv_obj_align(
        s_gas_chart,
        LV_ALIGN_CENTER,
        0,
        100
    );

    lv_obj_t *title = make_label(
        tile,
        &ui_font_16,
        0x94a3b8
    );

    lv_label_set_text(title, T(STR_PAGE_GASES));

    lv_obj_align(
        title,
        LV_ALIGN_CENTER,
        0,
        -96
    );

    // Two 168-pixel gauges centered at x = -88 and +88.
    lv_obj_t *left = plain(tile);

    lv_obj_set_size(left, 176, 176);
    lv_obj_align(left, LV_ALIGN_CENTER, -88, 14);

    gauge_create(
        &s_g_voc,
        left,
        168,
        16,
        &ui_font_48,
        &ui_font_14
    );

    lv_obj_set_style_text_color(
        s_g_voc.caption,
        col(GAS_COL_VOC),
        0
    );

    lv_obj_set_style_text_color(
        s_g_voc.value,
        col(GAS_COL_VOC),
        0
    );

    lv_obj_t *right = plain(tile);

    lv_obj_set_size(right, 176, 176);
    lv_obj_align(right, LV_ALIGN_CENTER, 88, 14);

    gauge_create(
        &s_g_nox,
        right,
        168,
        16,
        &ui_font_48,
        &ui_font_14
    );

    lv_obj_set_style_text_color(
        s_g_nox.caption,
        col(GAS_COL_NOX),
        0
    );

    lv_obj_set_style_text_color(
        s_g_nox.value,
        col(GAS_COL_NOX),
        0
    );

    lv_obj_t *hint = make_label(
        tile,
        &ui_font_14,
        0x64748b
    );

    lv_label_set_text(hint, T(STR_GAS_HINT));

    lv_obj_align(
        hint,
        LV_ALIGN_CENTER,
        0,
        118
    );

    // Keep the hint readable when the chart passes behind it.
    lv_obj_set_style_bg_color(
        hint,
        col(0x000000),
        0
    );

    lv_obj_set_style_bg_opa(
        hint,
        LV_OPA_COVER,
        0
    );

    lv_obj_set_style_pad_hor(
        hint,
        6,
        0
    );
}

static void build_climate(lv_obj_t *tile) {
    lv_obj_t *title = make_label(
        tile,
        &ui_font_16,
        0x94a3b8
    );

    lv_label_set_text(title, T(STR_PAGE_CLIMATE));

    lv_obj_align(
        title,
        LV_ALIGN_CENTER,
        0,
        -96
    );

    s_cl_temp = make_label(
        tile,
        &ui_font_48,
        0xf59e0b
    );

    lv_obj_align(
        s_cl_temp,
        LV_ALIGN_CENTER,
        -88,
        -40
    );

    s_cl_hum = make_label(
        tile,
        &ui_font_48,
        0x38bdf8
    );

    lv_obj_align(
        s_cl_hum,
        LV_ALIGN_CENTER,
        88,
        -40
    );

    // Temperature and humidity use separate vertical axes.
    chart_create(
        &s_cl_chart,
        &s_cl_ser,
        tile,
        430,
        110,
        0xf59e0b
    );

    s_cl_ser_hum = chart_add_secondary(
        s_cl_chart,
        0x38bdf8
    );

    lv_obj_align(
        s_cl_chart,
        LV_ALIGN_CENTER,
        0,
        70
    );
}

// -----------------------------------------------------------------------------
// Idle view
// -----------------------------------------------------------------------------

static void build_idle(lv_obj_t *scr) {
    s_idle_panel = plain(scr);

    lv_obj_set_size(
        s_idle_panel,
        SCR_W,
        SCR_H
    );

    lv_obj_center(s_idle_panel);
    lv_obj_set_hidden(s_idle_panel, true);

    // The idle overlay must not block touch input.
    lv_obj_set_clickable(s_idle_panel, false);

    s_idle_level = make_label(
        s_idle_panel,
        &ui_font_28,
        0xffffff
    );

    lv_obj_align(
        s_idle_level,
        LV_ALIGN_CENTER,
        0,
        -92
    );

    // Noise is displayed separately because it is not part of overall
    // air quality classification.
    s_idle_noise_name = make_label(
        s_idle_panel,
        &ui_font_14,
        0x64748b
    );

    lv_obj_align(
        s_idle_noise_name,
        LV_ALIGN_CENTER,
        -30,
        -64
    );

    s_idle_val[AIR_NOISE] = make_label(
        s_idle_panel,
        &ui_font_16,
        0xffffff
    );

    lv_obj_align(
        s_idle_val[AIR_NOISE],
        LV_ALIGN_CENTER,
        26,
        -64
    );

    // The IP address is displayed at the bottom.
    s_idle_ip = make_label(
        s_idle_panel,
        &ui_font_14,
        0x475569
    );

    lv_obj_set_style_text_align(
        s_idle_ip,
        LV_TEXT_ALIGN_CENTER,
        0
    );

    lv_obj_align(
        s_idle_ip,
        LV_ALIGN_CENTER,
        0,
        126
    );

    static const air_metric_t order[9] = {
        AIR_CO2, AIR_TEMP, AIR_HUM,
        AIR_PM1, AIR_PM25, AIR_PM4,
        AIR_PM10, AIR_VOC, AIR_NOX,
    };

    for (int i = 0; i < 9; i++) {
        const int dx = (i % 3 - 1) * 112;
        const int dy = -40 + (i / 3) * 64;

        lv_obj_t *name = make_label(
            s_idle_panel,
            &ui_font_14,
            0x64748b
        );

        lv_obj_set_style_text_align(
            name,
            LV_TEXT_ALIGN_CENTER,
            0
        );

        lv_label_set_text(
            name,
            i18n_metric(order[i])
        );

        lv_obj_align(
            name,
            LV_ALIGN_CENTER,
            dx,
            dy
        );

        s_idle_val[order[i]] = make_label(
            s_idle_panel,
            &ui_font_22,
            0xffffff
        );

        lv_obj_set_style_text_align(
            s_idle_val[order[i]],
            LV_TEXT_ALIGN_CENTER,
            0
        );

        lv_obj_align(
            s_idle_val[order[i]],
            LV_ALIGN_CENTER,
            dx,
            dy + 24
        );
    }
}

// -----------------------------------------------------------------------------
// Noise page
// -----------------------------------------------------------------------------

static void build_noise(lv_obj_t *tile) {
    chart_create(
        &s_noise_chart,
        &s_noise_ser,
        tile,
        430,
        90,
        0xfacc15
    );

    lv_obj_align(
        s_noise_chart,
        LV_ALIGN_CENTER,
        0,
        100
    );

    gauge_create(
        &s_g_noise,
        tile,
        RING_D,
        22,
        &ui_font_48,
        &ui_font_16
    );

    lv_obj_align(
        s_g_noise.value,
        LV_ALIGN_CENTER,
        0,
        -44
    );

    lv_obj_align(
        s_g_noise.caption,
        LV_ALIGN_CENTER,
        0,
        -96
    );

    s_noise_level = make_label(
        tile,
        &ui_font_22,
        0xffffff
    );

    lv_obj_align(
        s_noise_level,
        LV_ALIGN_CENTER,
        0,
        26
    );
}

// -----------------------------------------------------------------------------
// Screen status and page indicators
// -----------------------------------------------------------------------------

static void build_chrome(lv_obj_t *scr) {
    // Time and network information are placed inside the gauge ring.
    s_status_time = make_label(
        scr,
        &ui_font_16,
        0xe2e8f0
    );

    lv_obj_align(
        s_status_time,
        LV_ALIGN_CENTER,
        0,
        -146
    );

    s_status_net = make_label(
        scr,
        &ui_font_14,
        0x475569
    );

    lv_obj_align(
        s_status_net,
        LV_ALIGN_CENTER,
        0,
        -124
    );

    s_status_bat = make_label(
        scr,
        &ui_font_16,
        0x94a3b8
    );

    lv_obj_align(
        s_status_bat,
        LV_ALIGN_CENTER,
        0,
        148
    );

    s_status_msg = make_label(
        scr,
        &ui_font_14,
        0xfacc15
    );

    lv_obj_align(
        s_status_msg,
        LV_ALIGN_BOTTOM_MID,
        0,
        -52
    );

    for (int i = 0; i < UI_PAGE_COUNT; i++) {
        s_dots[i] = lv_obj_create(scr);

        lv_obj_remove_style_all(s_dots[i]);

        lv_obj_set_size(
            s_dots[i],
            7,
            7
        );

        lv_obj_set_style_radius(
            s_dots[i],
            4,
            0
        );

        lv_obj_set_style_bg_opa(
            s_dots[i],
            LV_OPA_COVER,
            0
        );

        lv_obj_set_style_bg_color(
            s_dots[i],
            col(0x334155),
            0
        );

        lv_obj_set_hidden(s_dots[i], true);
        lv_obj_set_event_bubble(s_dots[i], true);
    }
}

static void layout_dots(void) {
    const int gap = 16;
    const int x0 = -(s_cols - 1) * gap / 2;

    for (int c = 0; c < s_cols; c++) {
        lv_obj_t *dot = s_dots[c];

        lv_obj_set_hidden(dot, false);

        lv_obj_align(
            dot,
            LV_ALIGN_BOTTOM_MID,
            x0 + c * gap,
            -28
        );
    }
}

static void update_dots(void) {
    for (int c = 0; c < s_cols; c++) {
        bg_set_color(
            s_dots[c],
            c == s_cur_col ? 0xe2e8f0 : 0x334155
        );
    }
}

// -----------------------------------------------------------------------------
// Event handlers
// -----------------------------------------------------------------------------

static void on_tile_change(lv_event_t *e) {
    (void) e;

    lv_obj_t *active = lv_tileview_get_tile_active(s_tv);

    for (int c = 0; c < s_cols; c++) {
        if (lv_obj_get_child(s_tv, c) == active) {
            s_cur_col = c;
            break;
        }
    }

    update_dots();
}

static void on_activity(lv_event_t *e) {
    (void) e;

    ui_wake();
}

// -----------------------------------------------------------------------------
// Public API
// -----------------------------------------------------------------------------

void ui_init(
    air_history_t *hist,
    const ui_config_t *cfg,
    void (*set_brightness)(uint8_t),
    void (*set_sleep)(bool)) {
    if (cfg == NULL) {
        return;
    }

    s_hist = hist;
    s_cfg = *cfg;
    s_set_brightness = set_brightness;
    s_set_sleep = set_sleep;

    s_cols = 0;
    s_cur_col = 0;

    s_idle_s = 0;
    s_pwr = UI_PWR_ACTIVE;
    s_idle_shown = false;
    s_inv_off = false;

    for (int p = 0; p < UI_PAGE_COUNT; p++) {
        s_page_col[p] = -1;
    }

    ui_fonts_init();

    lv_obj_t *scr = lv_screen_active();

    if (scr == NULL) {
        return;
    }

    lv_obj_set_style_bg_color(
        scr,
        col(0x000000),
        0
    );

    lv_obj_set_style_bg_opa(
        scr,
        LV_OPA_COVER,
        0
    );

    // Receive activity events bubbled up from child objects.
    lv_obj_add_event_cb(
        scr,
        on_activity,
        LV_EVENT_PRESSED,
        NULL
    );

    s_tv = lv_tileview_create(scr);

    lv_obj_set_size(
        s_tv,
        SCR_W,
        SCR_H
    );

    lv_obj_set_style_bg_opa(
        s_tv,
        LV_OPA_TRANSP,
        0
    );

    lv_obj_set_style_border_width(
        s_tv,
        0,
        0
    );

    lv_obj_set_scrollbar_mode(
        s_tv,
        LV_SCROLLBAR_MODE_OFF
    );

    // Allow events from tiles and their children to bubble to the screen.
    lv_obj_set_event_bubble(s_tv, true);

    lv_obj_add_event_cb(
        s_tv,
        on_tile_change,
        LV_EVENT_VALUE_CHANGED,
        NULL
    );

    // Create enabled pages in their natural order.
    // Changing pages_mask requires a restart.
    for (int p = 0; p < UI_PAGE_COUNT; p++) {
        if (!((s_cfg.pages_mask >> p) & 1U)) {
            continue;
        }

        lv_obj_t *tile = lv_tileview_add_tile(
            s_tv,
            s_cols,
            0,
            LV_DIR_HOR
        );

        lv_obj_set_scrollable(tile, false);

        // Allow events from page children to bubble to the screen.
        lv_obj_set_event_bubble(tile, true);

        switch (p) {
            case PAGE_SUMMARY:
                build_summary(tile);
                break;

            case PAGE_CO2:
                build_co2(tile);
                break;

            case PAGE_PM:
                build_pm(tile);
                break;

            case PAGE_GAS:
                build_gas(tile);
                break;

            case PAGE_CLIMATE:
                build_climate(tile);
                break;

            case PAGE_NOISE:
                build_noise(tile);
                break;

            default:
                break;
        }

        s_page_col[p] = s_cols;
        s_cols++;
    }

    // An empty pages_mask must still produce a usable summary page.
    if (s_cols == 0) {
        lv_obj_t *tile = lv_tileview_add_tile(
            s_tv,
            0,
            0,
            LV_DIR_HOR
        );

        lv_obj_set_scrollable(tile, false);
        lv_obj_set_event_bubble(tile, true);

        build_summary(tile);

        s_page_col[PAGE_SUMMARY] = 0;
        s_cols = 1;
    }

    build_idle(scr);
    build_chrome(scr);

    layout_dots();
    update_dots();

    if (s_set_brightness != NULL) {
        s_set_brightness(s_cfg.brightness);
    }
}

void ui_update(const air_sample_t *sample) {
    if (sample == NULL || s_tv == NULL) {
        return;
    }

    char buf[48];
    char buf2[16];

    // Each metric is NAN when it is unavailable. This prevents stale values
    // from being presented as current readings, while still letting a
    // microphone-only sample show noise when the sensor is offline.
    const float co2 = sample_value(sample, AIR_CO2);
    const float pm1 = sample_value(sample, AIR_PM1);
    const float pm25 = sample_value(sample, AIR_PM25);
    const float pm4 = sample_value(sample, AIR_PM4);
    const float pm10 = sample_value(sample, AIR_PM10);
    const float hum = sample_value(sample, AIR_HUM);
    const float temp = sample_value(sample, AIR_TEMP);
    const float voc = sample_value(sample, AIR_VOC);
    const float nox = sample_value(sample, AIR_NOX);
    const float noise = sample_value(sample, AIR_NOISE);

    if (s_idle_panel != NULL) {
        const air_level_t global_level = air_overall(sample);

        label_set_text(
            s_idle_level,
            i18n_level(global_level)
        );

        if (s_idle_noise_name != NULL) {
            label_set_text(
                s_idle_noise_name,
                i18n_metric(AIR_NOISE)
            );
        }

        label_set_color(
            s_idle_level,
            air_level_color(global_level)
        );

        for (int m = 0; m < AIR_METRIC_COUNT; m++) {
            if (s_idle_val[m] == NULL) {
                continue;
            }

            const float value = sample_value(
                sample,
                (air_metric_t) m
            );

            fmt_value(
                buf2,
                sizeof(buf2),
                (air_metric_t) m,
                value
            );

            label_set_text(
                s_idle_val[m],
                buf2
            );

            label_set_color(
                s_idle_val[m],
                air_level_color(
                    air_level((air_metric_t) m, value)
                )
            );
        }
    }

    for (int p = 0; p < UI_PAGE_COUNT; p++) {
        if (s_page_col[p] < 0) {
            continue;
        }

        switch (p) {
            case PAGE_SUMMARY: {
                const air_level_t level = air_overall(sample);
                const air_metric_t driver = air_overall_driver(sample);

                arc_set_color(
                    s_g_summary.arc,
                    air_level_color(level)
                );

                // The summary gauge represents overall air quality.
                lv_arc_set_value(
                    s_g_summary.arc,
                    level == AIR_LVL_UNKNOWN ? 0 : 1000
                );

                label_set_text(
                    s_sum_center,
                    i18n_level(level)
                );

                label_set_color(
                    s_sum_center,
                    air_level_color(level)
                );

                if (level == AIR_LVL_UNKNOWN) {
                    label_set_text(
                        s_sum_sub,
                        T(STR_WAITING)
                    );
                } else if (level == AIR_LVL_GOOD) {
                    label_set_text(
                        s_sum_sub,
                        T(STR_ALL_OK)
                    );
                } else if (driver != AIR_METRIC_UNKNOWN) {
                    snprintf(
                        buf,
                        sizeof(buf),
                        T(STR_DRIVEN_BY),
                        i18n_metric(driver)
                    );

                    label_set_text(
                        s_sum_sub,
                        buf
                    );
                }

                static const air_metric_t mini[4] = {
                    AIR_CO2,
                    AIR_PM25,
                    AIR_TEMP,
                    AIR_HUM
                };

                for (int i = 0; i < 4; i++) {
                    const air_metric_t metric = mini[i];
                    const float value = sample_value(sample, metric);

                    const char *label =
                            (metric == AIR_TEMP)
                                ? T(STR_LBL_TEMP)
                                : (metric == AIR_HUM)
                                      ? T(STR_LBL_HUM)
                                      : i18n_metric(metric);

                    snprintf(
                        buf,
                        sizeof(buf),
                        "%s %s",
                        label,
                        air_metric_unit_ui(metric)
                    );

                    label_set_text(
                        s_sum_name[i],
                        buf
                    );

                    fmt_value(
                        buf2,
                        sizeof(buf2),
                        metric,
                        value
                    );

                    label_set_text(
                        s_sum_val[i],
                        buf2
                    );

                    label_set_color(
                        s_sum_val[i],
                        air_level_color(
                            air_level(metric, value)
                        )
                    );
                }

                break;
            }

            case PAGE_CO2: {
                gauge_update(
                    &s_g_co2,
                    AIR_CO2,
                    co2
                );

                lv_obj_align(
                    s_g_co2.value,
                    LV_ALIGN_CENTER,
                    0,
                    -44
                );

                lv_obj_align_to(
                    s_g_co2.unit,
                    s_g_co2.value,
                    LV_ALIGN_OUT_BOTTOM_MID,
                    0,
                    2
                );

                const air_level_t level = air_level(AIR_CO2, co2);

                label_set_text(
                    s_co2_level,
                    i18n_level(level)
                );

                label_set_color(
                    s_co2_level,
                    air_level_color(level)
                );

                chart_refresh(
                    s_co2_chart,
                    s_co2_ser,
                    AIR_CO2
                );

                break;
            }

            case PAGE_NOISE: {
                gauge_update(
                    &s_g_noise,
                    AIR_NOISE,
                    noise
                );

                lv_obj_align(
                    s_g_noise.value,
                    LV_ALIGN_CENTER,
                    0,
                    -44
                );

                lv_obj_align_to(
                    s_g_noise.unit,
                    s_g_noise.value,
                    LV_ALIGN_OUT_BOTTOM_MID,
                    0,
                    2
                );

                const air_level_t level = air_level(AIR_NOISE, noise);

                label_set_text(
                    s_noise_level,
                    i18n_level(level)
                );

                label_set_color(
                    s_noise_level,
                    air_level_color(level)
                );

                chart_refresh(
                    s_noise_chart,
                    s_noise_ser,
                    AIR_NOISE
                );

                break;
            }

            case PAGE_PM: {
                gauge_update(
                    &s_g_pm,
                    AIR_PM25,
                    pm25
                );

                lv_obj_align(
                    s_g_pm.value,
                    LV_ALIGN_CENTER,
                    0,
                    -48
                );

                lv_obj_align_to(
                    s_g_pm.unit,
                    s_g_pm.value,
                    LV_ALIGN_OUT_BOTTOM_MID,
                    0,
                    2
                );

                const air_level_t level = air_level(AIR_PM25, pm25);

                label_set_text(
                    s_pm_level,
                    i18n_level(level)
                );

                label_set_color(
                    s_pm_level,
                    air_level_color(level)
                );

                chart_refresh(
                    s_pm_chart,
                    s_pm_ser,
                    AIR_PM25
                );

                static const air_metric_t others[3] = {
                    AIR_PM1,
                    AIR_PM4,
                    AIR_PM10
                };

                for (int i = 0; i < 3; i++) {
                    const air_metric_t metric = others[i];

                    const float value =
                            metric == AIR_PM1 ? pm1 : metric == AIR_PM4 ? pm4 : pm10;

                    label_set_text(
                        s_pm_name[i],
                        i18n_metric(metric)
                    );

                    fmt_value(
                        buf2,
                        sizeof(buf2),
                        metric,
                        value
                    );

                    label_set_text(
                        s_pm_val[i],
                        buf2
                    );

                    label_set_color(
                        s_pm_val[i],
                        air_level_color(
                            air_level(metric, value)
                        )
                    );
                }

                break;
            }

            case PAGE_GAS: {
                gauge_update(
                    &s_g_voc,
                    AIR_VOC,
                    voc
                );

                gauge_update(
                    &s_g_nox,
                    AIR_NOX,
                    nox
                );

                chart_refresh_axis(
                    s_gas_chart,
                    s_gas_ser_voc,
                    AIR_VOC,
                    LV_CHART_AXIS_PRIMARY_Y
                );

                chart_refresh_axis(
                    s_gas_chart,
                    s_gas_ser_nox,
                    AIR_NOX,
                    LV_CHART_AXIS_SECONDARY_Y
                );

                break;
            }

            case PAGE_CLIMATE: {
                fmt_value(
                    buf2,
                    sizeof(buf2),
                    AIR_TEMP,
                    temp
                );

                snprintf(
                    buf,
                    sizeof(buf),
                    "%s C",
                    buf2
                );

                label_set_text(
                    s_cl_temp,
                    buf
                );

                fmt_value(
                    buf2,
                    sizeof(buf2),
                    AIR_HUM,
                    hum
                );

                snprintf(
                    buf,
                    sizeof(buf),
                    "%s %%",
                    buf2
                );

                label_set_text(
                    s_cl_hum,
                    buf
                );

                chart_refresh_axis(
                    s_cl_chart,
                    s_cl_ser,
                    AIR_TEMP,
                    LV_CHART_AXIS_PRIMARY_Y
                );

                chart_refresh_axis(
                    s_cl_chart,
                    s_cl_ser_hum,
                    AIR_HUM,
                    LV_CHART_AXIS_SECONDARY_Y
                );

                break;
            }

            default:
                break;
        }
    }
}

// -----------------------------------------------------------------------------
// Status bar
// -----------------------------------------------------------------------------

void ui_set_status(
    const char *time_str,
    bool wifi,
    bool mqtt,
    const char *msg,
    int bat_pct,
    bool charging) {
    if (s_status_time == NULL) {
        return;
    }

    label_set_text(
        s_status_time,
        time_str != NULL ? time_str : ""
    );

    char net[32];

    snprintf(
        net,
        sizeof(net),
        "%s%s%s",
        wifi ? "wifi" : T(STR_NO_WIFI),
        (wifi && mqtt) ? " + " : "",
        (wifi && mqtt) ? "mqtt" : ""
    );

    label_set_text(
        s_status_net,
        net
    );

    label_set_color(
        s_status_net,
        wifi
                ? (mqtt ? 0x22c55e : 0x94a3b8)
                : 0x64748b
    );

    label_set_text(
        s_status_msg,
        msg != NULL ? msg : ""
    );

    if (bat_pct < 0) {
        label_set_text(
            s_status_bat,
            ""
        );

        return;
    }

    // Clamp the displayed percentage to the valid range.
    if (bat_pct > 100) {
        bat_pct = 100;
    }

    const char *icon =
            charging
                ? LV_SYMBOL_CHARGE
                : bat_pct >= 80
                      ? LV_SYMBOL_BATTERY_FULL
                      : bat_pct >= 55
                            ? LV_SYMBOL_BATTERY_3
                            : bat_pct >= 30
                                  ? LV_SYMBOL_BATTERY_2
                                  : bat_pct >= 12
                                        ? LV_SYMBOL_BATTERY_1
                                        : LV_SYMBOL_BATTERY_EMPTY;

    char buf[24];

    snprintf(
        buf,
        sizeof(buf),
        "%s %d%%",
        icon,
        bat_pct
    );

    label_set_text(
        s_status_bat,
        buf
    );

    const uint32_t color =
            charging
                ? 0x22c55e
                : bat_pct < 12
                      ? 0xef4444
                      : bat_pct < 30
                            ? 0xf97316
                            : 0x94a3b8;

    label_set_color(
        s_status_bat,
        color
    );
}

// -----------------------------------------------------------------------------
// Power management
// -----------------------------------------------------------------------------

void ui_set_on_battery(bool on_battery) {
    if (on_battery == s_on_battery) {
        return;
    }

    s_on_battery = on_battery;

    // Wake the display when external power is connected.
    // Do not wake it when switching to battery power.
    if (!on_battery) {
        ui_wake();
    }
}

void ui_idle_debug(
    uint32_t *idle_s,
    bool *dimmed,
    bool *idle_shown,
    bool *asleep) {
    if (idle_s != NULL) {
        *idle_s = s_idle_s;
    }

    // "dimmed" still means "the panel is not at full power", so as not to break
    // anyone already reading it. The detail is in "asleep".
    if (dimmed != NULL) {
        *dimmed = (s_pwr != UI_PWR_ACTIVE);
    }

    if (idle_shown != NULL) {
        *idle_shown = s_idle_shown;
    }

    if (asleep != NULL) {
        *asleep = (s_pwr == UI_PWR_SLEEP);
    }
}

void ui_goto_page(int page) {
    if (s_tv == NULL ||
        page < 0 ||
        page >= UI_PAGE_COUNT ||
        s_page_col[page] < 0) {
        return;
    }

    s_cur_col = s_page_col[page];

    lv_tileview_set_tile_by_index(
        s_tv,
        s_cur_col,
        0,
        LV_ANIM_OFF
    );

    update_dots();
    ui_wake();
}

// -----------------------------------------------------------------------------
// Screen power state machine (ACTIVE / DIMMED / SLEEP)
// -----------------------------------------------------------------------------

// Dim the panel to `level` and put the idle summary in front of the pages.
// Only used when externally powered: on battery the panel is put to sleep
// directly instead.
static void enter_dimmed(uint8_t level) {
    s_pwr = UI_PWR_DIMMED;

    if (s_set_brightness != NULL) {
        s_set_brightness(level);
    }

    if (s_idle_panel != NULL) {
        s_idle_shown = true;

        lv_obj_set_hidden(
            s_tv,
            true
        );

        lv_obj_set_hidden(
            s_idle_panel,
            false
        );
    }
}

// Deepest state: Display OFF followed by Sleep IN, then stop drawing.
static void enter_sleep(void) {
    s_pwr = UI_PWR_SLEEP;

    // Zero first: on the board that is DCS Display OFF. Then the driver sends
    // DCS Sleep IN, which also quiesces the panel controller.
    if (s_set_brightness != NULL) {
        s_set_brightness(0);
    }

    if (s_set_sleep != NULL) {
        s_set_sleep(true);
    }

    /*
     * Freeze redrawing. Without this the widgets keep invalidating and the
     * LVGL port keeps pushing QSPI frames into a panel that shows nothing.
     *
     * Touch keeps working: LVGL updates the display activity timestamp on
     * every pressed pointer sample, and invalidating is what gets disabled,
     * not input processing.
     */
    lv_display_t *display = lv_display_get_default();

    if (display != NULL && !s_inv_off) {
        lv_display_enable_invalidation(display, false);
        s_inv_off = true;
    }
}

void ui_wake(void) {
    if (s_tv == NULL) {
        s_idle_s = 0;
        return;
    }

    // Reset LVGL inactivity tracking.
    lv_display_t *display = lv_display_get_default();

    if (display != NULL) {
        lv_display_trigger_activity(display);
    }

    s_idle_s = 0;

    if (s_pwr == UI_PWR_ACTIVE) {
        return;
    }

    const bool was_asleep = (s_pwr == UI_PWR_SLEEP);

    s_pwr = UI_PWR_ACTIVE;

    // Drawing has to be allowed again before anything is invalidated.
    if (s_inv_off && display != NULL) {
        s_inv_off = false;
        lv_display_enable_invalidation(display, true);
    }

    if (s_idle_shown) {
        s_idle_shown = false;

        lv_obj_set_hidden(
            s_idle_panel,
            true
        );

        // Restore the previously selected page.
        lv_obj_set_hidden(
            s_tv,
            false
        );
    }

    // On the board this is the wake sequence: Sleep OUT, settle, Display ON
    // and finally the brightness. Each callback does one thing, so the order
    // is visible here instead of hidden inside the display driver.
    if (was_asleep && s_set_sleep != NULL) {
        s_set_sleep(false);
    }

    if (s_set_brightness != NULL) {
        s_set_brightness(s_cfg.brightness);
    }

    if (was_asleep && display != NULL) {
        /*
         * Sleep IN does not guarantee that the panel memory survives. The old
         * frame is not trusted, so the whole screen is repainted instead of
         * patching areas. The screen has an opaque background, so this leaves
         * no stale pixels behind.
         */
        lv_obj_invalidate(lv_screen_active());
    }
}

void ui_set_ip(const char *ip) {
    if (s_idle_ip == NULL) {
        return;
    }

    lv_label_set_text(
        s_idle_ip,
        (ip != NULL && ip[0] != '\0') ? ip : ""
    );
}

void ui_tick_1s(void) {
    if (s_tv == NULL) {
        return;
    }

    // Use LVGL's inactivity timer rather than maintaining a separate
    // touch-event counter.
    const uint32_t inactive_ms =
            lv_display_get_inactive_time(NULL);

    s_idle_s = inactive_ms / 1000U;

    // On battery, turn the display off after a shorter timeout.
    // A zero configured timeout means no timeout when externally powered.
    const uint32_t timeout =
            s_on_battery
                ? (s_cfg.screen_timeout_s != 0 &&
                   s_cfg.screen_timeout_s < UI_BATTERY_TIMEOUT_S
                       ? s_cfg.screen_timeout_s
                       : UI_BATTERY_TIMEOUT_S)
                : s_cfg.screen_timeout_s;

    // Wake if LVGL has registered new activity. This is the only wake path
    // needed: the touch controller keeps running while the panel sleeps, and a
    // pressed pointer updates the activity timestamp even with drawing off.
    if (s_pwr != UI_PWR_ACTIVE && inactive_ms < UI_ACTIVITY_WINDOW_MS) {
        ui_wake();
        return;
    }

    if (timeout == 0 || s_idle_s < timeout) {
        return;
    }

    if (s_pwr == UI_PWR_ACTIVE) {
        if (s_on_battery) {
            // On battery there is no point in a low-brightness step: the panel
            // goes to the deepest state straight away.
            enter_sleep();
        } else {
            // When externally powered, dim to the idle summary first so the
            // readings stay glanceable.
            enter_dimmed(s_cfg.night_brightness);
        }
    } else if (s_pwr == UI_PWR_DIMMED &&
               s_idle_s >= timeout + UI_SLEEP_AFTER_DIM_S) {
        enter_sleep();
    }

    // Pages are switched manually; there is no automatic rotation.
}
