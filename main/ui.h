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
#include "history.h"

#define UI_PAGE_COUNT 6

typedef struct {
    uint16_t page_dwell_s; // UNUSED: automatic rotation was removed,
    // pages are swiped. The field stays in
    // settings_t because removing it would break
    // NVS blob compatibility.
    uint8_t pages_mask; // bit i = pagina i visible
    uint16_t chart_span_min; // ventana de las graficas
    uint8_t brightness; // 1..255
    uint8_t night_brightness;
    uint16_t screen_timeout_s; // 0 = never dim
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

// IP address to show in the idle view. Without it, the only way to find out
// where the web panel is, is to look at the router. Empty string = none.
void ui_set_ip(const char *ip);

// Call once per second: idle dimming and sleeping.
// Single state machine:
//   ACTIVE -> (screen_timeout_s) -> DIMMED -> (+30 s) -> SLEEP   on USB
//   ACTIVE -> (min(screen_timeout_s, 30)) -> SLEEP               on battery
// With `screen_timeout_s == 0` and external power the panel is never touched.
void ui_tick_1s(void);

// Force normal brightness and reset the timers (called by the touch driver
// itself, but also useful when waking up by another route).
// On battery the screen turns off completely (on AMOLED, off is off) and much
// earlier than configured. When plugged in, whatever the user says wins.
// Wakes up from DIMMED and from SLEEP.
void ui_set_on_battery(bool on_battery);

// Diagnostics: accumulated idle seconds, whether it is dimmed, whether the
// idle view is showing and whether the panel is asleep. Any pointer may be
// NULL.
void ui_idle_debug(uint32_t *idle_s, bool *dimmed, bool *idle_shown,
                   bool *asleep);

// Jump to a page. Used by the simulator to capture all of them without having
// to swipe: since automatic rotation was removed they no longer advance on
// their own.
void ui_goto_page(int page);

void ui_wake(void);
