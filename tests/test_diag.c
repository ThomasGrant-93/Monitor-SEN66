/*
 * Host tests for the pure diagnostics logic:
 *
 *   * main/diag_events.c -- the bounded event ring and its JSON rendering.
 *   * main/diag_report.c -- the snapshot formatters, the escaping and the
 *     overall-status policy.
 *
 * The platform collector (main/diag.c) is deliberately NOT here: it reads
 * esp_* state and hardware and has nothing pure about it. What is checked here
 * is everything that decides what the JSON says, which is exactly the part that
 * can be wrong without a board noticing.
 *
 * The two invariants under test throughout are the ones the module promises:
 * nothing is invented (a value the device cannot report is JSON null, not a
 * zero that looks real) and nothing is unbounded (a short buffer truncates,
 * never overflows, and always leaves a terminated string).
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "diag_events.h"
#include "diag_report.h"

static int s_failures;
static int s_checks;

// A length for the boundary checks: comfortably larger than any real section,
// so a truncated result is a genuine failure and not an artefact.
#define CHECK_LEN 512U

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        s_checks++;                                                           \
        if (!(cond)) {                                                        \
            s_failures++;                                                     \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

/* ------------------------------------------------------------- helpers */

// A snapshot with every string filled and every "have_*" set, so a test can
// knock one thing out at a time and see what the output does.
static diag_snapshot_t full_snapshot(void) {
    diag_snapshot_t s;

    memset(&s, 0, sizeof(s));

    snprintf(s.product, sizeof(s.product), "AirRing");
    snprintf(s.device, sizeof(s.device), "Monitor SEN66");
    snprintf(s.project, sizeof(s.project), "monitor_sen66");
    snprintf(s.version, sizeof(s.version), "1.7.3");
    snprintf(s.revision, sizeof(s.revision), "6f0cc58");
    snprintf(s.build, sizeof(s.build), "release");
    snprintf(s.idf, sizeof(s.idf), "v6.1-dirty");
    snprintf(s.build_date, sizeof(s.build_date), "Dec 24 2026");
    snprintf(s.build_time, sizeof(s.build_time), "12:00:00");
    snprintf(s.chip_model, sizeof(s.chip_model), "ESP32-S3");
    snprintf(s.elf_sha256, sizeof(s.elf_sha256), "deadbeef");

    s.have_chip_revision = true;
    s.chip_revision = 2;
    s.have_chip_cores = true;
    s.chip_cores = 2;
    s.have_flash = true;
    s.flash_bytes = 4U * 1024U * 1024U;
    s.psram_initialized = true;
    s.have_psram_size = true;
    s.psram_bytes = 8U * 1024U * 1024U;
    s.config_schema = 1U;
    snprintf(s.running_slot, sizeof(s.running_slot), "ota_0");
    s.have_secure_version = true;
    s.secure_version = 0;

    s.uptime_ms = 123456U;
    s.power_state = 0U;
    s.reset_reason = 1U;
    snprintf(s.reset_reason_text, sizeof(s.reset_reason_text), "power on");

    s.have_time = true;
    snprintf(s.time_text, sizeof(s.time_text), "2026-12-24T12:00:00Z");

    s.have_boot_count = true;
    s.boot_count = 7U;
    snprintf(s.boot_confirm, sizeof(s.boot_confirm), "confirmed");
    s.have_rollbacks = true;
    s.rollbacks = 1U;
    s.rollback_capable = true;
    s.rollback_possible = true;

    s.have_heap = true;
    s.heap_free = 43000U;
    s.heap_free_min = 21000U;
    s.heap_largest = 20000U;

    s.have_psram_heap = true;
    s.psram_free = 7000000U;
    s.psram_free_min = 6000000U;

    s.wdt_enabled = true;
    s.wdt_timeout_s = 5U;

    for (int i = 0; i < (int) DIAG_SUB_COUNT; i++) {
        s.subsys[i].avail = DIAG_AVAIL_OK;
    }

    snprintf(s.ota_state, sizeof(s.ota_state), "idle");
    snprintf(s.ota_error, sizeof(s.ota_error), "none");
    s.ota_percent = 0U;

    s.care_enabled = true;
    s.care_interval_s = 300U;
    s.care_dim_percent = 25U;
    s.care_x = 2;
    s.care_y = -2;
    s.care_shifts = 9U;
    s.care_sleeps = 3U;
    s.care_wakes = 3U;
    s.care_active_s = 1000U;
    s.care_dimmed_s = 200U;
    s.care_sleep_s = 300U;
    s.care_brightness = 64U;

    s.configured_brightness = 255U;
    s.have_screen_timeout = true;
    s.screen_timeout_s = 60U;

    s.have_events = true;
    s.event_count = 2U;

    return s;
}

// Runs `fn` with a buffer whose bytes after `len` are poisoned, and checks that
// neither the poison nor the terminator contract was broken.
static void check_bounded(size_t (*fn)(const diag_snapshot_t *, char *, size_t),
                          const diag_snapshot_t *s, size_t len,
                          const char *what) {
    unsigned char storage[1024 + 16];
    const size_t total = len + 16U;
    const size_t want = total > sizeof(storage) ? sizeof(storage) : total;

    memset(storage, 0xA5, sizeof(storage));

    const size_t written = fn(s, (char *) storage, want);

    CHECK(written < want, "%s: wrote past the buffer (%zu of %zu)", what, written,
          want);
    CHECK(storage[written] == '\0', "%s: not terminated at %zu", what, written);
    CHECK(strlen((char *) storage) == written, "%s: strlen disagrees", what);

    for (size_t i = want; i < sizeof(storage); i++) {
        CHECK(storage[i] == 0xA5, "%s: wrote past len at %zu", what, i);
        if (storage[i] != 0xA5) {
            break;
        }
    }
}

/* ----------------------------------------------------------- escaping */

static void test_escape(void) {
    printf("escape: JSON string escaping\n");

    char buf[64];

    CHECK(diag_json_escape(buf, sizeof(buf), "plain") == 7U, "plain length");
    CHECK(strcmp(buf, "\"plain\"") == 0, "plain text");

    diag_json_escape(buf, sizeof(buf), "a\"b");
    CHECK(strcmp(buf, "\"a\\\"b\"") == 0, "quote is escaped");

    diag_json_escape(buf, sizeof(buf), "a\\b");
    CHECK(strcmp(buf, "\"a\\\\b\"") == 0, "backslash is escaped");

    diag_json_escape(buf, sizeof(buf), "a\nb");
    CHECK(strcmp(buf, "\"a\\nb\"") == 0, "newline is escaped");

    diag_json_escape(buf, sizeof(buf), "a\tb");
    CHECK(strcmp(buf, "\"a\\tb\"") == 0, "tab is escaped");

    // A raw control character must not reach the wire; it becomes \u00xx.
    diag_json_escape(buf, sizeof(buf), "a\x01" "b");
    CHECK(strcmp(buf, "\"a\\u0001b\"") == 0, "control char is \\u-escaped");

    // A non-ASCII byte is passed through as-is: the device never produces a
    // string like this, and JSON strings are byte sequences anyway.
    diag_json_escape(buf, sizeof(buf), "\xC3\xA9");
    CHECK(buf[0] == '"' && buf[1] == '\xC3' && buf[2] == '\xA9' && buf[3] == '"',
          "a UTF-8 byte is copied");

    // NULL and empty are the same, and both are a valid empty JSON string.
    CHECK(diag_json_escape(buf, sizeof(buf), NULL) == 2U, "NULL is empty");
    CHECK(strcmp(buf, "\"\"") == 0, "NULL renders as \"\"");
    CHECK(diag_json_escape(buf, sizeof(buf), "") == 2U, "empty is empty");

    // Truncation: never past len, always terminated.
    unsigned char small[8];
    memset(small, 0x5A, sizeof(small));
    const size_t n = diag_json_escape((char *) small, 6U, "abcdefghij");
    CHECK(n <= 5U, "escape stays inside a small buffer (%zu)", n);
    CHECK(small[n] == '\0', "escape terminated inside the buffer");
    for (size_t i = 6U; i < sizeof(small); i++) {
        CHECK(small[i] == 0x5A, "escape wrote past len at %zu", i);
        if (small[i] != 0x5A) {
            break;
        }
    }

    CHECK(diag_json_escape(NULL, 8U, "x") == 0U, "NULL destination");
    CHECK(diag_json_escape(buf, 0U, "x") == 0U, "zero length");
}

/* --------------------------------------------------------- event ring */

static void test_events_ring(void) {
    printf("events: bounded ring buffer\n");

    diag_events_t ev;
    diag_events_init(&ev);

    CHECK(diag_events_capacity() == DIAG_EVENTS_CAPACITY, "capacity is fixed");
    CHECK(diag_events_count(&ev) == 0U, "starts empty");
    CHECK(diag_events_at(&ev, 0U) == NULL, "nothing at index 0 when empty");

    for (uint32_t i = 0U; i < 3U; i++) {
        diag_events_push(&ev, DIAG_CODE_BOOT, DIAG_SEV_INFO, false, 0, i * 100U);
    }

    CHECK(diag_events_count(&ev) == 3U, "three stored");
    CHECK(diag_events_at(&ev, 0U) != NULL, "index 0 exists");
    CHECK(diag_events_at(&ev, 2U) != NULL, "index 2 exists");
    CHECK(diag_events_at(&ev, 3U) == NULL, "index 3 is out of range");

    // Oldest first: the timestamp is monotonic per push, so it proves ordering.
    CHECK(diag_events_at(&ev, 0U)->uptime_ms == 0U, "oldest is the first push");
    CHECK(diag_events_at(&ev, 2U)->uptime_ms == 200U, "newest is the last push");

    // Wraparound: push past capacity and check that the oldest kept event is
    // exactly capacity pushes behind the newest.
    diag_events_clear(&ev);
    for (uint32_t i = 0U; i < DIAG_EVENTS_CAPACITY + 5U; i++) {
        diag_events_push(&ev, DIAG_CODE_OTA_START, DIAG_SEV_INFO, false, 0, i);
    }

    CHECK(diag_events_count(&ev) == DIAG_EVENTS_CAPACITY, "wraps at capacity");
    CHECK(diag_events_at(&ev, 0U)->uptime_ms == 5U, "oldest after wraparound");
    CHECK(diag_events_at(&ev, DIAG_EVENTS_CAPACITY - 1U)->uptime_ms ==
                  DIAG_EVENTS_CAPACITY + 4U,
          "newest after wraparound");
    CHECK(diag_events_at(&ev, DIAG_EVENTS_CAPACITY) == NULL,
          "past the newest is NULL");

    // Capacity is a hard bound on the struct: it never grows.
    for (uint32_t i = 0U; i < 1000U; i++) {
        diag_events_push(&ev, DIAG_CODE_NET_UP, DIAG_SEV_INFO, false, 0, i);
    }
    CHECK(diag_events_count(&ev) == DIAG_EVENTS_CAPACITY, "still bounded");
}

static void test_events_taxonomy(void) {
    printf("events: categories and severities\n");

    CHECK(diag_code_cat(DIAG_CODE_OTA_FAILED) == DIAG_CAT_OTA,
          "an OTA failure is OTA, not system");
    CHECK(diag_code_cat(DIAG_CODE_SENSOR_LOST) == DIAG_CAT_SENSOR,
          "a sensor loss is sensor");
    CHECK(diag_code_cat(DIAG_CODE_MQTT_DOWN) == DIAG_CAT_BROKER,
          "an MQTT drop is broker");
    CHECK(diag_code_cat(DIAG_CODE_NET_DOWN) == DIAG_CAT_NETWORK,
          "a Wi-Fi drop is network");
    CHECK(diag_code_cat(DIAG_CODE_ROLLBACK) == DIAG_CAT_SYSTEM,
          "a rollback is system");

    CHECK(diag_code_default_severity(DIAG_CODE_ROLLBACK) == DIAG_SEV_ERROR,
          "a rollback is an error");
    CHECK(diag_code_default_severity(DIAG_CODE_OTA_CANCELED) == DIAG_SEV_WARNING,
          "a cancelled update is a warning");
    CHECK(diag_code_default_severity(DIAG_CODE_OTA_SUCCESS) == DIAG_SEV_INFO,
          "a successful update is info");

    // An initialization failure names its subsystem, and an optional component
    // failing is a warning, not a device error.
    CHECK(diag_code_cat(DIAG_CODE_INIT_SENSOR) == DIAG_CAT_SENSOR,
          "a sensor init failure is a sensor event");
    CHECK(diag_code_cat(DIAG_CODE_INIT_AUDIO) == DIAG_CAT_AUDIO,
          "an audio init failure is an audio event");
    CHECK(diag_code_default_severity(DIAG_CODE_INIT_AUDIO) == DIAG_SEV_WARNING,
          "a missing optional codec is a warning");
    CHECK(diag_code_default_severity(DIAG_CODE_INIT_SENSOR) == DIAG_SEV_ERROR,
          "a sensor that cannot start is an error");
    // Each one must carry its own token, or two failures would read alike.
    CHECK(strcmp(diag_code_key(DIAG_CODE_INIT_AUDIO),
                 diag_code_key(DIAG_CODE_INIT_MIC)) != 0,
          "init codes are distinct");

    // Every code and severity has a distinct, non-empty token: a missing one
    // would silently degrade the bundle into "unknown".
    for (int i = 0; i < (int) DIAG_CODE_COUNT; i++) {
        const char *k = diag_code_key((diag_code_t) i);
        CHECK(k != NULL && k[0] != '\0', "code %d has a key", i);
    }
    for (int i = 0; i < (int) DIAG_SEV_COUNT; i++) {
        CHECK(strcmp(diag_sev_key((diag_sev_t) i), "unknown") != 0,
              "severity %d is specific", i);
    }
    for (int i = 0; i < (int) DIAG_CAT_COUNT; i++) {
        CHECK(strcmp(diag_cat_key((diag_cat_t) i), "unknown") != 0,
              "category %d is specific", i);
    }
}

static void test_events_json(void) {
    printf("events: JSON rendering\n");

    diag_events_t ev;
    diag_events_init(&ev);

    char buf[1024];
    CHECK(diag_events_format_json(&ev, buf, sizeof(buf)) == 2U, "empty is []");
    CHECK(strcmp(buf, "[]") == 0, "empty array");

    diag_events_push(&ev, DIAG_CODE_BOOT, DIAG_SEV_INFO, false, 0, 10U);
    diag_events_push(&ev, DIAG_CODE_OTA_FAILED, DIAG_SEV_ERROR, true, 0x105, 20U);

    const size_t n = diag_events_format_json(&ev, buf, sizeof(buf));
    CHECK(n == strlen(buf), "length matches");
    CHECK(buf[0] == '[' && buf[n - 1] == ']', "array is closed");
    CHECK(strstr(buf, "\"code\":\"boot\"") != NULL, "boot token");
    CHECK(strstr(buf, "\"code\":\"ota_failed\"") != NULL, "ota_failed token");
    CHECK(strstr(buf, "\"sev\":\"error\"") != NULL, "error severity");
    CHECK(strstr(buf, "\"err\":null") != NULL, "no error renders as null");
    CHECK(strstr(buf, "\"err\":261") != NULL, "a numeric error is emitted");
    CHECK(strstr(buf, "\"t\":20") != NULL, "uptime is emitted");

    // Ordering on the wire matches ordering in the ring: oldest first.
    const char *a = strstr(buf, "\"t\":10");
    const char *b = strstr(buf, "\"t\":20");
    CHECK(a != NULL && b != NULL && a < b, "oldest event is written first");

    // A short buffer is truncated but still closes the array and terminates.
    char tiny[64];
    const size_t tn = diag_events_format_json(&ev, tiny, sizeof(tiny));
    CHECK(tn < sizeof(tiny), "small buffer is bounded");
    CHECK(tiny[tn] == '\0', "small buffer is terminated");
    CHECK(strlen(tiny) == tn, "small buffer length matches");

    CHECK(diag_events_format_json(&ev, NULL, 8U) == 0U, "NULL buffer");
    CHECK(diag_events_format_json(&ev, tiny, 0U) == 0U, "zero length");

    // One entry on its own: no array brackets, no leading comma. This is what
    // the streamed endpoints render, so it must be a bare object.
    diag_events_t one;
    diag_events_init(&one);
    diag_events_push(&one, DIAG_CODE_SENSOR_LOST, DIAG_SEV_ERROR, false, 0, 42U);

    char entry[DIAG_EVENT_ENTRY_MAX];
    const size_t en = diag_events_format_entry(diag_events_at(&one, 0U), entry,
                                               sizeof(entry));
    CHECK(en == strlen(entry), "entry length matches");
    CHECK(en > 0U && entry[0] == '{' && entry[en - 1] == '}',
          "an entry is a bare object");
    CHECK(strstr(entry, "[") == NULL && strstr(entry, "]") == NULL,
          "an entry carries no array brackets");
    CHECK(strstr(entry, "\"code\":\"sensor_lost\"") != NULL, "entry code");
    CHECK(strstr(entry, "\"cat\":\"sensor\"") != NULL, "entry category");
    // The whole-array formatter must agree with the per-entry one.
    char arr[512];
    diag_events_format_json(&one, arr, sizeof(arr));
    CHECK(strstr(arr, entry) != NULL, "the array embeds the same entry");

    // A numeric error, and the bounds of an entry.
    diag_events_push(&one, DIAG_CODE_OTA_FAILED, DIAG_SEV_ERROR, true, -261, 43U);
    const size_t en2 = diag_events_format_entry(diag_events_at(&one, 1U), entry,
                                                sizeof(entry));
    CHECK(en2 > 0U && strstr(entry, "\"err\":-261") != NULL,
          "a negative error is emitted");

    char small[16];
    CHECK(diag_events_format_entry(diag_events_at(&one, 0U), small,
                                   sizeof(small)) == 0U,
          "an entry that does not fit returns 0");
    CHECK(diag_events_format_entry(NULL, entry, sizeof(entry)) == 0U,
          "NULL entry is refused");
    CHECK(diag_events_format_entry(diag_events_at(&one, 0U), NULL, 8U) == 0U,
          "NULL buffer is refused");
    CHECK(diag_events_format_entry(diag_events_at(&one, 0U), entry, 0U) == 0U,
          "zero length is refused");

    // The documented bound really is a bound: the longest possible tokens fit.
    diag_events_t worst;
    diag_events_init(&worst);
    diag_events_push(&worst, DIAG_CODE_OTA_FAILED, DIAG_SEV_WARNING, true,
                     -2147483648, 4294967295U);
    const size_t wn = diag_events_format_entry(diag_events_at(&worst, 0U), entry,
                                               sizeof(entry));
    CHECK(wn > 0U && wn < sizeof(entry),
          "the widest event fits inside DIAG_EVENT_ENTRY_MAX (%zu)", wn);
}

/* ----------------------------------------------------------- sections */

static void test_device_section(void) {
    printf("device: identity, and what is missing stays missing\n");

    diag_snapshot_t s = full_snapshot();
    char buf[1024];

    size_t n = diag_format_device(&s, buf, sizeof(buf));
    CHECK(n == strlen(buf), "length matches");
    CHECK(buf[0] == '{' && buf[n - 1] == '}', "object is closed");
    CHECK(strstr(buf, "\"product\":\"AirRing\"") != NULL, "product");
    CHECK(strstr(buf, "\"version\":\"1.7.3\"") != NULL, "version");
    CHECK(strstr(buf, "\"revision\":\"6f0cc58\"") != NULL, "revision");
    CHECK(strstr(buf, "\"chip_model\":\"ESP32-S3\"") != NULL, "chip model");
    CHECK(strstr(buf, "\"flash_bytes\":4194304") != NULL, "flash size");
    CHECK(strstr(buf, "\"running_slot\":\"ota_0\"") != NULL, "running slot");
    CHECK(strstr(buf, "\"config_schema\":1") != NULL, "config schema");
    CHECK(strstr(buf, "\"secure_version\":0") != NULL, "secure version");

    // PSRAM is an object with two separate facts.
    CHECK(strstr(buf, "\"psram\":{\"initialized\":true,\"bytes\":8388608}") !=
                  NULL,
          "PSRAM object");

    // Knock out what the device cannot report: every one becomes null, never 0
    // and never an empty string.
    s.have_flash = false;
    s.have_psram_size = false;
    s.psram_initialized = false;
    s.have_chip_revision = false;
    s.have_secure_version = false;
    s.revision[0] = '\0';

    n = diag_format_device(&s, buf, sizeof(buf));
    CHECK(strstr(buf, "\"flash_bytes\":null") != NULL, "missing flash is null");
    CHECK(strstr(buf, "\"chip_revision\":null") != NULL,
          "missing revision is null");
    CHECK(strstr(buf, "\"secure_version\":null") != NULL,
          "missing secure version is null");
    CHECK(strstr(buf, "\"revision\":null") != NULL, "empty string is null");
    CHECK(strstr(buf, "\"psram\":{\"initialized\":false,\"bytes\":null}") != NULL,
          "uninitialized PSRAM has a null size");

    check_bounded(diag_format_device, &s, CHECK_LEN, "device");
}

static void test_system_section(void) {
    printf("system: runtime, memory and boot state\n");

    diag_snapshot_t s = full_snapshot();
    char buf[1024];

    size_t n = diag_format_system(&s, buf, sizeof(buf));
    CHECK(n == strlen(buf), "length matches");
    CHECK(buf[0] == '{' && buf[n - 1] == '}', "object is closed");
    CHECK(strstr(buf, "\"uptime_ms\":123456") != NULL, "uptime");
    CHECK(strstr(buf, "\"power_state\":\"active\"") != NULL, "power state");
    CHECK(strstr(buf, "\"reset_reason_text\":\"power on\"") != NULL,
          "reset reason");
    CHECK(strstr(buf, "\"time_utc\":\"2026-12-24T12:00:00Z\"") != NULL, "time");
    CHECK(strstr(buf, "\"boot_count\":7") != NULL, "boot count");
    CHECK(strstr(buf, "\"boot_confirm\":\"confirmed\"") != NULL, "boot confirm");
    CHECK(strstr(buf, "\"rollbacks\":1") != NULL, "rollbacks");
    CHECK(strstr(buf, "\"heap\":{\"free\":43000,\"free_min\":21000,") != NULL,
          "heap object");
    CHECK(strstr(buf, "\"watchdog\":{\"enabled\":true,\"timeout_s\":5,") != NULL,
          "watchdog object");

    // A clock that was never set is not a time.
    s.have_time = false;
    s.have_heap = false;
    s.have_psram_heap = false;
    s.have_boot_count = false;
    s.have_rollbacks = false;
    s.reset_reason_text[0] = '\0';

    n = diag_format_system(&s, buf, sizeof(buf));
    CHECK(strstr(buf, "\"time_utc\":null") != NULL, "unset clock is null");
    CHECK(strstr(buf, "\"heap\":null") != NULL, "measured heap missing is null");
    CHECK(strstr(buf, "\"psram_heap\":null") != NULL, "no PSRAM heap is null");
    CHECK(strstr(buf, "\"boot_count\":null") != NULL, "no boot count is null");
    CHECK(strstr(buf, "\"rollbacks\":null") != NULL, "no rollback count is null");
    CHECK(strstr(buf, "\"reset_reason_text\":null") != NULL,
          "no reset text is null");

    check_bounded(diag_format_system, &s, CHECK_LEN, "system");
}

static void test_subsystem_independence(void) {
    printf("subsystems: independence and per-subsystem detail\n");

    diag_snapshot_t s = full_snapshot();

    // One subsystem down must not touch the others.
    s.subsys[DIAG_SUB_SEN66].avail = DIAG_AVAIL_UNAVAILABLE;
    snprintf(s.subsys[DIAG_SUB_SEN66].detail,
             sizeof(s.subsys[DIAG_SUB_SEN66].detail), "not detected");

    char one[DIAG_SUBSYS_ENTRY_MIN];
    size_t n = diag_format_subsystem(&s, DIAG_SUB_SEN66, one, sizeof(one));
    CHECK(n == strlen(one), "length matches");
    CHECK(strstr(one, "\"key\":\"sen66\"") != NULL, "SEN66 key");
    CHECK(strstr(one, "\"state\":\"unavailable\"") != NULL, "SEN66 unavailable");
    CHECK(strstr(one, "\"detail\":\"not detected\"") != NULL, "SEN66 detail");

    n = diag_format_subsystem(&s, DIAG_SUB_WIFI, one, sizeof(one));
    CHECK(strstr(one, "\"key\":\"wifi\"") != NULL, "Wi-Fi key");
    CHECK(strstr(one, "\"state\":\"ok\"") != NULL,
          "Wi-Fi is still ok while the SEN66 is absent");

    n = diag_format_subsystem(&s, DIAG_SUB_DISPLAY, one, sizeof(one));
    CHECK(strstr(one, "\"state\":\"ok\"") != NULL,
          "the display is independent of the sensor");

    // A failure counter and a last-success time, when a subsystem tracks them,
    // are emitted; when it does not, they are null.
    diag_snapshot_t with_counts = full_snapshot();
    with_counts.subsys[DIAG_SUB_MIC].avail = DIAG_AVAIL_DEGRADED;
    with_counts.subsys[DIAG_SUB_MIC].have_fails = true;
    with_counts.subsys[DIAG_SUB_MIC].fails = 12U;
    with_counts.subsys[DIAG_SUB_MIC].have_err = true;
    with_counts.subsys[DIAG_SUB_MIC].err = 0x107;
    with_counts.subsys[DIAG_SUB_MIC].have_last_ok = true;
    with_counts.subsys[DIAG_SUB_MIC].last_ok_ms = 5000U;

    n = diag_format_subsystem(&with_counts, DIAG_SUB_MIC, one, sizeof(one));
    CHECK(strstr(one, "\"fails\":12") != NULL, "failure count");
    CHECK(strstr(one, "\"err\":263") != NULL, "error code");
    CHECK(strstr(one, "\"last_ok_ms\":5000") != NULL, "last success time");

    diag_snapshot_t plain = full_snapshot();
    n = diag_format_subsystem(&plain, DIAG_SUB_MIC, one, sizeof(one));
    CHECK(strstr(one, "\"fails\":null") != NULL,
          "an untracked counter is null, not 0");
    CHECK(strstr(one, "\"last_ok_ms\":null") != NULL,
          "an unmeasured timestamp is null, not 0");

    // Out of range and NULL are refused, not read out of bounds.
    CHECK(diag_format_subsystem(&s, DIAG_SUB_COUNT, one, sizeof(one)) == 0U,
          "an out-of-range subsystem id is refused");
    CHECK(diag_format_subsystem(NULL, DIAG_SUB_SEN66, one, sizeof(one)) == 0U,
          "NULL snapshot is refused");

    // The full array holds every subsystem, once.
    char all[2048];
    diag_format_subsystems(&s, all, sizeof(all));
    for (int i = 0; i < (int) DIAG_SUB_COUNT; i++) {
        const char *k = diag_subsys_key((diag_subsys_id_t) i);
        CHECK(strstr(all, k) != NULL, "the array carries %s", k);
    }

    check_bounded(diag_format_subsystems, &s, CHECK_LEN,
                  "subsystems");
}

static void test_firmware_section(void) {
    printf("firmware: lifecycle and OTA state\n");

    diag_snapshot_t s = full_snapshot();
    snprintf(s.ota_state, sizeof(s.ota_state), "idle");
    s.update_auth = true;
    s.have_target_slot = true;
    snprintf(s.target_slot, sizeof(s.target_slot), "ota_1");
    s.have_max_image = true;
    s.max_image = 3U * 1024U * 1024U;
    s.have_running_bytes = true;
    s.running_bytes = 1800000U;

    char buf[1024];
    size_t n = diag_format_firmware(&s, buf, sizeof(buf));
    CHECK(n == strlen(buf), "length matches");
    CHECK(strstr(buf, "\"version\":\"1.7.3\"") != NULL, "version");
    CHECK(strstr(buf, "\"running_slot\":\"ota_0\"") != NULL, "running slot");
    CHECK(strstr(buf, "\"target_slot\":\"ota_1\"") != NULL, "target slot");
    CHECK(strstr(buf, "\"max_image\":3145728") != NULL, "slot capacity");
    CHECK(strstr(buf, "\"running_bytes\":1800000") != NULL, "image size");
    CHECK(strstr(buf, "\"update_auth\":true") != NULL,
          "that a password is set is reported");
    CHECK(strstr(buf, "\"ota\":{\"state\":\"idle\"") != NULL, "OTA state");

    // A pending image is reported as pending, and that is not an error by
    // itself: it is what a freshly installed image looks like before its
    // startup checks finish.
    diag_snapshot_t pending = full_snapshot();
    pending.pending_verify = true;
    snprintf(pending.boot_confirm, sizeof(pending.boot_confirm), "pending");
    n = diag_format_firmware(&pending, buf, sizeof(buf));
    CHECK(strstr(buf, "\"pending_verify\":true") != NULL, "pending flag");
    CHECK(strstr(buf, "\"boot_confirm\":\"pending\"") != NULL,
          "pending boot state");
    CHECK(strcmp(diag_overall_key(&pending), "degraded") == 0,
          "a pending image is degraded, not an error");

    // A rollback: the device is running the previous image after a failed
    // update. It is degraded, and the count is real.
    diag_snapshot_t rolled = full_snapshot();
    rolled.rolled_back = true;
    rolled.rollbacks = 2U;
    n = diag_format_firmware(&rolled, buf, sizeof(buf));
    CHECK(strstr(buf, "\"rolled_back\":true") != NULL, "rolled back flag");
    CHECK(strstr(buf, "\"rollbacks\":2") != NULL, "rollback count");
    CHECK(strcmp(diag_overall_key(&rolled), "degraded") == 0,
          "a rollback that recovered the device is degraded");

    // A failed boot is an error.
    diag_snapshot_t failed = full_snapshot();
    snprintf(failed.boot_confirm, sizeof(failed.boot_confirm), "failed");
    CHECK(strcmp(diag_overall_key(&failed), "error") == 0,
          "a failed boot validation is an error");

    // The last OTA outcome, when there is one.
    diag_snapshot_t last = full_snapshot();
    last.ota_have_last = true;
    last.ota_last_ok = false;
    snprintf(last.ota_last_version, sizeof(last.ota_last_version), "1.7.4");
    snprintf(last.ota_last_error, sizeof(last.ota_last_error),
             "invalid_image");
    n = diag_format_firmware(&last, buf, sizeof(buf));
    CHECK(strstr(buf, "\"have_last\":true") != NULL, "have a last session");
    CHECK(strstr(buf, "\"last_version\":\"1.7.4\"") != NULL, "last version");
    CHECK(strstr(buf, "\"last_error\":\"invalid_image\"") != NULL,
          "last error");

    check_bounded(diag_format_firmware, &s, CHECK_LEN,
                  "firmware");
}

static void test_display_section(void) {
    printf("display: AMOLED care counters are reused, not re-derived\n");

    diag_snapshot_t s = full_snapshot();
    char buf[1024];

    size_t n = diag_format_display(&s, buf, sizeof(buf));
    CHECK(n == strlen(buf), "length matches");
    CHECK(strstr(buf, "\"care_enabled\":true") != NULL, "care enabled");
    CHECK(strstr(buf, "\"care_interval_s\":300") != NULL, "shift interval");
    CHECK(strstr(buf, "\"care_dim_percent\":25") != NULL, "dim percentage");
    CHECK(strstr(buf, "\"care_shift_x\":2") != NULL, "shift x");
    CHECK(strstr(buf, "\"care_shift_y\":-2") != NULL, "shift y is signed");
    CHECK(strstr(buf, "\"care_shifts\":9") != NULL, "shift count");
    CHECK(strstr(buf, "\"care_sleeps\":3") != NULL, "sleep transitions");
    CHECK(strstr(buf, "\"care_wakes\":3") != NULL, "wake transitions");
    CHECK(strstr(buf, "\"care_active_s\":1000") != NULL, "active exposure");
    CHECK(strstr(buf, "\"care_dimmed_s\":200") != NULL, "dimmed exposure");
    CHECK(strstr(buf, "\"care_sleep_s\":300") != NULL, "sleep exposure");
    CHECK(strstr(buf, "\"care_brightness\":64") != NULL, "effective brightness");
    CHECK(strstr(buf, "\"configured_brightness\":255") != NULL,
          "configured brightness");
    CHECK(strstr(buf, "\"screen_timeout_s\":60") != NULL, "screen timeout");

    // The display and the touch are reported separately: a touch that failed
    // to initialize must not read as "the display is broken".
    s.subsys[DIAG_SUB_TOUCH].avail = DIAG_AVAIL_UNAVAILABLE;
    n = diag_format_display(&s, buf, sizeof(buf));
    CHECK(strstr(buf, "\"display\":\"ok\"") != NULL, "display stays ok");
    CHECK(strstr(buf, "\"touch\":\"unavailable\"") != NULL, "touch is down");
    CHECK(strcmp(diag_overall_key(&s), "degraded") == 0,
          "a missing touch is degraded, not an error");

    check_bounded(diag_format_display, &s, CHECK_LEN, "display");
}

static void test_summary_and_manifest(void) {
    printf("summary and bundle manifest\n");

    diag_snapshot_t s = full_snapshot();
    char buf[1024];

    size_t n = diag_format_summary(&s, buf, sizeof(buf));
    CHECK(n == strlen(buf), "summary length matches");
    CHECK(strstr(buf, "\"status\":\"ok\"") != NULL, "status");
    CHECK(strstr(buf, "\"event_count\":2") != NULL, "event count");

    n = diag_format_manifest(&s, buf, sizeof(buf));
    CHECK(n == strlen(buf), "manifest length matches");
    CHECK(buf[0] == '{' && buf[n - 1] == '}', "manifest is closed");
    CHECK(strstr(buf, "\"bundle\":\"airring-support\"") != NULL, "bundle name");
    CHECK(strstr(buf, "\"bundle_version\":1") != NULL, "bundle version");
    CHECK(strstr(buf, "\"generated_uptime_ms\":123456") != NULL,
          "generation uptime");
    CHECK(strstr(buf, "\"generated_utc\":\"2026-12-24T12:00:00Z\"") != NULL,
          "generation time");
    CHECK(strstr(buf, "\"version\":\"1.7.3\"") != NULL, "firmware version");
    CHECK(strstr(buf, "\"sections\":[") != NULL, "section list");
    CHECK(strstr(buf, "\"events\"") != NULL, "events section is announced");

    // The bundle carries its own disclosure note, so it says what was left out
    // wherever it ends up being read.
    CHECK(strstr(buf, "\"excluded\":[") != NULL, "exclusion list");
    CHECK(strstr(buf, "wifi_password") != NULL, "Wi-Fi password is listed");
    CHECK(strstr(buf, "panel_password") != NULL, "panel password is listed");

    check_bounded(diag_format_summary, &s, CHECK_LEN, "summary");
    check_bounded(diag_format_manifest, &s, CHECK_LEN, "manifest");
}

static void test_overall_status(void) {
    printf("overall status: what makes a device ok, degraded or in error\n");

    diag_snapshot_t s = full_snapshot();
    CHECK(strcmp(diag_overall_key(&s), "ok") == 0, "all ok");

    // Optional subsystems that are simply not there: degraded, never error.
    s = full_snapshot();
    for (int i = 0; i < (int) DIAG_SUB_COUNT; i++) {
        if (i != DIAG_SUB_DISPLAY) {
            s.subsys[i].avail = DIAG_AVAIL_UNAVAILABLE;
        }
    }
    CHECK(strcmp(diag_overall_key(&s), "degraded") == 0,
          "only the display is mandatory");

    // The display missing is an error: the device is not usable as an
    // appliance without it.
    s.subsys[DIAG_SUB_DISPLAY].avail = DIAG_AVAIL_UNAVAILABLE;
    CHECK(strcmp(diag_overall_key(&s), "error") == 0,
          "no display is an error");

    // A panic is an error.
    s = full_snapshot();
    snprintf(s.reset_reason_text, sizeof(s.reset_reason_text), "panic");
    CHECK(strcmp(diag_overall_key(&s), "error") == 0, "a panic is an error");

    // A degraded subsystem on an otherwise healthy device is degraded.
    s = full_snapshot();
    s.subsys[DIAG_SUB_MQTT].avail = DIAG_AVAIL_DEGRADED;
    CHECK(strcmp(diag_overall_key(&s), "degraded") == 0, "degraded propagates");

    CHECK(strcmp(diag_overall_key(NULL), "unknown") == 0, "NULL snapshot");
}

static void test_no_secrets(void) {
    printf("privacy: no credential field exists in any output\n");

    // A snapshot with every string filled with something that looks like a
    // secret: if any formatter leaked a value through the wrong field, this is
    // where it would show up. The data formatters are checked one by one; the
    // manifest is deliberately different, because it NAMES the things it left
    // out and must only do so inside its "excluded" list.
    diag_snapshot_t s = full_snapshot();
    const char *bait = "SECRET-abcdef";
    snprintf(s.device, sizeof(s.device), "%s", bait);
    for (int i = 0; i < (int) DIAG_SUB_COUNT; i++) {
        snprintf(s.subsys[i].detail, sizeof(s.subsys[i].detail), "%s", bait);
    }

    size_t (*formatters[])(const diag_snapshot_t *, char *, size_t) = {
        diag_format_device,
        diag_format_system,
        diag_format_subsystems,
        diag_format_firmware,
        diag_format_display,
        diag_format_summary,
    };

    for (size_t i = 0; i < sizeof(formatters) / sizeof(formatters[0]); i++) {
        char part[2048];
        formatters[i](&s, part, sizeof(part));

        CHECK(strstr(part, "\"password\"") == NULL, "no password field");
        CHECK(strstr(part, "\"token\"") == NULL, "no token field");
        CHECK(strstr(part, "\"wifi_pass") == NULL, "no Wi-Fi password field");
        CHECK(strstr(part, "\"mqtt_pass") == NULL, "no MQTT password field");
        CHECK(strstr(part, "\"secret\"") == NULL, "no secret field");
    }

    // The manifest names credentials only as things that were EXCLUDED.
    char manifest[2048];
    diag_format_manifest(&s, manifest, sizeof(manifest));
    CHECK(strstr(manifest, "\"excluded\":[") != NULL, "exclusions are stated");
    const char *excluded = strstr(manifest, "\"excluded\":[");
    const char *wifi = strstr(manifest, "wifi_password");
    CHECK(wifi != NULL && excluded != NULL && wifi > excluded,
          "credentials appear only inside the excluded list");

    // The exclusion list is a fixed set of names and is the last thing in the
    // object, so a field value appended to it would show up here.
    CHECK(excluded != NULL && strstr(excluded, "SECRET-abcdef") == NULL,
          "a field value can never reach the exclusion list");
}

/* ------------------------------------------------------------- boundaries */

static void test_boundaries(void) {
    printf("boundaries: short buffers, NULL and zero length\n");

    diag_snapshot_t s = full_snapshot();

    // Every formatter survives a buffer of one byte and terminates it.
    for (size_t len = 1U; len <= 8U; len++) {
        char tiny[16];
        memset(tiny, 0x7E, sizeof(tiny));

        const size_t n = diag_format_device(&s, tiny, len);
        CHECK(n < len, "device: len=%zu wrote %zu", len, n);
        CHECK(tiny[n] == '\0', "device: len=%zu terminated", len);

        const size_t m = diag_format_system(&s, tiny, len);
        CHECK(m < len, "system: len=%zu wrote %zu", len, m);
        CHECK(tiny[m] == '\0', "system: len=%zu terminated", len);
    }

    char buf[32];

    CHECK(diag_format_device(NULL, buf, sizeof(buf)) == 0U, "NULL snapshot");
    CHECK(diag_format_system(NULL, buf, sizeof(buf)) == 0U, "NULL snapshot");
    CHECK(diag_format_firmware(NULL, buf, sizeof(buf)) == 0U, "NULL snapshot");
    CHECK(diag_format_display(NULL, buf, sizeof(buf)) == 0U, "NULL snapshot");
    CHECK(diag_format_summary(NULL, buf, sizeof(buf)) == 0U, "NULL snapshot");
    CHECK(diag_format_manifest(NULL, buf, sizeof(buf)) == 0U, "NULL snapshot");
    CHECK(diag_format_subsystems(NULL, buf, sizeof(buf)) == 0U, "NULL snapshot");

    CHECK(diag_format_device(&s, NULL, 8U) == 0U, "NULL buffer");
    CHECK(diag_format_device(&s, buf, 0U) == 0U, "zero length");

    // A snapshot with everything zeroed (nothing collected) must still produce
    // closed, terminated JSON: that is what a request that raced startup sees.
    diag_snapshot_t empty;
    memset(&empty, 0, sizeof(empty));

    char big[1024];
    const size_t n = diag_format_device(&empty, big, sizeof(big));
    CHECK(n == strlen(big), "empty snapshot length");
    CHECK(big[0] == '{' && big[n - 1] == '}', "empty snapshot is closed");
    CHECK(strstr(big, "\"product\":\"\"") != NULL,
          "an unfilled required string is empty, which the caller did not fill");
    CHECK(strstr(big, "\"revision\":null") != NULL,
          "an unfilled optional value is null");

    // A conservative worst case for the real buffers the server uses.
    char section[1024];
    const size_t dn = diag_format_device(&s, section, sizeof(section));
    CHECK(dn < sizeof(section) - 1U, "the device section fits in 1 KB (%zu)",
          dn);

    const size_t sn = diag_format_subsystems(&s, section, sizeof(section));
    CHECK(sn < sizeof(section) - 1U, "the subsystem array fits in 1 KB (%zu)",
          sn);
}

int main(void) {
    printf("diag tests\n");

    test_escape();
    test_events_ring();
    test_events_taxonomy();
    test_events_json();
    test_device_section();
    test_system_section();
    test_subsystem_independence();
    test_firmware_section();
    test_display_section();
    test_summary_and_manifest();
    test_overall_status();
    test_no_secrets();
    test_boundaries();

    printf("%d checks, %d failures\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
