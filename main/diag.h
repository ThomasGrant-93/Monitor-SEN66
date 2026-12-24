// Device diagnostics: the platform half.
//
// The pure half is diag_report.c (the model and the JSON formatters) and
// diag_events.c (the bounded event ring), both compiled unchanged by the host
// tests. This file is the part that has to know the board: it collects a
// snapshot from the live subsystems and it owns the one guarded copy of the
// event log.
//
// Three rules shape it:
//
//   * Collection only reads state that is already published, through the same
//     accessors the /api/state handler uses. It starts no I2C transaction,
//     touches no LVGL object and writes no NVS, so it is safe to call from the
//     HTTP server task while the rest of the device runs. The one thing it
//     learns for itself is the memory numbers (heap_caps_*), which are cheap
//     reads of counters the allocator already keeps.
//   * Recording an event is cheap and safe from any task, including the LVGL
//     timer: a short critical section and a fixed-size copy. It never logs,
//     never allocates and never blocks.
//   * There is no field for a password anywhere in the model, so no credential
//     can reach a response or the support bundle by accident.
//
// The subsystem health values are independent by construction: each one is
// computed from its own accessor, and nothing here derives one from another.
// The SEN66 being absent says nothing about Wi-Fi; a dead speaker amplifier
// says nothing about the microphone.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "diag_events.h"
#include "diag_report.h"

// Clear the event ring and record this boot. Call once, early in app_main,
// after fw_boot_begin() so the pending/rollback state is already known.
void diag_init(void);

// Record one significant event. Safe from any task.
//
// `severity` is the policy for this call site; pass the code's default
// (diag_code_default_severity) when the caller has no better opinion. `err` is
// an esp_err_t / ota_err_t / subsystem code, meaningful only when have_err.
void diag_record(diag_code_t code, diag_sev_t severity, bool have_err,
                 int32_t err);

// Events currently stored (0..diag_events_capacity()).
uint32_t diag_event_count(void);

// Fill `out` with a snapshot of the device.
//
// It mutates nothing and holds no lock across anything slow, but it is NOT the
// blocking collector any more: it copies the last cached system snapshot (see
// diag_system_refresh()), overlays the UI-owned half the LVGL task published
// (diag_publish_ui_debug()) and reads the event count. Every step is a bounded
// copy under a short critical section, so it is safe from ANY task, including
// the LVGL timer and the HTTP server during an OTA upload.
//
// A cache that has not been filled yet reads as "not reported": the subsystem
// availabilities stay UNKNOWN and the have_* flags stay false, never as a
// fabricated zero.
void diag_collect(diag_snapshot_t *out);

// Rebuild the cached system snapshot. THIS is the blocking half: it calls the
// subsystem accessors, reads the PMU over I2C and walks the firmware
// partitions. It never takes the settings mutex -- the UI-owned care values
// come from the published UI half instead -- so the worst case is a short
// subsystem flag read, and it is bounded.
//
// NOT for the LVGL task. Call it from the sensor task on its existing cadence;
// see the diagnostics section of CLAUDE.md for why that cannot delay
// acquisition.
void diag_system_refresh(void);

// Publish the UI-owned half of the diagnostics, collected by the LVGL task with
// ui_debug_collect(). Bounded copy under a short critical section; safe from
// any task. NULL clears it back to "not reported".
struct ui_debug_snapshot;
void diag_publish_ui_debug(const struct ui_debug_snapshot *ui);

// Render the event log as a JSON array into `buf`. Bounded and terminated,
// exactly like the pure formatter it wraps.
size_t diag_format_events(char *buf, size_t len);

// Render one event by index (0 = oldest) as a JSON object. Returns 0 for an
// out-of-range index or a buffer too small. The entry is copied out under the
// lock first, so no critical section ever covers formatting; a caller can loop
// over diag_event_count() and stream entries without holding a whole array.
size_t diag_format_event(uint32_t index, char *buf, size_t len);
