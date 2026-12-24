// OTA engine: validate a candidate image, stream it into the inactive slot and
// finalize it. It owns every flash operation of the update path, and the only
// partition it ever writes is the one the bootloader is NOT running from.
//
// Transport agnostic on purpose: the engine pulls bytes through a callback, so
// the same code will serve an HTTP upload today and an HTTPS or USB source
// later without touching the flashing logic.
//
// The lifecycle policy lives in ota_state.c, which is pure and host-tested; so
// does the image validation policy in fw_meta.c. What is left here is the part
// that genuinely needs the hardware: esp_partition and esp_ota_*.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_partition.h"

#include "fw_meta.h"
#include "ota_state.h"

// Called once from app_main, after fw_boot_begin() and before the web server.
// Reads the running image (so a candidate is compared against what is actually
// on the device) and prepares the session lock.
esp_err_t fw_ota_init(void);

// Fill `buf` with up to `len` bytes, setting *received to what was produced.
// *received == 0 means the source is exhausted. Any other esp_err_t means the
// transfer failed (a client that went away, a socket timeout).
typedef esp_err_t (*fw_ota_read_fn)(void *ctx, void *buf, size_t len,
                                    size_t *received);

// Optional: called every ~64 KB with the bytes written so far. Runs on the task
// that calls fw_ota_receive(); it must not block for long.
typedef void (*fw_ota_progress_fn)(void *ctx, uint32_t written, uint32_t total);

typedef struct {
    // Declared length of the image, as the transport knows it. Zero or larger
    // than the slot is refused before anything is erased.
    uint32_t total_bytes;
    fw_ota_read_fn read;
    fw_ota_progress_fn progress;
    void *ctx;
} fw_ota_source_t;

// Run one complete session. Blocks the calling task while the image is written
// and never reboots: on success the image is installed and the boot partition
// has been switched, and the caller must then call fw_ota_reboot().
//
// Returns ESP_OK only when the image was written, verified and finalized.
// ESP_ERR_INVALID_STATE when another session is in flight (rejected, never
// queued). Every other value maps to the error reported by fw_ota_status().
esp_err_t fw_ota_receive(const fw_ota_source_t *source);

// Ask a running session to stop at the next chunk. Safe from any task: it only
// sets a flag the streaming loop polls, so the session aborts through its own
// error path and the slot is left for the next attempt.
void fw_ota_request_cancel(void);

// READY -> REBOOTING and a deferred reset. Refuses (ESP_ERR_INVALID_STATE) in
// any other state, which is what makes "no reboot before finalization" a
// property of the engine rather than a promise by the caller.
esp_err_t fw_ota_reboot(void);

// Snapshot of the lifecycle state for /api/firmware/update/status.
void fw_ota_status(ota_ctx_t *out);

bool fw_ota_busy(void);

// The partition a new image would be written to, or NULL.
const esp_partition_t *fw_ota_target(void);

// Largest image the current target accepts, and the running image's own size.
uint32_t fw_ota_max_image(void);
uint32_t fw_ota_running_bytes(void);
const char *fw_ota_running_slot(void);
