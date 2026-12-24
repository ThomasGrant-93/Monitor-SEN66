// Boot validation and rollback confirmation.
//
// After an OTA, the bootloader starts the new image in ESP_OTA_IMG_PENDING_VERIFY.
// While it is in that state the image is not trusted: a reset makes the
// bootloader go back to the previous one. This module turns that mechanism into
// a policy:
//
//   * fw_boot_begin() runs first in app_main, before anything heavy. It
//     initializes NVS (idempotent), reads the diagnostics, works out whether
//     this boot is an unconfirmed image and whether a rollback happened, and
//     writes one compact record.
//   * Every startup step reports its outcome through fw_boot_note(). The rules
//     for what is decisive are in boot_policy.h, which is pure and tested.
//   * fw_boot_conclude() marks the image valid, abandons it, or leaves it
//     pending according to the verdict. It writes to NVS and to otadata, so it
//     must NOT be called from the LVGL task: app_main creates a small task for
//     it instead (see app_main.c).
//
// A plain boot does none of this: without a pending image there is no
// confirmation, no deadline and no forced reset.
//
// What "confirmed" means here is narrow and worth stating: the mandatory
// components of THIS firmware started. It is not a promise that the new image
// behaves better than the old one, and optional hardware (SEN66, RTC, audio,
// microphone) and services (Wi-Fi, MQTT) can be missing without consequence.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "boot_policy.h"
#include "fw_diag.h"

// Facts about this boot, for the log and /api/firmware.
typedef struct {
    bool rollback_capable;  // built with CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    bool pending_verify;    // this image has not been confirmed yet
    bool rollback_possible; // there is another image to fall back to
    bool rolled_back;       // this boot follows a rollback
    bool confirmed;         // it has been marked valid (or did not need to be)

    char running_slot[16];
    char previous_slot[16]; // slot the bootloader abandoned, if any

    uint8_t reset_reason;   // esp_reset_reason_t
    uint8_t boot_confirm;   // fw_diag_boot_t of this boot

    boot_verdict_t verdict; // last evaluated verdict
    const char *first_bad;  // component that is not passing, or "unknown"
} fw_boot_info_t;

// First thing in app_main: initialize NVS (idempotent, no erase on error) so
// the diagnostics can be read. Must be called before settings_load().
void fw_boot_begin(void);

// Record the outcome of a startup step. Cheap, no NVS, no flash: safe from the
// LVGL task, which is where the UI tick reports itself.
void fw_boot_note(boot_component_t component, bool ok);

// The current verdict against the confirmation deadline. Only meaningful while
// an image is pending.
boot_verdict_t fw_boot_verdict(void);

// Confirm, abandon or leave pending. Called from the confirmation task once the
// verdict is no longer BOOT_VERDICT_WAIT. Never from the LVGL task.
void fw_boot_conclude(void);

// Copies for the web API and the boot log.
void fw_boot_info(fw_boot_info_t *out);
void fw_boot_diag(fw_diag_t *out);

// Human text for the reset reason of this boot ("software reset"), for the log
// and for /api/firmware.
const char *fw_boot_reset_key(void);
