// Bounded, in-memory event log for the support bundle.
//
// Pure: no ESP-IDF, no LVGL, no allocation. The platform wrapper (diag.c) owns
// the one instance and guards it with a critical section; this module is the
// storage and the rendering, which is what the host tests drive.
//
// Why an event log exists at all: the lifecycle diagnostics (fw_diag.c) are a
// single record -- what the last update and the last boot did. That answers
// "is this image confirmed" and not "what has been going wrong for the last
// ten minutes". This is the second half: a small fixed ring of significant
// events, oldest first, that overwrites itself.
//
// What goes in it: subsystem initialization failures, sensor communication
// losses, network and broker transitions, OTA start/finish/fail/cancel and
// boot validation outcomes. What does NOT: every sample, every successful
// periodic operation, and never a secret. There is no persistence -- the log
// is RAM only, and losing it on a reset is the point: it describes the run,
// not the device's life.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// How many events are kept. Small on purpose: the bundle is a diagnostic
// artifact, not a syslog, and the newest event always wins.
#define DIAG_EVENTS_CAPACITY 16U

// Category, so a reader can filter without knowing every code.
typedef enum {
    DIAG_CAT_SYSTEM = 0, // the device itself: boot, storage
    DIAG_CAT_OTA,        // the update path
    DIAG_CAT_SENSOR,     // the SEN66
    DIAG_CAT_NETWORK,    // Wi-Fi
    DIAG_CAT_BROKER,     // MQTT
    DIAG_CAT_DISPLAY,    // panel and touch
    DIAG_CAT_AUDIO,      // codec and microphone

    DIAG_CAT_COUNT
} diag_cat_t;

const char *diag_cat_key(diag_cat_t cat);

// Severity, independent of the category.
typedef enum {
    DIAG_SEV_INFO = 0,
    DIAG_SEV_WARNING,
    DIAG_SEV_ERROR,

    DIAG_SEV_COUNT
} diag_sev_t;

const char *diag_sev_key(diag_sev_t sev);

// The event code. Stable and numeric, and each one carries its category and
// the severity it is recorded with by default.
typedef enum {
    DIAG_CODE_NONE = 0,

    DIAG_CODE_BOOT,           // the firmware started
    DIAG_CODE_ROLLBACK,       // the bootloader abandoned the other slot
    DIAG_CODE_BOOT_CONFIRMED, // every mandatory check passed
    DIAG_CODE_BOOT_FAILED,    // a mandatory check failed
    DIAG_CODE_BOOT_EXPIRED,   // startup did not finish inside the window

    DIAG_CODE_OTA_START,
    DIAG_CODE_OTA_SUCCESS,
    DIAG_CODE_OTA_FAILED,
    DIAG_CODE_OTA_CANCELED,

    DIAG_CODE_SENSOR_LOST,
    DIAG_CODE_SENSOR_FOUND,

    DIAG_CODE_NET_UP,
    DIAG_CODE_NET_DOWN,
    DIAG_CODE_NET_PORTAL,

    DIAG_CODE_MQTT_UP,
    DIAG_CODE_MQTT_DOWN,

    // A subsystem that could not be brought up. Each optional component has its
    // own code rather than sharing one "init failed": this log has no free-text
    // field on purpose, so the token is the only place that can say WHICH
    // subsystem. The numeric error is carried separately in `err`.
    DIAG_CODE_INIT_SENSOR,
    DIAG_CODE_INIT_NETWORK,
    DIAG_CODE_INIT_DISPLAY,
    DIAG_CODE_INIT_AUDIO,
    DIAG_CODE_INIT_MIC,
    DIAG_CODE_INIT_RTC,
    DIAG_CODE_INIT_PMU,
    DIAG_CODE_INIT_FAILED, // something else failed to start

    DIAG_CODE_COUNT
} diag_code_t;

const char *diag_code_key(diag_code_t code);
diag_cat_t diag_code_cat(diag_code_t code);

// One recorded event. Fixed size, no pointers, no strings from external input:
// only stable tokens and numbers, so an event can never carry a credential or
// an unbounded blob into the bundle.
typedef struct {
    uint32_t uptime_ms; // monotonic since boot, never wall-clock
    uint8_t code;       // diag_code_t
    uint8_t severity;   // diag_sev_t
    uint8_t category;   // diag_cat_t
    bool have_err;      // whether `err` is meaningful
    int32_t err;        // esp_err_t / ota_err_t / subsystem error, or 0
} diag_event_t;

// The ring. Callers must not touch the fields directly.
typedef struct {
    diag_event_t items[DIAG_EVENTS_CAPACITY];
    uint32_t next;  // index the next push writes to
    uint32_t count; // how many are stored (0..DIAG_EVENTS_CAPACITY)
} diag_events_t;

void diag_events_init(diag_events_t *ev);
void diag_events_clear(diag_events_t *ev);

// Append. When the ring is full the oldest event is dropped. Severity and
// category are taken from the code unless `severity` overrides them -- a
// caller that knows better (a sensor that recovered is INFO, not WARNING)
// passes it explicitly.
void diag_events_push(diag_events_t *ev, diag_code_t code, diag_sev_t severity,
                      bool have_err, int32_t err, uint32_t uptime_ms);

uint32_t diag_events_count(const diag_events_t *ev); // 0..capacity
uint32_t diag_events_capacity(void);

// 0 is the OLDEST stored event, count-1 the newest. NULL when out of range,
// which is how wraparound and ordering are checked in the host tests.
const diag_event_t *diag_events_at(const diag_events_t *ev, uint32_t index);

// Severity the code is recorded with when the caller does not override it.
diag_sev_t diag_code_default_severity(diag_code_t code);

// The bytes one rendered event can occupy, including the terminator: every
// field is a fixed token or a 64-bit number, so this is a hard bound. Callers
// that stream render one entry at a time into a buffer this size.
#define DIAG_EVENT_ENTRY_MAX 192U

// Render ONE event as a JSON object (no array, no trailing comma) into `buf`.
// Returns the bytes written excluding the terminator, or 0 if it did not fit.
size_t diag_events_format_entry(const diag_event_t *ev, char *buf, size_t len);

// Render the whole log as a JSON array, oldest first, into `buf`. Bounded:
// never writes past `len`, always NUL-terminates, and closes the array even
// when it has to stop early. Returns the number of bytes written (excluding
// the terminator).
size_t diag_events_format_json(const diag_events_t *ev, char *buf, size_t len);
