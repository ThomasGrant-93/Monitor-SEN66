// AMOLED care policy for the 466x466 round panel.
//
// This module is pure logic: it includes NOTHING from ESP-IDF and NOTHING from
// LVGL, so the desktop simulator and the host test suite compile it unchanged.
// It decides exactly three things:
//
//   * which pixel-shift offset the UI should use, and when to move to the next
//     one,
//   * the effective brightness for the current power state,
//   * the exposure counters, for diagnostics.
//
// It never touches a panel, never talks to the display driver and never drives
// the power state machine. ui.c stays the only authority on ACTIVE/DIMMED/SLEEP
// and calls oled_care_update() with the state it is already in, passing the
// monotonic time it already has. Everything in oled_care_decision_t is a
// request: ui.c may apply it through a fade, and it deliberately ignores the
// brightness request in SLEEP, where the existing sleep sequence owns the
// panel.
//
// Pixel shifting is a mitigation for uneven OLED aging, NOT a guarantee against
// burn-in. The counters are exposure estimates derived from time in each state:
// there is no measurement of luminance, panel current or pixel degradation
// anywhere in this module or in the project.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Scheduling bounds. The interval is a whole number of seconds; the lower bound
// keeps a pathological configuration from moving the UI every tick (or every
// second, which the power state machine's 1 Hz timer would allow).
#define OLED_CARE_SHIFT_INTERVAL_DEFAULT_S 300U
#define OLED_CARE_SHIFT_INTERVAL_MIN_S     5U
#define OLED_CARE_SHIFT_INTERVAL_MAX_S     3600U

// Percentage of the configured brightness used while DIMMED. 100 % means "no
// dimming", which is why the lower bound is 1 and not 0.
#define OLED_CARE_DIM_PERCENT_DEFAULT 25U
#define OLED_CARE_DIM_PERCENT_MIN     1U
#define OLED_CARE_DIM_PERCENT_MAX     100U

// Brightness range. 0 is not a brightness on this panel: it is Display OFF,
// which is what SLEEP does.
#define OLED_CARE_BRIGHTNESS_MIN     1U
#define OLED_CARE_BRIGHTNESS_MAX     255U
#define OLED_CARE_BRIGHTNESS_DEFAULT 180U

// Eight positions around the origin, 2 px apart. The sequence is fixed so the
// behaviour is deterministic and testable.
#define OLED_CARE_POSITION_COUNT 8U

typedef enum {
    OLED_CARE_STATE_ACTIVE = 0,
    OLED_CARE_STATE_DIMMED,
    OLED_CARE_STATE_SLEEP,
    OLED_CARE_STATE_COUNT
} oled_care_state_t;

// Offset in pixels, relative to the centred position.
typedef struct {
    int8_t x;
    int8_t y;
} oled_care_offset_t;

typedef struct {
    // Master switch for the whole policy. When false the offset stays at the
    // origin (so an applied shift is undone) and DIMMED keeps the configured
    // brightness, leaving the idle panel undimmed until it sleeps. ACTIVE and
    // SLEEP are unaffected either way.
    bool enabled;

    // Seconds between shifts.
    uint16_t shift_interval_s;

    // DIMMED brightness as a percentage of active_brightness.
    uint8_t dim_percent;

    // The user's configured brightness, which is the maximum used while
    // ACTIVE.
    uint8_t active_brightness;
} oled_care_config_t;

// What ui.c should do as a result of one update. Both flags are false when
// nothing changed, which is the common case: the caller must be able to skip
// panel traffic entirely.
typedef struct {
    bool offset_changed;
    oled_care_offset_t offset;

    bool brightness_changed;
    uint8_t brightness;
} oled_care_decision_t;

// Exposure estimates in seconds. These are accumulated from time in each power
// state, not measured from the panel.
typedef struct {
    uint32_t active_s;
    uint32_t dimmed_s;
    uint32_t sleep_s;

    uint32_t shifts;              // pixel shifts performed
    uint32_t sleep_transitions;   // entries into SLEEP
    uint32_t wake_transitions;    // leaves from SLEEP

    oled_care_offset_t offset;    // current offset
    uint8_t brightness;           // current effective brightness (policy value)
} oled_care_stats_t;

typedef struct {
    oled_care_config_t cfg;

    oled_care_state_t state;
    oled_care_offset_t offset;

    // Index into the position table, so consecutive positions differ.
    unsigned position;

    // Milliseconds accumulated since the last shift, and the last update time.
    uint32_t since_shift_ms;
    uint32_t last_ms;

    // Sub-second remainder carried between updates, so a long run does not
    // drift by up to a second per tick.
    uint32_t partial_ms;

    // Whole seconds accumulated per state.
    uint32_t active_s;
    uint32_t dimmed_s;
    uint32_t sleep_s;

    uint32_t shifts;
    uint32_t sleep_transitions;
    uint32_t wake_transitions;

    uint8_t effective_brightness;
    bool configured;
} oled_care_t;

// The Balanced profile: enabled, 5 minute shifts, 25 % dimming.
oled_care_config_t oled_care_default_config(void);

// Clamp a configuration into the supported range. Zero means "unset" for the
// interval and the percentage and is replaced by the default; the brightness is
// clamped into 1..255.
void oled_care_config_sanitize(oled_care_config_t *cfg);

// DIMMED brightness for a configuration: the configured brightness scaled by the
// dim percentage, rounded, never below 1 and never above the configured value.
uint8_t oled_care_dim_brightness(const oled_care_config_t *cfg);

// Effective brightness for a state: the configured brightness while ACTIVE, the
// dimmed value while DIMMED (or the configured brightness when the policy is
// disabled) and 0 while SLEEP. Never exceeds the configured brightness.
uint8_t oled_care_effective_brightness(const oled_care_config_t *cfg,
                                       oled_care_state_t state);

// Prepare a state object. `cfg` may be NULL for the Balanced defaults. The
// offset starts at the origin and the schedule starts counting from `now_ms`.
void oled_care_init(oled_care_t *oc, const oled_care_config_t *cfg,
                    uint32_t now_ms);

// Replace the configuration at runtime. The shift schedule restarts so that a
// shorter interval cannot fire immediately. `oc` may not be NULL.
void oled_care_set_config(oled_care_t *oc, const oled_care_config_t *cfg);

// Advance the policy. `state` is the power state ui.c is in and `now_ms` is a
// monotonic millisecond clock; `decision` may be NULL. Nothing here counts as
// user activity and nothing here resets an idle timeout: the module has no
// notion of activity at all.
void oled_care_update(oled_care_t *oc, oled_care_state_t state, uint32_t now_ms,
                      oled_care_decision_t *decision);

// Read the counters. `out` may not be NULL.
void oled_care_get_stats(const oled_care_t *oc, oled_care_stats_t *out);

// Tell the module that the caller applied `level` to the panel on its own,
// without going through a decision (the panel wake sequence does this, and so
// does turning it off). The next update will not repeat it. Never touches the
// offset schedule and never counts as user activity.
void oled_care_note_applied_brightness(oled_care_t *oc, uint8_t level);

// Position table access, for tests and diagnostics. Returns NULL when `index`
// is out of range.
const oled_care_offset_t *oled_care_position(unsigned index);
