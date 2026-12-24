// OTA lifecycle state machine.
//
// Pure: no ESP-IDF, no LVGL, no allocation, no floating point. The engine in
// fw_ota.c drives it; the host tests drive it directly, which is how "invalid
// image", "incomplete upload", "client disconnect", "concurrent update" and
// "no reboot before finalization" are checked without a board.
//
// The rules that matter:
//
//   * One session at a time. begin() is only legal from IDLE or ERROR.
//   * Deterministic transitions: the graph below is the whole truth, and an
//     illegal transition is refused rather than patched over.
//   * READY_TO_REBOOT is only reachable through FINALIZING, which is where
//     esp_ota_end() and esp_ota_set_boot_partition() succeeded. There is no
//     path to REBOOTING that skips verification.
//   * A failure is terminal for the session: it stops in ERROR and the
//     previously running firmware is untouched.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    OTA_STATE_IDLE = 0,
    OTA_STATE_RECEIVING,  // the head of the image is being read
    OTA_STATE_VALIDATING, // header and metadata are being checked
    OTA_STATE_WRITING,    // streaming into the inactive slot
    OTA_STATE_FINALIZING, // esp_ota_end + set_boot_partition
    OTA_STATE_READY,      // verified, waiting for the response to go out
    OTA_STATE_REBOOTING,  // rebooting into the new image
    OTA_STATE_ERROR,      // this session failed; the old image still boots

    OTA_STATE_COUNT
} ota_state_t;

typedef enum {
    OTA_ERR_NONE = 0,
    OTA_ERR_BUSY,         // another session is running
    OTA_ERR_SIZE,         // declared length is zero or larger than the slot
    OTA_ERR_IMAGE,        // not an image, or malformed
    OTA_ERR_TARGET,       // built for another chip or flash mode
    OTA_ERR_VERSION,      // no usable version in the descriptor
    OTA_ERR_PROJECT,      // another project's firmware
    OTA_ERR_INTEGRITY,    // checksum or declared digest mismatch
    OTA_ERR_FLASH,        // the flash write failed
    OTA_ERR_DISCONNECTED, // the client went away mid-transfer
    OTA_ERR_CANCELED,     // cancelled on purpose
    OTA_ERR_NO_SLOT,      // no inactive partition to write to
    OTA_ERR_FINALIZE,     // the image could not be finalized
    OTA_ERR_WRITE_TIMEOUT,// the socket stopped delivering data

    OTA_ERR_COUNT
} ota_err_t;

// Stable machine-readable token ("wrong_target") for logs and JSON.
const char *ota_err_key(ota_err_t err);

// One human sentence, safe to show in the web panel.
const char *ota_err_text(ota_err_t err);

const char *ota_state_key(ota_state_t state);
const char *ota_state_text(ota_state_t state);

typedef struct {
    ota_state_t state;
    ota_err_t last_error;

    char slot[16];      // partition the session writes to
    char version[32];   // version declared by the candidate
    char project[32];
    char detail[24];    // machine-readable reason for the last failure

    uint32_t total_bytes;
    uint32_t written_bytes;

    uint32_t started_ms;
    uint32_t ended_ms;

    bool metadata_ok;   // the header and descriptor were accepted
    bool integrity_ok;  // the digest was verified
} ota_session_t;

typedef struct {
    ota_state_t state;
    ota_err_t last_error;

    ota_session_t session; // the session in progress
    ota_session_t last;    // the last finished session (kept for reporting)

    uint32_t started;      // sessions begun
    uint32_t succeeded;
    uint32_t failed;
} ota_ctx_t;

void ota_state_init(ota_ctx_t *ctx);

// True when a new session may start: nothing in flight.
bool ota_state_can_begin(const ota_ctx_t *ctx);

// True while a session occupies the engine (anything but IDLE/ERROR).
bool ota_state_busy(const ota_ctx_t *ctx);

// The one place the transition graph lives. Returns false and leaves the state
// alone when the move is not allowed.
bool ota_state_transition(ota_ctx_t *ctx, ota_state_t next);

// IDLE|ERROR -> RECEIVING. Fails (and returns false) when busy.
bool ota_state_begin(ota_ctx_t *ctx, uint32_t total_bytes, const char *slot,
                     uint32_t now_ms);

// RECEIVING -> VALIDATING, called once the head has been read.
bool ota_state_head_ready(ota_ctx_t *ctx);

// VALIDATING -> WRITING, recording what the metadata said.
bool ota_state_metadata_ok(ota_ctx_t *ctx, const char *version,
                           const char *project);

// Attach a machine-readable detail ("wrong_target") to the session, used by
// the diagnostics and the status endpoint.
void ota_state_detail(ota_ctx_t *ctx, const char *key);

// Any state -> ERROR. `last` keeps the failed session for the status endpoint.
void ota_state_fail(ota_ctx_t *ctx, ota_err_t err, uint32_t now_ms);

// FINALIZING -> READY. Only the engine calls this, after esp_ota_end() and
// esp_ota_set_boot_partition() both succeeded.
bool ota_state_finalized(ota_ctx_t *ctx, uint32_t now_ms);

// READY -> REBOOTING. Returns false in any other state, which is what makes
// "no reboot before finalization" a property of the module and not a promise.
bool ota_state_reboot(ota_ctx_t *ctx);

// Back to IDLE from ERROR or READY (a new update may follow).
void ota_state_reset(ota_ctx_t *ctx);

// Progress accounting. Only valid in RECEIVING/VALIDATING/WRITING.
void ota_state_progress(ota_ctx_t *ctx, uint32_t written_bytes);

// 0..100, or 0 when the total is unknown.
uint32_t ota_state_percent(const ota_ctx_t *ctx);

// Copy the session worth reporting: the current one while busy, otherwise the
// last finished one.
void ota_state_report(const ota_ctx_t *ctx, ota_session_t *out);
