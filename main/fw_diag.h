// Firmware lifecycle diagnostics, persisted in NVS.
//
// A single small record, written ONLY when something meaningful happens: once
// per boot, once when an update finishes and once when a boot is confirmed.
// Progress ticks are never persisted: an OTA writes flash for the image, and
// burning a few more NVS sectors per progress report would wear the partition
// and stall the other core for nothing.
//
// It lives in its own NVS key ("diag"), never inside the settings blob, so a
// settings migration or a rollback cannot damage it and it cannot damage the
// settings. A record with an unknown magic or schema is ignored and rebuilt:
// that is the whole compatibility story, and it is deliberately one-way.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

// Version strings kept in the record.
#define FW_DIAG_TEXT 32

// "1DRA" in little endian, plus a schema so a future change can be detected.
#define FW_DIAG_MAGIC  0x41524431U
#define FW_DIAG_SCHEMA 1U

typedef enum {
    FW_DIAG_BOOT_UNKNOWN = 0, // never recorded
    FW_DIAG_BOOT_PENDING,     // booted a new image, not confirmed yet
    FW_DIAG_BOOT_CONFIRMED,   // all mandatory checks passed
    FW_DIAG_BOOT_FAILED,      // a mandatory check failed
    FW_DIAG_BOOT_EXPIRED,     // startup did not finish inside the window
    FW_DIAG_BOOT_ROLLED_BACK  // this boot is the previous image, after a rollback
} fw_diag_boot_t;

typedef struct {
    uint32_t magic;
    uint16_t schema;
    uint16_t rollback_count;
    uint16_t update_count;
    uint16_t boot_count;

    uint8_t last_update_ok;        // 1 = the last update installed an image
    uint8_t last_update_err;       // ota_err_t of the last update
    uint8_t last_reset_reason;     // esp_reset_reason_t of this boot
    uint8_t boot_confirm;          // fw_diag_boot_t for this boot
    uint8_t previous_boot_confirm; // fw_diag_boot_t of the previous boot
    uint8_t reserved;              // keep the text cells aligned

    char running_version[FW_DIAG_TEXT];
    char running_slot[16];
    char last_invalid_slot[16]; // slot the bootloader abandoned, if any
    char last_update_version[FW_DIAG_TEXT];
    char last_update_from[FW_DIAG_TEXT];
} fw_diag_t;

// Fill `out` with defaults (unknown everything) for the given running firmware.
void fw_diag_defaults(fw_diag_t *out, const char *version, const char *slot);

// Read the record. Always succeeds: a missing, unreadable or unknown-schema
// record yields defaults, because diagnostics must never block a boot.
esp_err_t fw_diag_load(fw_diag_t *out);

// Write the record. Only the lifecycle code calls this.
esp_err_t fw_diag_save(const fw_diag_t *in);

// Human text for the boot result, for logs and the web API.
const char *fw_diag_boot_key(fw_diag_boot_t value);
