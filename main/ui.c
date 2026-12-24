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

// -----------------------------------------------------------------------------
// Design tokens: the face of a scientific instrument
// -----------------------------------------------------------------------------
//
// Deep black face, hairline technical marks, big numeric readouts and a
// restrained palette. Colour is never the only channel: every state also
// carries a word, a shape or a position, so the screen still reads with the
// colour gone.
#define C_TEXT    0xE8F0F2U // primary readouts
#define C_DIM     0x77868DU // captions, units, chrome
#define C_FAINT   0x46545AU // the dimmest technical marks
#define C_GRID    0x1D2529U // rules, chart grid, scale tracks
#define C_NORMAL  0x42D6C5U // inside its normal band
#define C_WARN    0xE9B44CU // worth acting on
#define C_CRIT    0xE35D5BU // act now
#define C_IDLE    0x50606AU // not measured / not available

// The round face. One ring, 270 degrees, open at the bottom, on every page: it
// is the frame of the composition and, where there is a headline measurement,
// the scale a pointer reads against. At radius 186 its top edge is at y=-186,
// which is what keeps the page title and the clock clear of it.
#define RING_D       372
#define RING_TRACK_W 3
#define RING_R       186 // the track's centreline radius

// The pointer is a short radial tick just inside the track, long enough to
// reach it: its angle carries the value, so a reading at the bottom of its band
// is still a mark of full length; a proportional arc would be a two-degree
// speck there, which reads as a rendering fault rather than as "very low".
#define NEEDLE_BOX   24
#define NEEDLE_LEN   18
#define NEEDLE_W     4
#define NEEDLE_MID   (RING_R - 10)

// The sweep runs clockwise from the open gap at the bottom left.
#define RING_START_DEG 135.0f
#define RING_SWEEP_DEG 270.0f

// Vertical rhythm, measured from the centre of the face.
#define Y_TITLE     (-166)
#define DOTS_BOTTOM (-30)
#define DOTS_GAP    (18)

// Pages, in swipe order. The bits of `pages_mask` (settings_t) select exactly
// this list: bit i shows page i. The redesign replaced the old set (overview,
// CO2, particles, gases, climate, noise) with this one and the web panel's
// "Visible pages" labels were updated with it; a saved mask keeps its bits, so
// a device that had all six visible still shows all six.
enum {
    PAGE_OVERVIEW = 0, // overall status, CO2 and the comfort pair
    PAGE_PARTICLES, // PM1.0 / PM2.5 / PM4.0 / PM10
    PAGE_GASES, // CO2 in ppm, then the VOC and NOx indices
    PAGE_ENVIRONMENT, // temperature, humidity, noise
    PAGE_HISTORY, // CO2 and PM2.5 trends with now / min / max
    PAGE_SYSTEM, // independent subsystem health
};

// -----------------------------------------------------------------------------
// Components
// -----------------------------------------------------------------------------

// A measurement readout: caption, value and unit stacked on one point. The
// fixed offsets are what keep every readout on the face aligned with the
// others; only the value's font differs between a headline and a secondary
// number.
typedef struct {
    lv_obj_t *cap;
    lv_obj_t *val;
    lv_obj_t *unit;
} readout_t;

// The headline scale: a hairline 270-degree ring, a radial pointer that reads
// against it, and the caption, the big number and the state word inside. The
// point array belongs to the struct because lv_line stores the pointer instead
// of copying it.
typedef struct {
    lv_obj_t *arc;
    lv_obj_t *needle;
    lv_point_precise_t pts[2];

    // The fraction the pointer currently sits at. A value that did not move
    // must not be re-placed: lv_line_set_points_mutable() and lv_obj_align()
    // each invalidate the pointer, and a ring on a page that is open all day
    // was redrawing that one mark every single second.
    float needle_fraction;

    lv_obj_t *cap;
    lv_obj_t *val;
    lv_obj_t *level;
    bool needle_hidden;
} scale_t;

// One row of the system page. The mark is a real object, so its shape (filled,
// hollow, dash) carries the same information the colour does. `last` is the
// availability the row was last painted with, so an unchanged state never
// repaints the mark.
typedef struct {
    lv_obj_t *mark;
    lv_obj_t *label;
    lv_obj_t *state;
    int8_t last;
} sysrow_t;

#define SYS_ROW_COUNT 6

// -----------------------------------------------------------------------------
// Global UI state
// -----------------------------------------------------------------------------

static air_history_t *s_hist;
static ui_config_t s_cfg;

static void (*s_set_brightness)(uint8_t);

static void (*s_set_sleep)(bool);

static lv_obj_t *s_root;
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

// Overview: the status ring, the CO2 stack inside it and the comfort pair.
static scale_t s_ov_ring;
static lv_obj_t *s_ov_sub;
static readout_t s_ov_sec[3];

// Particles: the PM2.5 ring and the three other fractions under it.
static scale_t s_pm_ring;
static readout_t s_pm_other[3];

// Gases: CO2 in ppm, then the two indices.
static scale_t s_gas_co2;
static readout_t s_gas_voc;
static readout_t s_gas_nox;

// Environment: three rows, name on the left and reading on the right.
static lv_obj_t *s_env_val[3];
static lv_obj_t *s_env_note;

// History: one chart, two series on their own vertical axes.
static lv_obj_t *s_hist_chart;
static lv_chart_series_t *s_hist_ser_co2;
static lv_chart_series_t *s_hist_ser_pm;
static lv_obj_t *s_hist_span;
static lv_obj_t *s_hist_state[2];
static lv_obj_t *s_hist_cur[2];
static lv_obj_t *s_hist_lo[2];
static lv_obj_t *s_hist_hi[2];

// System: subsystem rows and the memory/firmware lines.
static lv_obj_t *s_sys_version;
static lv_obj_t *s_sys_mem;
static lv_obj_t *s_sys_update;
static sysrow_t s_sys_rows[SYS_ROW_COUNT];

// System page data, copied out of the diagnostics snapshot when it arrives.
// Only what the screen shows is kept: the six subsystems it has room for, the
// memory numbers and the update state. The snapshot itself is not stored.
typedef struct {
    diag_avail_t sub[SYS_ROW_COUNT];

    bool have_heap;
    uint32_t heap_free;
    bool have_psram;
    uint32_t psram_free;

    char version[DIAG_VER_TEXT];
    char slot[DIAG_SLOT_TEXT];
    char ota_state[DIAG_SLOT_TEXT];
    bool ota_busy;
    uint32_t ota_percent;
} sysinfo_t;

static sysinfo_t s_sys;

// Idle and power management.
static uint32_t s_idle_s;
static bool s_on_battery;
static bool s_inv_off;

// Panel power state (ui_pwr_t, declared in ui.h). A single state machine
// instead of several flags.
static ui_pwr_t s_pwr;

// Last moment a person did something (a touch, a page change, a brightness
// request, USB plugged in). Deliberately NOT LVGL's inactivity counter: that
// one is a shared global which any pressed pointer sample refreshes, and it is
// reset by ui_wake() itself, so a stuck touch panel or a misbehaving caller
// would silently keep the screen awake forever. Nothing in the refresh path
// writes this: not the samples, not the charts, not the status line.
static uint32_t s_user_ms;

// Last transition and last wake, for the platform log.
static ui_power_reason_t s_reason;
static ui_wake_source_t s_wake;
static bool s_sleep_sent;

// AMOLED care: the pixel-shift and brightness policy, plus the copy of its
// configuration that ui.c owns. The module is pure logic; everything it
// decides is applied here.
static oled_care_t s_care;
static bool s_care_enabled;
static uint16_t s_care_interval_s;
static uint8_t s_care_dim_percent;

#define UI_BATTERY_TIMEOUT_S 30

// Extra idle seconds after dimming before the panel is put to sleep.
// On battery DIMMED is skipped: it goes straight to sleep.
#define UI_SLEEP_AFTER_DIM_S 30

// How fresh a touch has to be to count as "the user is here" when the state is
// read between press events. It is a safety net, not the main wake path: the
// touch driver and the PRESSED handler wake the panel as soon as they run.
#define UI_ACTIVITY_WINDOW_MS 1500U

// Both are defined with the rest of the state machine, further down; the page
// building code above them needs them first.
static void note_user_activity(void);
static void wake_with(ui_wake_source_t source);
static void apply_care_config(void);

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

// -----------------------------------------------------------------------------
// Measurement state
// -----------------------------------------------------------------------------

// A metric's value as text: the number, or "--" when it is not available.
// NAN never becomes a zero here, and fmt_value() is the one place that decides.
static void value_text(
    char *buf,
    size_t len,
    air_metric_t metric,
    float value) {
    fmt_value(buf, len, metric, value);
}

// The UI palette is deliberately narrower than the five-level classification:
// the word carries the detail, the colour carries the urgency. GOOD and FAIR
// therefore share the calm teal, and no state is ever told by colour alone.
static uint32_t level_rgb(air_level_t level) {
    switch (level) {
        case AIR_LVL_GOOD:
        case AIR_LVL_FAIR:
            return C_NORMAL;

        case AIR_LVL_MODERATE:
            return C_WARN;

        case AIR_LVL_POOR:
        case AIR_LVL_BAD:
            return C_CRIT;

        default:
            return C_IDLE;
    }
}

// The state word and colour for a headline measurement.
//
//   * A value that is not available says so instead of showing a stale or
//     invented number.
//   * A value that is stale keeps its last known number but is dimmed and
//     labelled, so a reading from minutes ago cannot pass for a current one.
static void state_style(
    float value,
    air_level_t level,
    bool stale,
    uint32_t *rgb,
    const char **word) {
    if (!isfinite(value)) {
        // "Not available" is a word, not a dash: a row of dashes reads like a
        // formatting fault, and the same word is used for a subsystem that is
        // not running on the System page.
        *rgb = C_IDLE;
        *word = T(STR_ST_NA);
        return;
    }

    if (stale) {
        *rgb = C_IDLE;
        *word = T(STR_ST_STALE);
        return;
    }

    *rgb = level_rgb(level);
    *word = i18n_level(level);
}

// The colour for a value: the readout white while it is current, the dim
// technical grey when it is not available or not current. A number that is not
// current must not look like a measurement taken just now, and one that is not
// available must not look like either.
static uint32_t value_rgb(float value, bool stale) {
    return (!isfinite(value) || stale) ? C_DIM : C_TEXT;
}

// A human byte count for the system page: "42K" or "1.2M".
static void size_text(char *buf, size_t len, uint32_t bytes) {
    const uint32_t kb = bytes / 1024U;

    if (kb >= 1024U) {
        snprintf(buf, len, "%u.%uM", (unsigned) (kb / 1024U),
                 (unsigned) ((kb % 1024U) / 100U));
        return;
    }

    snprintf(buf, len, "%uK", (unsigned) kb);
}

// -----------------------------------------------------------------------------
// Components
// -----------------------------------------------------------------------------

// A readout: a caption, the number and an optional unit on one vertical axis.
// The offsets are derived from the value font's own line height, so a headline
// figure and a secondary one stay aligned with each other.
static void readout_create(
    readout_t *r,
    lv_obj_t *parent,
    const lv_font_t *font_value,
    int x,
    int y,
    const char *caption,
    const char *unit) {
    const int h = lv_font_get_line_height(font_value);

    r->cap = make_label(parent, &ui_font_14, C_DIM);
    lv_obj_set_style_text_align(r->cap, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(r->cap, caption != NULL ? caption : "");
    lv_obj_align(r->cap, LV_ALIGN_CENTER, x, y - h / 2 - 12);

    r->val = make_label(parent, font_value, C_TEXT);
    lv_obj_set_style_text_align(r->val, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(r->val, LV_ALIGN_CENTER, x, y);

    r->unit = NULL;

    if (unit != NULL && unit[0] != '\0') {
        r->unit = make_label(parent, &ui_font_16, C_DIM);
        lv_obj_set_style_text_align(r->unit, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(r->unit, unit);
        lv_obj_align(r->unit, LV_ALIGN_CENTER, x, y + h / 2 + 14);
    }
}

// Write a readout's number and colour. Both setters already no-op when the
// value did not change, which is what keeps an idle page from redrawing.
static void readout_set(readout_t *r, const char *text, uint32_t rgb) {
    if (r == NULL) {
        return;
    }

    label_set_text(r->val, text);
    label_set_color(r->val, rgb);
}

// The 270-degree ring. It is only ever the frame and the scale: the value is
// read off the pointer, never off a filled arc, so the ring can stay a
// hairline and does not need a second style for the indicator.
static lv_obj_t *ring_create(lv_obj_t *parent) {
    lv_obj_t *ring = lv_arc_create(parent);

    lv_obj_set_size(ring, RING_D, RING_D);
    lv_obj_center(ring);

    lv_arc_set_rotation(ring, 0);
    lv_arc_set_bg_angles(ring, (int32_t) RING_START_DEG,
                         (int32_t) RING_START_DEG + (int32_t) RING_SWEEP_DEG -
                         360);
    lv_arc_set_range(ring, 0, 100);
    lv_arc_set_value(ring, 0);

    lv_obj_remove_style(ring, NULL, LV_PART_KNOB);
    lv_obj_set_clickable(ring, false);

    lv_obj_set_style_arc_width(ring, RING_TRACK_W, LV_PART_MAIN);
    lv_obj_set_style_arc_color(ring, col(C_GRID), LV_PART_MAIN);

    // The indicator is never drawn: the pointer replaces it.
    lv_obj_set_style_arc_width(ring, 0, LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(ring, LV_OPA_TRANSP, LV_PART_INDICATOR);

    lv_obj_set_event_bubble(ring, true);

    return ring;
}

// Place the pointer at `fraction` of the sweep, or hide it when there is no
// value. Integer coordinates are used on purpose: lv_point_precise_t is a float
// pair only when LV_USE_FLOAT is on, and the firmware's LVGL runs without it.
static void needle_set(scale_t *s, float fraction) {
    if (s == NULL || s->needle == NULL) {
        return;
    }

    // `!(fraction >= 0)` is also true for NAN, which is what an unavailable
    // measurement is.
    if (!(fraction >= 0.0f)) {
        if (!s->needle_hidden) {
            lv_obj_set_hidden(s->needle, true);
            s->needle_hidden = true;
        }

        return;
    }

    if (fraction > 1.0f) {
        fraction = 1.0f;
    }

    // Already there and visible: rewriting the points would invalidate the
    // pointer for no visual change. NaN never equals anything, so the guard is
    // only reached with a real position.
    if (!s->needle_hidden && s->needle_fraction == fraction) {
        return;
    }

    s->needle_fraction = fraction;

    const float rad =
            (RING_START_DEG + RING_SWEEP_DEG * fraction) * 0.01745329252f;
    const float ca = cosf(rad);
    const float sa = sinf(rad);
    const float half = NEEDLE_LEN / 2.0f;

    s->pts[0].x = (lv_value_precise_t) (NEEDLE_BOX / 2.0f - half * ca);
    s->pts[0].y = (lv_value_precise_t) (NEEDLE_BOX / 2.0f - half * sa);
    s->pts[1].x = (lv_value_precise_t) (NEEDLE_BOX / 2.0f + half * ca);
    s->pts[1].y = (lv_value_precise_t) (NEEDLE_BOX / 2.0f + half * sa);

    lv_line_set_points_mutable(s->needle, s->pts, 2);

    lv_obj_align(
        s->needle,
        LV_ALIGN_CENTER,
        (lv_coord_t) lroundf(NEEDLE_MID * ca),
        (lv_coord_t) lroundf(NEEDLE_MID * sa)
    );

    if (s->needle_hidden) {
        lv_obj_set_hidden(s->needle, false);
        s->needle_hidden = false;
    }
}

// The headline scale: the ring, the pointer, the caption with its unit, the big
// number and the state word under it.
static void scale_create(
    scale_t *s,
    lv_obj_t *parent,
    const lv_font_t *font_value) {
    s->arc = ring_create(parent);

    s->needle = lv_line_create(parent);
    lv_obj_remove_style_all(s->needle);
    lv_obj_set_size(s->needle, NEEDLE_BOX, NEEDLE_BOX);
    lv_obj_set_style_line_width(s->needle, NEEDLE_W, 0);
    lv_obj_set_style_line_color(s->needle, col(C_NORMAL), 0);
    lv_obj_set_style_line_rounded(s->needle, true, 0);
    lv_obj_set_hidden(s->needle, true);
    s->needle_hidden = true;
    s->needle_fraction = -1.0f;

    s->cap = make_label(parent, &ui_font_14, C_DIM);
    lv_obj_set_style_text_align(s->cap, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s->cap, LV_ALIGN_CENTER, 0, -92);

    s->val = make_label(parent, font_value, C_TEXT);
    lv_obj_align(s->val, LV_ALIGN_CENTER, 0, -38);

    s->level = make_label(parent, &ui_font_14, C_DIM);
    lv_obj_align(s->level, LV_ALIGN_CENTER, 0, 24);
}

// Where the value sits in its band, 0..1. A metric with no band of its own, or
// no value, has no position. This is the project's existing display band
// (air_gauge_min/max) and not a new scale.
static float scale_fraction(air_metric_t metric, float value) {
    const float lo = air_gauge_min(metric);
    const float hi = air_gauge_max(metric);

    if (!isfinite(value) || !isfinite(lo) || !isfinite(hi) || hi <= lo) {
        return NAN;
    }

    float fraction = (value - lo) / (hi - lo);

    if (fraction < 0.0f) {
        fraction = 0.0f;
    }

    if (fraction > 1.0f) {
        fraction = 1.0f;
    }

    return fraction;
}

// The whole sample, as a position on the same sweep: one fifth of the dial per
// level. This is the qualitative reading the overview's ring shows, so its
// pointer, number and word all describe the sample rather than only the CO2
// figure printed inside it.
static float level_fraction(air_level_t level) {
    switch (level) {
        case AIR_LVL_GOOD:     return 0.2f;
        case AIR_LVL_FAIR:     return 0.4f;
        case AIR_LVL_MODERATE: return 0.6f;
        case AIR_LVL_POOR:     return 0.8f;
        case AIR_LVL_BAD:      return 1.0f;
        default:               return NAN;
    }
}

// Shared tail of the two scale writers: paint the number, its caption, the
// state word and the pointer. The colour and the word arrive already resolved,
// because the measurement rings resolve them from their own value while the
// Overview ring resolves them from the whole sample's classification.
static void scale_paint(
    scale_t *s,
    air_metric_t metric,
    float value,
    bool stale,
    uint32_t rgb,
    const char *word,
    bool show_needle,
    float fraction) {
    if (s == NULL || s->arc == NULL) {
        return;
    }

    char buf[16];

    value_text(buf, sizeof(buf), metric, value);
    label_set_text(s->val, buf);

    // A value that is not current is not written in the readout white: the
    // number is still the last known one, and it should not look like a
    // measurement taken just now.
    label_set_color(s->val, value_rgb(value, stale));

    // The pointer is part of "this is a current measurement": the ring keeps
    // the last known number, dimmed, but nothing points at it once the reading
    // is not current, or not there at all.
    if (show_needle) {
        needle_set(s, fraction);
    } else {
        needle_set(s, NAN);
    }

    char cap[40];
    const char *unit = air_metric_unit_ui(metric);

    if (unit[0] == '\0') {
        snprintf(cap, sizeof(cap), "%s", i18n_metric(metric));
    } else {
        snprintf(cap, sizeof(cap), "%s %s", i18n_metric(metric), unit);
    }

    label_set_text(s->cap, cap);
    label_set_text(s->level, word);
    label_set_color(s->level, rgb);

    // The pointer takes the same colour as the word, so the mark and the state
    // it belongs to are never two different stories.
    if (s->needle != NULL) {
        const lv_color_t want = col(rgb);

        if (!lv_color_eq(
                lv_obj_get_style_line_color(s->needle, 0),
                want)) {
            lv_obj_set_style_line_color(s->needle, want, 0);
        }
    }
}

// A measurement ring: number, word and colour all come from its own metric.
static void scale_set(
    scale_t *s,
    air_metric_t metric,
    float value,
    air_level_t level,
    bool stale,
    float fraction) {
    uint32_t rgb;
    const char *word;

    state_style(value, level, stale, &rgb, &word);

    scale_paint(s, metric, value, stale, rgb, word,
                isfinite(value) && !stale, fraction);
}

// The Overview ring. Its number is CO2, but the word and the pointer describe
// the WHOLE sample: the classification comes from air_overall(), which ignores
// the metrics that have no level.
//
// Keying the word off the CO2 value -- which is what this page used to do --
// turned a perfectly valid PM2.5 / VOC / NOx classification into "not
// available" whenever the CO2 channel alone was missing. Only the number and
// its colour follow CO2 here, so a missing CO2 reads "--" while the
// classification it sits inside still reads the real level.
static void scale_set_overall(
    scale_t *s,
    float co2,
    air_level_t overall,
    bool stale,
    float fraction) {
    uint32_t rgb;
    const char *word;

    if (stale) {
        rgb = C_IDLE;
        word = T(STR_ST_STALE);
    } else if (overall == AIR_LVL_UNKNOWN) {
        // UNKNOWN only when NOT ONE metric of the sample has a level, which is
        // what "nothing to classify" means; a missing CO2 alone is not that.
        rgb = C_IDLE;
        word = T(STR_ST_NA);
    } else {
        rgb = level_rgb(overall);
        word = i18n_level(overall);
    }

    scale_paint(s, AIR_CO2, co2, stale, rgb, word,
                !stale && overall != AIR_LVL_UNKNOWN, fraction);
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
        col(C_GRID),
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
//
// Returns the number of output points that carry a measurement. That is the
// only honest measure of how full the window is -- the alternative, calling
// air_history_series() a second time to count, would scan the history twice
// for a number this pass already has.
static int chart_refresh_axis(
    lv_obj_t *chart,
    lv_chart_series_t *ser,
    air_metric_t metric,
    lv_chart_axis_t axis) {
    if (chart == NULL || ser == NULL || s_hist == NULL) {
        return 0;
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

    // Count the points that carry a measurement, and check whether the series
    // already holds exactly this one, in the same pass. Rewriting a series has
    // a cost out of all proportion to what changed: the chart is in SHIFT
    // update mode, so every single point write invalidates the whole object,
    // and it also costs a history scan and a chart refresh. The series only
    // changes when the history does, so an identical one -- a steady reading,
    // or a metric with no sensor at all -- can be skipped.
    int32_t *current = lv_chart_get_series_y_array(chart, ser);
    bool unchanged = current != NULL;
    int valid = 0;

    for (int i = 0; i < CHART_POINTS; i++) {
        const int32_t point = chart_point(points[i], scale);

        if (point != LV_CHART_POINT_NONE) {
            valid++;
        }

        if (unchanged && current[i] != point) {
            unchanged = false;
        }
    }

    if (unchanged) {
        return valid;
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

    return valid;
}

static int chart_refresh(
    lv_obj_t *chart,
    lv_chart_series_t *ser,
    air_metric_t metric) {
    return chart_refresh_axis(
        chart,
        ser,
        metric,
        LV_CHART_AXIS_PRIMARY_Y
    );
}

// History state for one series.
//
// The window is classified from the number of points that actually carry a
// measurement, never from "is there any break in the line": a device that was
// just switched on has a partly filled window, and calling that "no data"
// hides the readings it does have. A break is still drawn as a break -- no
// point is ever interpolated to fill it -- so the state word and the line can
// disagree about nothing.
//
// `live` is the current reading for the same metric, which is a different
// question: a window can be full of valid samples and the sensor can have
// stopped responding a minute ago.
static void hist_state_set(int index, int valid, float live, bool stale) {
    if (index < 0 || index >= 2 || s_hist_state[index] == NULL) {
        return;
    }

    // The decision is pure (history.c), so the five states are exercised by the
    // host tests without LVGL. This function only paints the result.
    const air_window_state_t state =
            air_history_window_state(valid, CHART_POINTS, isfinite(live), stale);

    str_id_t id = STR_COUNT;
    uint32_t rgb = C_IDLE;

    switch (state) {
    case AIR_WIN_UNAVAILABLE:
        // Not one slot in the window and nothing current either: the source is
        // not reporting at all, which is not the same as "there is history and
        // it is empty".
        id = STR_ST_NA;
        break;

    case AIR_WIN_STALE:
        id = STR_ST_STALE;
        rgb = C_WARN;
        break;

    case AIR_WIN_GAP:
        id = STR_HIST_GAP;
        break;

    case AIR_WIN_PARTIAL:
        id = STR_HIST_PARTIAL;
        break;

    case AIR_WIN_COMPLETE:
    default:
        // Complete and current: there is nothing to say, and the word is
        // removed rather than left over from the previous state.
        break;
    }

    if (id == STR_COUNT) {
        lv_obj_set_hidden(s_hist_state[index], true);
        return;
    }

    label_set_text(s_hist_state[index], T(id));
    label_set_color(s_hist_state[index], rgb);
    lv_obj_set_hidden(s_hist_state[index], false);
}

// -----------------------------------------------------------------------------
// Page construction
// -----------------------------------------------------------------------------

// A page title, always in the same place and the same weight: it is what makes
// the six screens read as one instrument.
static lv_obj_t *page_title(lv_obj_t *tile, str_id_t id) {
    lv_obj_t *title = make_label(tile, &ui_font_14, C_DIM);

    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(title, T(id));
    lv_obj_align(title, LV_ALIGN_CENTER, 0, Y_TITLE);

    return title;
}

// "<name> <unit>" for a readout caption, so a number on the face carries its
// unit without a second label.
static void caption_text(
    char *buf,
    size_t len,
    air_metric_t metric,
    const char *name) {
    const char *unit = air_metric_unit_ui(metric);

    if (name == NULL) {
        name = i18n_metric(metric);
    }

    if (unit[0] == '\0') {
        snprintf(buf, len, "%s", name);
        return;
    }

    snprintf(buf, len, "%s %s", name, unit);
}

// Overview: the ring is the overall status, the number inside it is CO2 and the
// line under it says why or what to do. PM2.5, temperature and humidity follow
// underneath.
static void build_overview(lv_obj_t *tile) {
    page_title(tile, STR_PAGE_OVERVIEW);

    scale_create(&s_ov_ring, tile, &ui_font_48);

    s_ov_sub = make_label(tile, &ui_font_14, C_IDLE);
    lv_obj_set_style_text_align(s_ov_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_ov_sub, "");
    lv_obj_align(s_ov_sub, LV_ALIGN_CENTER, 0, 58);

    char cap[40];

    caption_text(cap, sizeof(cap), AIR_PM25, NULL);
    readout_create(&s_ov_sec[0], tile, &ui_font_22, -100, 112, cap, NULL);

    caption_text(cap, sizeof(cap), AIR_TEMP, T(STR_LBL_TEMP));
    readout_create(&s_ov_sec[1], tile, &ui_font_22, 0, 112, cap, NULL);

    caption_text(cap, sizeof(cap), AIR_HUM, T(STR_LBL_HUM));
    readout_create(&s_ov_sec[2], tile, &ui_font_22, 100, 112, cap, NULL);
}

// Particles: PM2.5 is the headline. The three other fractions share its unit
// and follow it underneath.
static void build_particles(lv_obj_t *tile) {
    page_title(tile, STR_PAGE_PARTICLES);

    scale_create(&s_pm_ring, tile, &ui_font_48);

    static const air_metric_t others[3] = {
        AIR_PM1, AIR_PM4, AIR_PM10,
    };

    for (int i = 0; i < 3; i++) {
        readout_create(
            &s_pm_other[i],
            tile,
            &ui_font_22,
            (i - 1) * 100,
            112,
            i18n_metric(others[i]),
            NULL
        );
    }
}

// Gases: CO2 in ppm on the scale, then the two Sensirion indices. An index is
// not a concentration, and the caption says so instead of letting a bare
// number be read as ppm.
static void build_gases(lv_obj_t *tile) {
    page_title(tile, STR_PAGE_GASES);

    scale_create(&s_gas_co2, tile, &ui_font_48);

    char cap[40];

    caption_text(cap, sizeof(cap), AIR_VOC, NULL);
    readout_create(&s_gas_voc, tile, &ui_font_22, -100, 112, cap, NULL);

    caption_text(cap, sizeof(cap), AIR_NOX, NULL);
    readout_create(&s_gas_nox, tile, &ui_font_22, 100, 112, cap, NULL);
}

// Environment: three rows, the name on the left and the reading with its unit
// on the right. The note is there because the microphone number is not a
// calibrated sound level and the screen must not pretend otherwise.
static void build_environment(lv_obj_t *tile) {
    page_title(tile, STR_PAGE_ENVIRONMENT);

    ring_create(tile);

    static const str_id_t names[3] = {
        STR_LBL_TEMP, STR_LBL_HUM, STR_PAGE_NOISE,
    };

    for (int i = 0; i < 3; i++) {
        const int y = -76 + i * 56;

        lv_obj_t *name = make_label(tile, &ui_font_14, C_DIM);

        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_width(name, 170);
        lv_label_set_text(name, T(names[i]));
        lv_obj_align(name, LV_ALIGN_CENTER, -40, y);

        s_env_val[i] = make_label(tile, &ui_font_28, C_TEXT);

        lv_obj_set_style_text_align(s_env_val[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_width(s_env_val[i], 170);
        lv_label_set_text(s_env_val[i], "");
        lv_obj_align(s_env_val[i], LV_ALIGN_CENTER, 40, y);
    }

    s_env_note = make_label(tile, &ui_font_14, C_FAINT);

    lv_obj_set_style_text_align(s_env_note, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_env_note, T(STR_NOISE_NOTE));
    lv_obj_align(s_env_note, LV_ALIGN_CENTER, 0, 110);
}

// History: one window of CO2 and PM2.5, each column a legend for the line it
// describes, then the two series on one chart. An interval with no measurement
// is left as a break in the line: nothing is drawn through it.
static void build_history(lv_obj_t *tile) {
    // Full bleed and below everything else on the page.
    chart_create(&s_hist_chart, &s_hist_ser_co2, tile, 430, 84, C_NORMAL);
    s_hist_ser_pm = chart_add_secondary(s_hist_chart, C_WARN);
    lv_obj_align(s_hist_chart, LV_ALIGN_CENTER, 0, 94);

    page_title(tile, STR_PAGE_HISTORY);

    ring_create(tile);

    s_hist_span = make_label(tile, &ui_font_14, C_DIM);
    lv_obj_set_style_text_align(s_hist_span, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_hist_span, "");
    lv_obj_align(s_hist_span, LV_ALIGN_CENTER, 0, -100);

    static const uint32_t col_rgb[2] = {C_NORMAL, C_WARN};
    static const air_metric_t cols[2] = {AIR_CO2, AIR_PM25};

    for (int i = 0; i < 2; i++) {
        const int x = (i == 0) ? -92 : 92;

        char cap[40];

        snprintf(cap, sizeof(cap), "%s %s", i18n_metric(cols[i]),
                 T(STR_LBL_NOW));

        lv_obj_t *name = make_label(tile, &ui_font_14, col_rgb[i]);

        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(name, cap);
        lv_obj_align(name, LV_ALIGN_CENTER, x, -72);

        s_hist_cur[i] = make_label(tile, &ui_font_28, C_TEXT);
        lv_obj_set_style_text_align(s_hist_cur[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(s_hist_cur[i], "");
        lv_obj_align(s_hist_cur[i], LV_ALIGN_CENTER, x, -36);

        s_hist_lo[i] = make_label(tile, &ui_font_14, C_FAINT);
        lv_obj_set_style_text_align(s_hist_lo[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(s_hist_lo[i], "");
        lv_obj_align(s_hist_lo[i], LV_ALIGN_CENTER, x, -8);

        s_hist_hi[i] = make_label(tile, &ui_font_14, C_FAINT);
        lv_obj_set_style_text_align(s_hist_hi[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(s_hist_hi[i], "");
        lv_obj_align(s_hist_hi[i], LV_ALIGN_CENTER, x, 10);

        // Where the window stands for this series: no data, partial or stale.
        // Below the statistics and above the chart, so it is read with the
        // number it describes.
        s_hist_state[i] = make_label(tile, &ui_font_14, C_IDLE);
        lv_obj_set_style_text_align(s_hist_state[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(s_hist_state[i], "");
        lv_obj_set_hidden(s_hist_state[i], true);
        lv_obj_align(s_hist_state[i], LV_ALIGN_CENTER, x, 32);
    }
}

// -----------------------------------------------------------------------------
// System page
// -----------------------------------------------------------------------------

// The six subsystems the screen has room for. The names that are words are
// localized; SEN66, Wi-Fi, MQTT and RTC are the names they are known by.
static const diag_subsys_id_t SYS_IDS[SYS_ROW_COUNT] = {
    DIAG_SUB_SEN66,
    DIAG_SUB_MIC,
    DIAG_SUB_AUDIO,
    DIAG_SUB_WIFI,
    DIAG_SUB_MQTT,
    DIAG_SUB_RTC,
};

static const char *subsys_name(diag_subsys_id_t id) {
    switch (id) {
        case DIAG_SUB_MIC:   return T(STR_LBL_MIC);
        case DIAG_SUB_AUDIO: return T(STR_LBL_AUDIO);
        case DIAG_SUB_SEN66: return "SEN66";
        case DIAG_SUB_WIFI:  return "Wi-Fi";
        case DIAG_SUB_MQTT:  return "MQTT";
        case DIAG_SUB_RTC:   return "RTC";
        default:             return diag_subsys_label(id);
    }
}

// The state as a word. Two of the availability values share one on purpose:
// "not running here" and "deliberately off" are the same thing to the person
// reading the screen, and inventing a distinction only the colour could carry
// would be worse than not making it.
static const char *avail_word(diag_avail_t avail) {
    switch (avail) {
        case DIAG_AVAIL_OK:          return T(STR_ST_OK);
        case DIAG_AVAIL_DEGRADED:    return T(STR_ST_WARN);
        case DIAG_AVAIL_UNAVAILABLE: return T(STR_ST_OFF);
        case DIAG_AVAIL_DISABLED:    return T(STR_ST_OFF);
        default:                     return T(STR_ST_NA);
    }
}

// The colour only reinforces the word and the mark.
static uint32_t avail_rgb(diag_avail_t avail) {
    switch (avail) {
        case DIAG_AVAIL_OK:          return C_NORMAL;
        case DIAG_AVAIL_DEGRADED:    return C_WARN;
        case DIAG_AVAIL_UNAVAILABLE: return C_IDLE;
        case DIAG_AVAIL_DISABLED:    return C_IDLE;
        default:                     return C_FAINT;
    }
}

#define SYS_MARK 9

// The mark is a real shape, so a row still reads with the colour gone: a filled
// dot for ok, a hollow one for degraded, a dash for a subsystem that is not
// running, and a faint hollow dot when the firmware does not report it at all.
static void sys_mark_set(lv_obj_t *mark, diag_avail_t avail) {
    if (mark == NULL) {
        return;
    }

    switch (avail) {
        case DIAG_AVAIL_OK:
            lv_obj_set_size(mark, SYS_MARK, SYS_MARK);
            lv_obj_set_style_radius(mark, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_border_width(mark, 0, 0);
            lv_obj_set_style_bg_opa(mark, LV_OPA_COVER, 0);
            bg_set_color(mark, C_NORMAL);
            break;

        case DIAG_AVAIL_DEGRADED:
            lv_obj_set_size(mark, SYS_MARK, SYS_MARK);
            lv_obj_set_style_radius(mark, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(mark, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(mark, 2, 0);
            lv_obj_set_style_border_color(mark, col(C_WARN), 0);
            break;

        case DIAG_AVAIL_UNAVAILABLE:
        case DIAG_AVAIL_DISABLED:
            lv_obj_set_size(mark, SYS_MARK, 2);
            lv_obj_set_style_radius(mark, 1, 0);
            lv_obj_set_style_border_width(mark, 0, 0);
            lv_obj_set_style_bg_opa(mark, LV_OPA_COVER, 0);
            bg_set_color(mark, C_IDLE);
            break;

        default:
            lv_obj_set_size(mark, SYS_MARK, SYS_MARK);
            lv_obj_set_style_radius(mark, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(mark, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(mark, 2, 0);
            lv_obj_set_style_border_color(mark, col(C_FAINT), 0);
            break;
    }
}

static void build_system(lv_obj_t *tile) {
    page_title(tile, STR_PAGE_SYSTEM);

    ring_create(tile);

    for (int i = 0; i < SYS_ROW_COUNT; i++) {
        const int y = -92 + i * 27;

        sysrow_t *row = &s_sys_rows[i];

        // -1 so the first refresh always paints the mark.
        row->last = -1;

        row->mark = plain(tile);
        lv_obj_set_size(row->mark, SYS_MARK, SYS_MARK);
        lv_obj_set_style_radius(row->mark, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(row->mark, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row->mark, col(C_FAINT), 0);
        lv_obj_align(row->mark, LV_ALIGN_CENTER, -116, y);

        row->label = make_label(tile, &ui_font_14, C_TEXT);
        lv_obj_set_style_text_align(row->label, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_width(row->label, 150);
        lv_label_set_text(row->label, subsys_name(SYS_IDS[i]));
        lv_obj_align(row->label, LV_ALIGN_CENTER, -22, y);

        row->state = make_label(tile, &ui_font_14, C_FAINT);
        lv_obj_set_style_text_align(row->state, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_width(row->state, 80);
        lv_label_set_text(row->state, T(STR_ST_NA));
        lv_obj_align(row->state, LV_ALIGN_CENTER, 84, y);
    }

    s_sys_version = make_label(tile, &ui_font_14, C_DIM);
    lv_obj_set_style_text_align(s_sys_version, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_sys_version, "");
    lv_obj_align(s_sys_version, LV_ALIGN_CENTER, 0, 76);

    s_sys_mem = make_label(tile, &ui_font_14, C_FAINT);
    lv_obj_set_style_text_align(s_sys_mem, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_sys_mem, "");
    lv_obj_align(s_sys_mem, LV_ALIGN_CENTER, 0, 98);

    s_sys_update = make_label(tile, &ui_font_14, C_FAINT);
    lv_obj_set_style_text_align(s_sys_update, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_sys_update, "");
    lv_obj_align(s_sys_update, LV_ALIGN_CENTER, 0, 120);
}

// Push the stored snapshot into the widgets. Every setter below is a no-op when
// its value did not change, and the marks are only repainted when a state
// actually moved, so a steady device redraws none of this.
static void sys_refresh(void) {
    if (s_sys_version == NULL) {
        return;
    }

    for (int i = 0; i < SYS_ROW_COUNT; i++) {
        const diag_avail_t avail = s_sys.sub[i];

        if (s_sys_rows[i].last == (int8_t) avail) {
            continue;
        }

        s_sys_rows[i].last = (int8_t) avail;

        sys_mark_set(s_sys_rows[i].mark, avail);
        label_set_text(s_sys_rows[i].state, avail_word(avail));
        label_set_color(s_sys_rows[i].state, avail_rgb(avail));
    }

    char buf[96];
    char heap[16];
    char psram[16];

    if (s_sys.have_heap) {
        size_text(heap, sizeof(heap), s_sys.heap_free);
    } else {
        snprintf(heap, sizeof(heap), "--");
    }

    if (s_sys.have_psram) {
        size_text(psram, sizeof(psram), s_sys.psram_free);
    } else {
        snprintf(psram, sizeof(psram), "--");
    }

    snprintf(buf, sizeof(buf), "%s  %s", s_sys.version, s_sys.slot);
    label_set_text(s_sys_version, buf);

    snprintf(buf, sizeof(buf), "%s %s  PSRAM %s", T(STR_LBL_HEAP), heap, psram);
    label_set_text(s_sys_mem, buf);

    if (s_sys.ota_busy) {
        snprintf(buf, sizeof(buf), "%s %u%%", T(STR_LBL_UPDATE),
                 (unsigned) s_sys.ota_percent);
    } else {
        snprintf(buf, sizeof(buf), "%s %s", T(STR_LBL_UPDATE),
                 s_sys.ota_state[0] != '\0' ? s_sys.ota_state : "--");
    }

    label_set_text(s_sys_update, buf);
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
        C_TEXT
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
        C_DIM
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
        C_TEXT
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
        C_FAINT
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
            C_DIM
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
            C_TEXT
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
// Screen status and page indicators
// -----------------------------------------------------------------------------

static void build_chrome(lv_obj_t *scr) {
    // Time and network information sit above the ring, inside it.
    s_status_time = make_label(
        scr,
        &ui_font_16,
        C_TEXT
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
        C_FAINT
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
        C_DIM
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
        C_WARN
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
            col(C_GRID),
            0
        );

        lv_obj_set_hidden(s_dots[i], true);
        lv_obj_set_event_bubble(s_dots[i], true);
    }
}

static void layout_dots(void) {
    const int gap = DOTS_GAP;
    const int x0 = -(s_cols - 1) * gap / 2;

    for (int c = 0; c < s_cols; c++) {
        lv_obj_t *dot = s_dots[c];

        lv_obj_set_hidden(dot, false);

        lv_obj_align(
            dot,
            LV_ALIGN_BOTTOM_MID,
            x0 + c * gap,
            DOTS_BOTTOM
        );
    }
}

static void update_dots(void) {
    for (int c = 0; c < s_cols; c++) {
        bg_set_color(
            s_dots[c],
            c == s_cur_col ? C_TEXT : C_GRID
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

    wake_with(UI_WAKE_TOUCH);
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

    s_reason = UI_REASON_NONE;
    s_wake = UI_WAKE_NONE;
    s_sleep_sent = false;

    s_care_enabled = cfg->care_enabled;
    s_care_interval_s = cfg->care_shift_interval_s;
    s_care_dim_percent = cfg->dim_brightness_percent;

    // Idle time starts counting at boot, not at whatever moment LVGL created
    // the display.
    note_user_activity();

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

    /*
     * Single translation boundary for the AMOLED pixel shift. Every visible
     * widget lives inside this container and nothing is a direct child of the
     * screen except it, so moving the container moves the whole UI and its
     * touch hit-testing together. It is created with plain() (all styles
     * removed) so the default theme's card padding cannot displace the
     * aligned children, and its background is transparent so the black screen
     * shows through the strip it vacates.
     */
    s_root = plain(scr);

    lv_obj_set_size(
        s_root,
        SCR_W,
        SCR_H
    );

    lv_obj_set_pos(s_root, 0, 0);

    lv_obj_set_style_bg_opa(
        s_root,
        LV_OPA_TRANSP,
        0
    );

    s_tv = lv_tileview_create(s_root);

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
            case PAGE_OVERVIEW:
                build_overview(tile);
                break;

            case PAGE_PARTICLES:
                build_particles(tile);
                break;

            case PAGE_GASES:
                build_gases(tile);
                break;

            case PAGE_ENVIRONMENT:
                build_environment(tile);
                break;

            case PAGE_HISTORY:
                build_history(tile);
                break;

            case PAGE_SYSTEM:
                build_system(tile);
                break;

            default:
                break;
        }

        s_page_col[p] = s_cols;
        s_cols++;
    }

    // An empty pages_mask must still produce a usable page.
    if (s_cols == 0) {
        lv_obj_t *tile = lv_tileview_add_tile(
            s_tv,
            0,
            0,
            LV_DIR_HOR
        );

        lv_obj_set_scrollable(tile, false);
        lv_obj_set_event_bubble(tile, true);

        build_overview(tile);

        s_page_col[PAGE_OVERVIEW] = 0;
        s_cols = 1;
    }

    build_idle(s_root);
    build_chrome(s_root);

    layout_dots();
    update_dots();

    // AMOLED care policy starts here: (0,0) and the ACTIVE brightness.
    const oled_care_config_t care_cfg = {
        .enabled = s_care_enabled,
        .shift_interval_s = s_care_interval_s,
        .dim_percent = s_care_dim_percent,
        .active_brightness = s_cfg.brightness,
    };

    oled_care_init(&s_care, &care_cfg, lv_tick_get());

    if (s_set_brightness != NULL) {
        s_set_brightness(s_cfg.brightness);
    }
}

void ui_update(const air_sample_t *sample) {
    if (sample == NULL || s_tv == NULL) {
        return;
    }

    // One age for the whole sensor reading, because that is what the sample
    // carries. Noise is deliberately outside it: the microphone is a separate
    // subsystem, so a SEN66 that has gone quiet must never take the sound
    // level down with it.
    const bool stale = s_cfg.stale_after_s != 0 &&
                       sample->age_s > (uint32_t) s_cfg.stale_after_s;

    char text[48];
    char small[16];

    // Each metric is NAN when it is unavailable. That is what keeps a stale
    // value from being presented as a current one, and what lets a
    // microphone-only sample still show noise with the sensor offline.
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

        label_set_text(s_idle_level, i18n_level(global_level));
        label_set_color(s_idle_level, level_rgb(global_level));

        if (s_idle_noise_name != NULL) {
            label_set_text(s_idle_noise_name, i18n_metric(AIR_NOISE));
        }

        // The individual readings stay neutral. The single state word above is
        // the whole of what the classification says, and a colour on a value
        // with no word beside it would be claiming something the screen cannot
        // also say in words.
        for (int m = 0; m < AIR_METRIC_COUNT; m++) {
            if (s_idle_val[m] == NULL) {
                continue;
            }

            const float value = sample_value(sample, (air_metric_t) m);

            value_text(small, sizeof(small), (air_metric_t) m, value);
            label_set_text(s_idle_val[m], small);
        }
    }

    for (int p = 0; p < UI_PAGE_COUNT; p++) {
        if (s_page_col[p] < 0) {
            continue;
        }

        switch (p) {
            case PAGE_OVERVIEW: {
                const air_level_t overall = air_overall(sample);
                const air_metric_t driver = air_overall_driver(sample);

                // The ring, the number inside it and the word under it all
                // describe the whole sample; CO2 is the number because it is
                // the metric the classification follows most often, and the
                // pointer reads the whole sample's level.
                scale_set_overall(&s_ov_ring, co2, overall, stale,
                                  level_fraction(overall));

                if (stale) {
                    // A reading from minutes ago must not be turned into
                    // advice, and the ring already says it is not current.
                    label_set_text(s_ov_sub, "");
                } else if (overall == AIR_LVL_UNKNOWN) {
                    // air_overall() only reports UNKNOWN when NO metric of the
                    // whole sample has a level, so this is the genuinely empty
                    // case, not a missing CO2.
                    label_set_text(s_ov_sub, T(STR_WAITING));
                    label_set_color(s_ov_sub, C_IDLE);
                } else if (overall == AIR_LVL_GOOD) {
                    label_set_text(s_ov_sub, T(STR_ALL_OK));
                    label_set_color(s_ov_sub, C_DIM);
                } else {
                    /*
                     * "Ventilate" is only advice when opening a window can act
                     * on the metric that is driving the level: CO2 and VOC are
                     * what the room itself produces. High PM2.5 or NOx usually
                     * comes from outside, so the line names the driver instead
                     * of telling the user to do something that may not help.
                     * The bands are the classification's own; nothing here
                     * invents a threshold.
                     */
                    const bool ventilate =
                            (driver == AIR_CO2 || driver == AIR_VOC) &&
                            overall >= AIR_LVL_MODERATE;

                    if (ventilate) {
                        snprintf(text, sizeof(text), "%s: %s",
                                 T(STR_ADV_VENTILATE), i18n_metric(driver));
                    } else if (driver != AIR_METRIC_UNKNOWN) {
                        snprintf(text, sizeof(text), T(STR_DRIVEN_BY),
                                 i18n_metric(driver));
                    } else {
                        text[0] = '\0';
                    }

                    label_set_text(s_ov_sub, text);
                    label_set_color(s_ov_sub, ventilate ? C_WARN : C_DIM);
                }

                static const air_metric_t sec[3] = {
                    AIR_PM25, AIR_TEMP, AIR_HUM,
                };
                const float values[3] = {pm25, temp, hum};

                for (int i = 0; i < 3; i++) {
                    value_text(text, sizeof(text), sec[i], values[i]);
                    readout_set(&s_ov_sec[i], text,
                                value_rgb(values[i], stale));
                }

                break;
            }

            case PAGE_PARTICLES: {
                scale_set(&s_pm_ring, AIR_PM25, pm25,
                          air_level(AIR_PM25, pm25), stale,
                          scale_fraction(AIR_PM25, pm25));

                static const air_metric_t other[3] = {
                    AIR_PM1, AIR_PM4, AIR_PM10,
                };
                const float values[3] = {pm1, pm4, pm10};

                for (int i = 0; i < 3; i++) {
                    value_text(text, sizeof(text), other[i], values[i]);
                    readout_set(&s_pm_other[i], text,
                                value_rgb(values[i], stale));
                }

                break;
            }

            case PAGE_GASES: {
                scale_set(&s_gas_co2, AIR_CO2, co2,
                          air_level(AIR_CO2, co2), stale,
                          scale_fraction(AIR_CO2, co2));

                value_text(text, sizeof(text), AIR_VOC, voc);
                readout_set(&s_gas_voc, text, value_rgb(voc, stale));

                value_text(text, sizeof(text), AIR_NOX, nox);
                readout_set(&s_gas_nox, text, value_rgb(nox, stale));

                break;
            }

            case PAGE_ENVIRONMENT: {
                static const air_metric_t rows[3] = {
                    AIR_TEMP, AIR_HUM, AIR_NOISE,
                };
                const float values[3] = {temp, hum, noise};

                for (int i = 0; i < 3; i++) {
                    value_text(small, sizeof(small), rows[i], values[i]);

                    const char *unit = air_metric_unit_ui(rows[i]);

                    if (isfinite(values[i]) && unit[0] != '\0') {
                        snprintf(text, sizeof(text), "%s %s", small, unit);
                    } else {
                        snprintf(text, sizeof(text), "%s", small);
                    }

                    label_set_text(s_env_val[i], text);

                    // The sensor's age says nothing about the microphone: the
                    // sound level is a separate subsystem and is current or not
                    // on its own.
                    const bool row_stale =
                            (rows[i] != AIR_NOISE) && stale;

                    label_set_color(s_env_val[i],
                                    value_rgb(values[i], row_stale));
                }

                break;
            }

            case PAGE_HISTORY: {
                snprintf(text, sizeof(text), "%u %s",
                         (unsigned) s_cfg.chart_span_min, T(STR_LBL_MIN));
                label_set_text(s_hist_span, text);

                // Both series come from the same history window; a slot with no
                // measurement stays a break in the line. The refresh returns
                // how many points of the window are actually filled, which is
                // what the state word below is derived from.
                const int valid_co2 =
                        chart_refresh(s_hist_chart, s_hist_ser_co2, AIR_CO2);
                const int valid_pm =
                        chart_refresh_axis(s_hist_chart, s_hist_ser_pm,
                                           AIR_PM25,
                                           LV_CHART_AXIS_SECONDARY_Y);

                static const air_metric_t cols[2] = {
                    AIR_CO2, AIR_PM25,
                };
                const float now[2] = {co2, pm25};
                const int valid[2] = {valid_co2, valid_pm};
                const uint32_t span = (uint32_t) s_cfg.chart_span_min * 60U;

                for (int i = 0; i < 2; i++) {
                    value_text(text, sizeof(text), cols[i], now[i]);
                    label_set_text(s_hist_cur[i], text);

                    float lo;
                    float hi;

                    if (s_hist != NULL &&
                        air_history_range(s_hist, cols[i], span, &lo, &hi) &&
                        isfinite(lo) && isfinite(hi)) {
                        char lo_text[16];
                        char hi_text[16];

                        value_text(lo_text, sizeof(lo_text), cols[i], lo);
                        value_text(hi_text, sizeof(hi_text), cols[i], hi);

                        snprintf(text, sizeof(text), "%s %s",
                                 T(STR_LBL_LO), lo_text);
                        label_set_text(s_hist_lo[i], text);

                        snprintf(text, sizeof(text), "%s %s",
                                 T(STR_LBL_HI), hi_text);
                        label_set_text(s_hist_hi[i], text);
                    } else {
                        // No valid slot in the window: say so rather than
                        // drawing an extreme that does not exist. A missing
                        // measurement never becomes a zero.
                        label_set_text(s_hist_lo[i], "--");
                        label_set_text(s_hist_hi[i], "--");
                    }

                    // The window state for this series, on its own: CO2 and
                    // PM2.5 can have different gaps, so a page-wide verdict
                    // would be wrong for at least one of them.
                    hist_state_set(i, valid[i], now[i], stale);
                }

                break;
            }

            default:
                // The system page is driven by ui_set_system(), not by the
                // measurements.
                break;
        }
    }
}

// Subsystem health for the system page. The snapshot is copied field by field
// into what the screen shows and then dropped: the caller keeps ownership, and
// nothing here is stored that the page cannot display.
void ui_set_system(const diag_snapshot_t *snap) {
    if (snap == NULL) {
        // "The firmware does not report these" is not the same as "they are
        // broken", and the page shows the difference.
        for (int i = 0; i < SYS_ROW_COUNT; i++) {
            s_sys.sub[i] = DIAG_AVAIL_UNKNOWN;
        }

        s_sys.have_heap = false;
        s_sys.heap_free = 0;
        s_sys.have_psram = false;
        s_sys.psram_free = 0;
        s_sys.version[0] = '\0';
        s_sys.slot[0] = '\0';
        s_sys.ota_state[0] = '\0';
        s_sys.ota_busy = false;
        s_sys.ota_percent = 0;
    } else {
        for (int i = 0; i < SYS_ROW_COUNT; i++) {
            s_sys.sub[i] = snap->subsys[SYS_IDS[i]].avail;
        }

        s_sys.have_heap = snap->have_heap;
        s_sys.heap_free = snap->heap_free;
        s_sys.have_psram = snap->have_psram_heap;
        s_sys.psram_free = snap->psram_free;

        snprintf(s_sys.version, sizeof(s_sys.version), "%s", snap->version);
        snprintf(s_sys.slot, sizeof(s_sys.slot), "%s", snap->running_slot);
        snprintf(s_sys.ota_state, sizeof(s_sys.ota_state), "%s",
                 snap->ota_state);

        s_sys.ota_busy = snap->ota_busy;
        s_sys.ota_percent = snap->ota_percent;
    }

    // The page may not have been built (its bit can be off in pages_mask).
    if (s_page_col[PAGE_SYSTEM] >= 0) {
        sys_refresh();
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
                ? (mqtt ? C_NORMAL : C_DIM)
                : C_FAINT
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
                ? C_NORMAL
                : bat_pct < 12
                      ? C_CRIT
                      : bat_pct < 30
                            ? C_WARN
                            : C_DIM;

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
        wake_with(UI_WAKE_USB);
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
    wake_with(UI_WAKE_EXPLICIT);
}

// -----------------------------------------------------------------------------
// Screen power state machine (ACTIVE / DIMMED / SLEEP)
// -----------------------------------------------------------------------------

// The one and only writer of the user-activity clock. Called from the touch
// driver (a pressed sample), from ui_wake() and from a real user action.
static void note_user_activity(void) {
    s_user_ms = lv_tick_get();
}

void ui_note_user_activity(void) {
    note_user_activity();
}

// Effective idle timeout for the power source in use.
//   External power: exactly what was configured, so 0 means "never".
//   Battery: the configured value when it is smaller and not zero, and
//   UI_BATTERY_TIMEOUT_S otherwise. A long timeout cannot keep the cell
//   draining, and every configured value still dims or sleeps earlier.
static uint32_t effective_timeout_s(void) {
    if (!s_on_battery) {
        return s_cfg.screen_timeout_s;
    }

    if (s_cfg.screen_timeout_s != 0 &&
        s_cfg.screen_timeout_s < UI_BATTERY_TIMEOUT_S) {
        return s_cfg.screen_timeout_s;
    }

    return UI_BATTERY_TIMEOUT_S;
}

// Push the configuration ui.c owns into the policy module. The shift schedule
// is only restarted when the interval changed (see oled_care_set_config), so
// this is safe to call for a brightness change too.
static void apply_care_config(void) {
    const oled_care_config_t care_cfg = {
        .enabled = s_care_enabled,
        .shift_interval_s = s_care_interval_s,
        .dim_percent = s_care_dim_percent,
        .active_brightness = s_cfg.brightness,
    };

    oled_care_set_config(&s_care, &care_cfg);
}

static oled_care_state_t care_state_from_pwr(ui_pwr_t state) {
    switch (state) {
        case UI_PWR_DIMMED: return OLED_CARE_STATE_DIMMED;
        case UI_PWR_SLEEP:  return OLED_CARE_STATE_SLEEP;
        default:            return OLED_CARE_STATE_ACTIVE;
    }
}

// Move the content container to the policy's offset. The hit-testing moves
// with it, so touch keeps working on whatever is under the finger.
//
// A shift is not user activity and must not touch the idle clock.
static void apply_offset(oled_care_offset_t offset) {
    if (s_root == NULL) {
        return;
    }

    lv_obj_set_pos(s_root, offset.x, offset.y);

    /*
     * The strip the container vacates has to be repainted too. A shift happens
     * once every few minutes, so invalidating the whole screen is cheaper than
     * reasoning about which areas moved. While the panel is asleep
     * invalidation is disabled and this is a no-op on purpose: the coordinates
     * update and the wake path repaints everything.
     */
    lv_obj_invalidate(lv_screen_active());
}

// Dim the panel to the DIMMED policy level and put the idle summary in front
// of the pages. Only used when externally powered: on battery the panel is put
// to sleep directly instead.
//
// The brightness itself is not applied here: it comes from the AMOLED care
// decision in ui_tick_1s(), which only emits it when the effective value
// actually changed.
static void enter_dimmed(void) {
    s_pwr = UI_PWR_DIMMED;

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

    // The panel is off: tell the policy so it does not re-send this value and
    // so it knows the next update into SLEEP needs no brightness at all.
    oled_care_note_applied_brightness(&s_care, 0U);

    if (s_set_sleep != NULL) {
        s_set_sleep(true);
        s_sleep_sent = true;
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

static void wake_with(ui_wake_source_t source) {
    if (s_tv == NULL) {
        note_user_activity();
        s_idle_s = 0;
        return;
    }

    note_user_activity();

    // Keep LVGL's own counter fresh too. It is not what the timeouts use any
    // more, but anything else asking about inactivity should not see a stale
    // value.
    lv_display_t *display = lv_display_get_default();

    if (display != NULL) {
        lv_display_trigger_activity(display);
    }

    s_idle_s = 0;
    s_wake = source;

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
        s_sleep_sent = false;
    }

    if (s_set_brightness != NULL) {
        s_set_brightness(s_cfg.brightness);
        oled_care_note_applied_brightness(&s_care, s_cfg.brightness);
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

void ui_wake(void) {
    wake_with(UI_WAKE_EXPLICIT);
}

/*
 * Pending requests from the platform side.
 *
 * The HTTP server has its own task and LVGL is not thread-safe, so the web
 * panel (and anything else outside the LVGL task) must not call into the UI
 * directly. It leaves a value here instead, and the 1 Hz UI tick applies it.
 * The cost is up to a second of latency; the alternative is LVGL calls from
 * the server task, which is how a screen ends up half redrawn or stuck.
 *
 * "Last value wins" on purpose: dragging the brightness slider writes this
 * many times per second and only the final value matters.
 */
static volatile bool s_req_brightness_pending;
static volatile uint8_t s_req_brightness;

static volatile bool s_req_care_pending;
static volatile bool s_req_care_enabled;
static volatile uint16_t s_req_care_interval_s;
static volatile uint8_t s_req_care_dim_percent;

void ui_request_brightness(uint8_t level) {
    // Zero is not a brightness: it is Display OFF, which belongs to SLEEP.
    if (level == 0) {
        return;
    }

    s_req_brightness = level;
    s_req_brightness_pending = true;
}

void ui_request_care_config(bool enabled, uint16_t shift_interval_s,
                            uint8_t dim_percent) {
    s_req_care_enabled = enabled;
    s_req_care_interval_s = shift_interval_s;
    s_req_care_dim_percent = dim_percent;
    s_req_care_pending = true;
}

// Apply whatever the platform side asked for. Called from the UI tick, so it
// runs in the LVGL task with the port lock held, and only then are the values
// in ui_config_t and in the care policy touched.
static void apply_pending_requests(void) {
    if (s_req_brightness_pending) {
        s_req_brightness_pending = false;
        ui_set_brightness(s_req_brightness);
    }

    if (s_req_care_pending) {
        s_req_care_pending = false;
        ui_set_care_config(s_req_care_enabled, s_req_care_interval_s,
                           s_req_care_dim_percent);
    }
}

// The web panel's brightness control (the live slider and the saved value).
// It goes through the state machine on purpose: display_set_brightness() on
// the board silently leaves panel sleep, so calling it directly while the UI
// believes the panel is asleep leaves the screen lit with nothing left to turn
// it off again.
//
// LVGL TASK ONLY. From any other task use ui_request_brightness().
void ui_set_brightness(uint8_t level) {
    // Zero is not a brightness, it is "Display OFF", which is what SLEEP does.
    if (level == 0) {
        return;
    }

    s_cfg.brightness = level;

    // The configured brightness is the ceiling for every AMOLED care state, so
    // the policy has to learn about the change before the next update, or it
    // would dim back to the previous value.
    apply_care_config();

    if (s_pwr == UI_PWR_ACTIVE) {
        note_user_activity();

        if (s_set_brightness != NULL) {
            s_set_brightness(level);
            oled_care_note_applied_brightness(&s_care, level);
        }

        return;
    }

    // Asleep or dimmed: the wake reapplies the new level on the way up.
    wake_with(UI_WAKE_BRIGHTNESS);
}

void ui_set_care_config(bool enabled, uint16_t shift_interval_s,
                        uint8_t dim_percent) {
    s_care_enabled = enabled;
    s_care_interval_s = shift_interval_s;
    s_care_dim_percent = dim_percent;

    apply_care_config();
}

void ui_care_debug(oled_care_stats_t *out) {
    if (out == NULL) {
        return;
    }

    oled_care_get_stats(&s_care, out);
}

void ui_power_debug(ui_power_debug_t *out) {
    if (out == NULL) {
        return;
    }

    out->state = (uint8_t) s_pwr;
    out->reason = (uint8_t) s_reason;
    out->wake = (uint8_t) s_wake;
    out->timeout_s = (uint16_t) effective_timeout_s();
    out->brightness = s_cfg.brightness;
    out->dim_percent = s_care_dim_percent;
    out->care_enabled = s_care_enabled;
    out->on_battery = s_on_battery;
    out->panel_sleep_issued = s_sleep_sent;
    out->idle_s = s_idle_s;
}

void ui_debug_collect(ui_debug_snapshot_t *out) {
    if (out == NULL) {
        return;
    }

    ui_power_debug(&out->power);
    ui_care_debug(&out->care);

    out->care_interval_s = s_care_interval_s;
    out->configured_timeout_s = s_cfg.screen_timeout_s;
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

    // Anything the platform side asked for, applied here because this is the
    // LVGL task. It counts as user activity, so it happens before the idle
    // clock is read.
    apply_pending_requests();

    // Monotonic milliseconds. The care policy needs sub-second resolution to
    // keep the shift interval from drifting; lv_tick is the same clock the
    // activity timestamp uses.
    const uint32_t now_ms = lv_tick_get();

    // How long since a person last did something. Not LVGL's counter: see the
    // comment on s_user_ms.
    const uint32_t idle_ms = lv_tick_elaps(s_user_ms);

    s_idle_s = idle_ms / 1000U;

    const uint32_t timeout = effective_timeout_s();

    // Safety net, not the main wake path: the touch driver and the PRESSED
    // handler wake the panel as soon as they run. This covers a touch that
    // arrived between two ticks without reaching either of them.
    if (s_pwr != UI_PWR_ACTIVE && idle_ms < UI_ACTIVITY_WINDOW_MS) {
        wake_with(UI_WAKE_TOUCH);
    } else if (timeout != 0 && s_idle_s >= timeout) {
        if (s_pwr == UI_PWR_ACTIVE) {
            if (s_on_battery) {
                // On battery there is no point in a low-brightness step: the
                // panel goes to the deepest state straight away.
                s_reason = UI_REASON_BATTERY;
                enter_sleep();
            } else {
                // When externally powered, dim to the idle summary first so
                // the readings stay glanceable.
                s_reason = UI_REASON_TIMEOUT;
                enter_dimmed();
            }
        } else if (s_pwr == UI_PWR_DIMMED &&
                   s_idle_s >= timeout + UI_SLEEP_AFTER_DIM_S) {
            s_reason = UI_REASON_DIM_TIMEOUT;
            enter_sleep();
        }
    }

    /*
     * AMOLED care, once per tick and for every state. It observes the power
     * state ui.c has just settled into; it never drives it.
     *
     * Nothing here counts as user activity: it reads the idle clock and never
     * writes it. It also does nothing at all when neither the offset nor the
     * effective brightness changed, which is the common case.
     */
    oled_care_decision_t decision;

    oled_care_update(&s_care, care_state_from_pwr(s_pwr), now_ms, &decision);

    if (decision.offset_changed) {
        apply_offset(decision.offset);
    }

    // Never in SLEEP: the sleep sequence above already turned the panel off,
    // and a brightness command would have woken it back up.
    if (decision.brightness_changed && s_set_brightness != NULL) {
        s_set_brightness(decision.brightness);
    }

    // Pages are switched manually; there is no automatic rotation.
}
