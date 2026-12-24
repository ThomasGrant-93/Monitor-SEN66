// LVGL interface for the 466x466 round AMOLED.
//
// This module includes NOTHING from ESP-IDF: only LVGL and the pure logic of
// air.h / history.h. That way the desktop simulator compiles the same UI.
// Brightness control comes in as a callback because on the board it is a
// panel command and on the PC it does not exist.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "air.h"
#include "diag_report.h"
#include "history.h"
#include "oled_care.h"

#define UI_PAGE_COUNT 6

// Panel power state: ACTIVE shows it in full, DIMMED shows the idle summary at
// the night brightness and SLEEP stops drawing and puts the controller to
// sleep.
typedef enum {
    UI_PWR_ACTIVE = 0,
    UI_PWR_DIMMED,
    UI_PWR_SLEEP
} ui_pwr_t;

typedef struct {
    uint16_t page_dwell_s; // UNUSED: automatic rotation was removed,
    // pages are swiped. The field stays in
    // settings_t because removing it would break
    // NVS blob compatibility.
    uint8_t pages_mask; // bit i = page i visible
    uint16_t chart_span_min; // history chart window in minutes
    uint8_t brightness; // 1..255, the maximum for normal operation
    uint16_t screen_timeout_s; // 0 = never dim

    // AMOLED care ("Balanced" profile). The DIMMED level is a percentage of
    // `brightness`, not an absolute value, so the whole scale follows the
    // user's brightness setting.
    uint8_t dim_brightness_percent; // 1..100
    bool care_enabled; // master switch for pixel shifting and dim policy
    uint16_t care_shift_interval_s; // seconds between pixel shifts

    // How old a measurement may be before the UI shows it as stale instead of
    // as a current reading. It is the same window the status line already uses
    // for "sensor not responding" (SAMPLE_STALE_S in app_main.c), passed in so
    // the screen and the status message cannot disagree. 0 disables the
    // freshness marker.
    uint16_t stale_after_s;
} ui_config_t;

// `hist` must stay alive for as long as the UI exists (it is read on redraw).
//
// `set_brightness(level)` and `set_sleep(bool)` are the only point through
// which the UI touches the panel: on the board they are CO5300 commands, on
// the PC they do not exist. Either of them may be NULL. The UI owns the state
// (active, dimmed, asleep); the panel only obeys.
void ui_init(air_history_t *hist, const ui_config_t *cfg,
             void (*set_brightness)(uint8_t), void (*set_sleep)(bool));

// Refresh the values. Call with the LVGL mutex held.
void ui_update(const air_sample_t *s);

// Status line: "HH:MM" time, network indicators and an optional message
// (e.g. "warming up", "no sensor" or the portal SSID).
// `bat_pct` is -1 when no battery is connected: then nothing is drawn, since
// a plugged-in device does not need an indicator.
void ui_set_status(const char *time_str, bool wifi, bool mqtt, const char *msg,
                   int bat_pct, bool charging);

// Subsystem health for the System page, from the same model the web panel and
// the support bundle use (diag_report.h, pure). Called from the LVGL task with
// whatever the platform collector produced; NULL marks every subsystem unknown
// rather than healthy.
//
// Each subsystem keeps its own state: a missing SEN66 never makes the
// microphone look unavailable, and a lost network never removes the local
// readings. The snapshot is read immediately and not stored, so the caller
// keeps ownership of `snap`.
void ui_set_system(const diag_snapshot_t *snap);

// IP address to show in the idle view. Without it, the only way to find out
// where the web panel is, is to look at the router. Empty string = none.
void ui_set_ip(const char *ip);

// Call once per second: idle dimming and sleeping.
// Single state machine:
//   ACTIVE -> (screen_timeout_s) -> DIMMED -> (+30 s) -> SLEEP   on USB
//   ACTIVE -> (min(screen_timeout_s, 30)) -> SLEEP               on battery
// With `screen_timeout_s == 0` and external power the panel is never touched.
void ui_tick_1s(void);

// Tell the power manager that a person did something. This is the ONLY clock
// the idle timeouts use, so it must not be called for anything the refresh
// path does: sensor samples, chart and status refreshes, MQTT, the RTC, or
// redraws. The touch driver calls it on every pressed sample; ui.c itself
// calls it on navigation, on a brightness request and when USB is plugged in.
void ui_note_user_activity(void);

// Force normal brightness and reset the timers. Wakes up from DIMMED and from
// SLEEP. On battery the screen does not dim: it goes off (on AMOLED, off is
// off), and much earlier than configured. When plugged in, what the user
// configured wins.
void ui_set_on_battery(bool on_battery);

// User-visible brightness: stores the level and shows the screen. This is the
// route the web panel has to use, because the power state machine owns the
// panel. Writing the brightness behind its back wakes the panel while the UI
// still believes it is asleep, and nothing ever sends the sleep command again.
//
// LVGL TASK ONLY (ui_tick_1s and anything else running under the port lock).
// From the HTTP server or any other task, use ui_request_brightness().
void ui_set_brightness(uint8_t level);

// Ask for a brightness change from any task. The value is applied by the next
// UI tick, in the LVGL task, so the caller must not be holding the port lock
// and LVGL is never touched from another task. Last value wins, which is what
// a slider being dragged wants. Zero means "Display OFF" and is ignored.
void ui_request_brightness(uint8_t level);

// Why the last transition happened, and what woke the screen up.
typedef enum {
    UI_REASON_NONE = 0,      // no transition yet
    UI_REASON_TIMEOUT,       // screen_timeout_s elapsed: ACTIVE -> DIMMED
    UI_REASON_DIM_TIMEOUT,   // UI_SLEEP_AFTER_DIM_S more: DIMMED -> SLEEP
    UI_REASON_BATTERY        // on battery: ACTIVE -> SLEEP, no dimming step
} ui_power_reason_t;

typedef enum {
    UI_WAKE_NONE = 0,
    UI_WAKE_TOUCH,      // a pressed touch sample
    UI_WAKE_USB,        // external power connected
    UI_WAKE_BRIGHTNESS, // the web panel changed the brightness
    UI_WAKE_EXPLICIT    // ui_wake() or a page change
} ui_wake_source_t;

// Diagnostics for the platform side: ui.c cannot log, because it includes
// nothing from ESP-IDF. Nothing here ever floods a log on its own.
typedef struct {
    uint8_t state;            // 0 ACTIVE, 1 DIMMED, 2 SLEEP
    uint8_t reason;           // ui_power_reason_t of the last transition
    uint8_t wake;             // ui_wake_source_t of the last wake
    uint16_t timeout_s;       // effective timeout for the current source
    uint8_t brightness;       // configured brightness
    uint8_t dim_percent;      // configured DIMMED percentage of brightness
    bool care_enabled;
    bool on_battery;
    bool panel_sleep_issued;  // the panel sleep command was sent
    uint32_t idle_s;          // seconds since the last user activity
} ui_power_debug_t;

void ui_power_debug(ui_power_debug_t *out);

// AMOLED care diagnostics: pixel offsets, shift count and the time spent in
// each power state, as exposure estimates. `out` may not be NULL.
void ui_care_debug(oled_care_stats_t *out);

// The UI-owned half of the diagnostics, as one small struct.
//
// The panel power state, the AMOLED care policy and the statics behind them
// belong to the LVGL task, so no other task may read them directly. The LVGL
// task collects them here (cheap: it reads its own variables) and the platform
// publishes the copy; the web panel and the support bundle then read the
// published copy instead of reaching into the UI from another task.
//
// The tag is named so diag.h can forward-declare it and keep the LVGL-facing
// header out of the web server and the host tests.
typedef struct ui_debug_snapshot {
    ui_power_debug_t power;
    oled_care_stats_t care;

    // Configured values, which ui_power_debug_t does not carry: it reports the
    // EFFECTIVE timeout (the battery profile can shorten it), while the
    // diagnostics report the setting itself.
    //
    // The timeout is the value the panel is RUNNING with -- the copy ui_init()
    // was given -- because the screen timeout is not one of the settings the
    // requests apply live (brightness and the care policy are). Read it here,
    // from the UI's own copy, instead of taking the settings mutex from the
    // diagnostics path: within the save-then-reboot window the diagnostics and
    // /api/state's settings object can therefore disagree about a timeout that
    // has been saved but is not in effect yet. The alternative was a collector
    // that can wait about a second on an NVS commit.
    uint16_t care_interval_s;      // pixel-shift interval
    uint16_t configured_timeout_s; // screen timeout (0 = never)
} ui_debug_snapshot_t;

// Fill `out` from the state the LVGL task owns. No locking: it reads the
// statics directly, which is only safe on the LVGL task. `out` may be NULL.
void ui_debug_collect(ui_debug_snapshot_t *out);

// Live AMOLED care configuration. The web panel asks for this after saving so
// the running policy picks the values up without a reboot. Values are clamped
// by the policy module.
//
// LVGL TASK ONLY; other tasks use ui_request_care_config().
void ui_set_care_config(bool enabled, uint16_t shift_interval_s,
                        uint8_t dim_percent);

// Same as ui_set_care_config() for any task: applied by the next UI tick.
void ui_request_care_config(bool enabled, uint16_t shift_interval_s,
                            uint8_t dim_percent);

// Diagnostics: accumulated idle seconds, whether it is dimmed, whether the
// idle view is showing and whether the panel is asleep. Any pointer may be
// NULL.
void ui_idle_debug(uint32_t *idle_s, bool *dimmed, bool *idle_shown,
                   bool *asleep);

// Jump to a page. Used by the simulator to capture all of them without having
// to swipe: since automatic rotation was removed they no longer advance on
// their own.
void ui_goto_page(int page);

// Explicit wake: counts as user activity and goes back to full brightness.
void ui_wake(void);
