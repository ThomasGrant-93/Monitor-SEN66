// Diagnostics model and formatters.
//
// Pure: no ESP-IDF, no LVGL, no allocation. The platform collector (diag.c)
// fills a diag_snapshot_t from the live device; everything below turns that
// snapshot into bounded JSON. The host tests build snapshots by hand, which is
// how "SEN66 missing", "no Wi-Fi", "pending image" and "unknown values" are
// checked without a board.
//
// Two rules run through the whole module:
//
//   * Nothing is invented. Every field has a "have_*" flag; a value that the
//     device cannot report is written as JSON null, never as zero or as a
//     plausible-looking default.
//   * Nothing is unbounded. Every formatter writes at most what the caller's
//     buffer holds, always terminates the string, and closes the JSON object
//     or array even when it had to stop early.
//
// This module never knows about passwords: there is no field for one, so a
// credential cannot arrive here by accident.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DIAG_TEXT      40
// Holds the longest stable token this project uses: an ota_err_key() such as
// "client_disconnected" or "flash_write_failed".
#define DIAG_SLOT_TEXT 24
#define DIAG_VER_TEXT  32
#define DIAG_TIME_TEXT 24
#define DIAG_CHIP_TEXT 20

// ------------------------------------------------------------ subsystems

// Independent health per subsystem. A failure in one never implies a failure
// in another: the SEN66 being absent says nothing about Wi-Fi, and a missing
// speaker amplifier says nothing about the microphone.
typedef enum {
    DIAG_SUB_SEN66 = 0,
    DIAG_SUB_WIFI,
    DIAG_SUB_MQTT,
    DIAG_SUB_RTC,
    DIAG_SUB_PMU,
    DIAG_SUB_AUDIO,
    DIAG_SUB_MIC,
    DIAG_SUB_DISPLAY,
    DIAG_SUB_TOUCH,
    DIAG_SUB_OTA,

    DIAG_SUB_COUNT
} diag_subsys_id_t;

// Availability. UNKNOWN is "the firmware does not report this", which is not
// the same as UNAVAILABLE.
typedef enum {
    DIAG_AVAIL_UNKNOWN = 0,
    DIAG_AVAIL_OK,          // initialized and working
    DIAG_AVAIL_DEGRADED,    // partially working, or stale
    DIAG_AVAIL_UNAVAILABLE, // present in the design, not working here
    DIAG_AVAIL_DISABLED,    // deliberately off (no credentials, switched off)

    DIAG_AVAIL_COUNT
} diag_avail_t;

const char *diag_subsys_key(diag_subsys_id_t id);
const char *diag_subsys_label(diag_subsys_id_t id);
const char *diag_avail_key(diag_avail_t avail);

typedef struct {
    diag_avail_t avail;

    bool have_err;
    int32_t err; // esp_err_t of the last failure, when one is known

    bool have_fails;
    uint32_t fails; // consecutive failures, when the subsystem counts them

    // Uptime of the last successful operation. Only set by subsystems that
    // actually track one; "never measured" stays false rather than becoming a
    // zero that reads like a real timestamp.
    bool have_last_ok;
    uint32_t last_ok_ms;

    // Short human note ("ES7210 configuration failed", "3 errors"). Never a
    // credential, never external input verbatim.
    char detail[DIAG_TEXT];
} diag_subsys_t;

// -------------------------------------------------------------- snapshot

typedef struct {
    // device
    char product[DIAG_TEXT];
    char device[DIAG_TEXT];
    char project[DIAG_TEXT];
    char version[DIAG_VER_TEXT];
    char revision[DIAG_TEXT];
    char build[DIAG_TEXT];
    char idf[DIAG_VER_TEXT];
    char build_date[DIAG_SLOT_TEXT];
    char build_time[DIAG_SLOT_TEXT];
    char chip_model[DIAG_CHIP_TEXT];
    char elf_sha256[DIAG_SLOT_TEXT];

    bool have_chip_revision;
    uint16_t chip_revision;
    bool have_chip_cores;
    uint8_t chip_cores;

    bool have_flash;
    uint32_t flash_bytes;

    bool psram_initialized;
    bool have_psram_size;
    uint32_t psram_bytes;

    uint32_t config_schema;
    char running_slot[DIAG_SLOT_TEXT];

    bool have_secure_version;
    uint32_t secure_version;

    // runtime
    uint32_t uptime_ms;
    uint8_t power_state; // ui_pwr_t: 0 ACTIVE, 1 DIMMED, 2 SLEEP
    uint8_t reset_reason;
    char reset_reason_text[DIAG_TIME_TEXT];

    bool have_time;
    char time_text[DIAG_TIME_TEXT]; // UTC, when the clock is valid

    bool have_boot_count;
    uint32_t boot_count;
    char boot_confirm[DIAG_SLOT_TEXT]; // fw_diag_boot_key()
    bool pending_verify;
    bool rollback_capable;
    bool rollback_possible;
    bool rolled_back;
    bool have_rollbacks;
    uint32_t rollbacks;

    // memory / system health
    bool have_heap;
    uint32_t heap_free;
    uint32_t heap_free_min;
    uint32_t heap_largest;

    bool have_psram_heap;
    uint32_t psram_free;
    uint32_t psram_free_min;

    bool wdt_enabled;
    bool wdt_panic;
    uint32_t wdt_timeout_s;

    // subsystems, independent of each other
    diag_subsys_t subsys[DIAG_SUB_COUNT];

    // firmware lifecycle / OTA (reused from fw_ota.c and fw_diag.c)
    char ota_state[DIAG_SLOT_TEXT];
    char ota_error[DIAG_SLOT_TEXT];
    bool ota_busy;
    uint32_t ota_percent;
    bool ota_have_last;
    bool ota_last_ok;
    char ota_last_version[DIAG_VER_TEXT];
    char ota_last_error[DIAG_SLOT_TEXT];
    bool have_target_slot;
    char target_slot[DIAG_SLOT_TEXT];
    bool have_max_image;
    uint32_t max_image;
    bool have_running_bytes;
    uint32_t running_bytes;
    bool update_auth;

    // display and AMOLED care (reused from ui.c)
    bool care_enabled;
    uint16_t care_interval_s;
    uint8_t care_dim_percent;
    int8_t care_x;
    int8_t care_y;
    uint32_t care_shifts;
    uint32_t care_sleeps;
    uint32_t care_wakes;
    uint32_t care_active_s;
    uint32_t care_dimmed_s;
    uint32_t care_sleep_s;
    uint8_t care_brightness; // effective brightness the policy requests

    uint8_t configured_brightness;
    bool on_battery;
    bool panel_sleep_issued;
    bool have_screen_timeout;
    uint16_t screen_timeout_s;

    // events (owned by diag_events.c, copied here only when rendering)
    bool have_events;
    uint32_t event_count;
} diag_snapshot_t;

// ------------------------------------------------------------ formatters

// Escape `src` for a JSON string value into `dst`, including the surrounding
// quotes. Control characters and the two quote/backslash characters are
// escaped; anything else printable is copied. Always NUL-terminates and never
// writes past `len`. Returns the characters written (excluding the
// terminator); a return equal to len-1 means it was truncated.
size_t diag_json_escape(char *dst, size_t len, const char *src);

// One JSON object per section. Each returns the bytes written excluding the
// terminator; the output is always terminated and, when it fits, a complete
// object. On a buffer too small for the whole section the output is truncated
// but bounded and structurally closed.
size_t diag_format_device(const diag_snapshot_t *s, char *buf, size_t len);
size_t diag_format_system(const diag_snapshot_t *s, char *buf, size_t len);
size_t diag_format_firmware(const diag_snapshot_t *s, char *buf, size_t len);
size_t diag_format_display(const diag_snapshot_t *s, char *buf, size_t len);

// The whole subsystem array in one buffer. Callers that stream (the support
// bundle and /api/diagnostics/subsystems) use the per-entry formatter below
// instead and keep their buffers small.
size_t diag_format_subsystems(const diag_snapshot_t *s, char *buf, size_t len);

// A single subsystem object, without the enclosing array. Fits in
// DIAG_SUBSYS_ENTRY_MIN bytes.
#define DIAG_SUBSYS_ENTRY_MIN 256U

size_t diag_format_subsystem(const diag_snapshot_t *s, diag_subsys_id_t id,
                             char *buf, size_t len);

// The short summary used by GET /api/diagnostics and by the panel's top line.
size_t diag_format_summary(const diag_snapshot_t *s, char *buf, size_t len);

// The bundle manifest: format version, what produced it and what it contains.
// `bundle_version` is the support-bundle format version, separate from the
// firmware version on purpose: the two change independently.
#define DIAG_BUNDLE_VERSION 1U

size_t diag_format_manifest(const diag_snapshot_t *s, char *buf, size_t len);

// A one-line summary of the whole device, for the top of the panel: "ok",
// "degraded" or "error". Derived from the mandatory subsystems and the boot
// state only; an optional subsystem being down is degraded, not an error.
const char *diag_overall_key(const diag_snapshot_t *s);

// Text for the operating state (0 ACTIVE, 1 DIMMED, 2 SLEEP), matching ui.h.
const char *diag_power_key(uint8_t state);
