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
// It mutates nothing and holds no lock of its own, but "cheap and
// non-blocking" was wrong and is not repeated here. Two of the accessors it
// reads are not bounded:
//
//   * sen66_present() takes the SEN66 mutex with an infinite timeout, and the
//     sensor task can hold it for about a second while it recovers a sensor
//     that stopped answering;
//   * settings_snapshot() takes the settings mutex with an infinite timeout,
//     and the web task can hold it for about a second while it commits the
//     blob to NVS.
//
// It also reads the PMU (I2C on the display bus, up to four transactions with
// a 100 ms wait each), although a two-second cache makes the I2C path the less
// common one. The measurement behind this paragraph, and why the call cannot
// simply move to another task, are in the diagnostics section of CLAUDE.md.
//
// Call it from the LVGL task, where the UI-owned state it reads (the power and
// care debug structs) is written, and at a low rate: once per few seconds, not
// once per frame.
void diag_collect(diag_snapshot_t *out);

// Render the event log as a JSON array into `buf`. Bounded and terminated,
// exactly like the pure formatter it wraps.
size_t diag_format_events(char *buf, size_t len);

// Render one event by index (0 = oldest) as a JSON object. Returns 0 for an
// out-of-range index or a buffer too small. The entry is copied out under the
// lock first, so no critical section ever covers formatting; a caller can loop
// over diag_event_count() and stream entries without holding a whole array.
size_t diag_format_event(uint32_t index, char *buf, size_t len);
