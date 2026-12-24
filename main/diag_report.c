#include "diag_report.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* --------------------------------------------------------------- tables */

const char *diag_subsys_key(diag_subsys_id_t id) {
    switch (id) {
    case DIAG_SUB_SEN66:   return "sen66";
    case DIAG_SUB_WIFI:    return "wifi";
    case DIAG_SUB_MQTT:    return "mqtt";
    case DIAG_SUB_RTC:     return "rtc";
    case DIAG_SUB_PMU:     return "pmu";
    case DIAG_SUB_AUDIO:   return "audio";
    case DIAG_SUB_MIC:     return "mic";
    case DIAG_SUB_DISPLAY: return "display";
    case DIAG_SUB_TOUCH:   return "touch";
    case DIAG_SUB_OTA:     return "ota";
    default:               return "unknown";
    }
}

const char *diag_subsys_label(diag_subsys_id_t id) {
    switch (id) {
    case DIAG_SUB_SEN66:   return "SEN66";
    case DIAG_SUB_WIFI:    return "Wi-Fi";
    case DIAG_SUB_MQTT:    return "MQTT";
    case DIAG_SUB_RTC:     return "RTC";
    case DIAG_SUB_PMU:     return "PMU";
    case DIAG_SUB_AUDIO:   return "Audio";
    case DIAG_SUB_MIC:     return "Microphone";
    case DIAG_SUB_DISPLAY: return "Display";
    case DIAG_SUB_TOUCH:   return "Touch";
    case DIAG_SUB_OTA:     return "OTA";
    default:               return "Unknown";
    }
}

const char *diag_avail_key(diag_avail_t avail) {
    switch (avail) {
    case DIAG_AVAIL_OK:          return "ok";
    case DIAG_AVAIL_DEGRADED:    return "degraded";
    case DIAG_AVAIL_UNAVAILABLE: return "unavailable";
    case DIAG_AVAIL_DISABLED:    return "disabled";
    default:                     return "unknown";
    }
}

const char *diag_power_key(uint8_t state) {
    switch (state) {
    case 0U:  return "active";
    case 1U:  return "dimmed";
    case 2U:  return "sleep";
    default:  return "unknown";
    }
}

/* ------------------------------------------------------------- escaping */

size_t diag_json_escape(char *dst, size_t len, const char *src) {
    if (dst == NULL || len == 0U) {
        return 0U;
    }

    size_t o = 0U;

    // Always keeps room for the closing quote and the terminator.
    const size_t room = len - 1U;

    dst[0] = '\0';

    #define PUT(ch)                                                           \
        do {                                                                  \
            if (o >= room) {                                                  \
                dst[o] = '\0';                                                \
                return o;                                                     \
            }                                                                 \
            dst[o++] = (char) (ch);                                           \
        } while (0)

    PUT('"');

    if (src != NULL) {
        for (const unsigned char *p = (const unsigned char *) src; *p != 0U; p++) {
            const unsigned char c = *p;

            switch (c) {
            case '"':  PUT('\\'); PUT('"');  break;
            case '\\': PUT('\\'); PUT('\\'); break;
            case '\n': PUT('\\'); PUT('n');  break;
            case '\r': PUT('\\'); PUT('r');  break;
            case '\t': PUT('\\'); PUT('t');  break;
            default:
                if (c < 0x20U) {
                    char esc[8];
                    snprintf(esc, sizeof(esc), "\\u%04x", (unsigned) c);
                    for (int i = 0; esc[i] != '\0'; i++) {
                        PUT(esc[i]);
                    }
                } else {
                    PUT(c);
                }
                break;
            }
        }
    }

    PUT('"');

    #undef PUT

    dst[o] = '\0';
    return o;
}

/* ---------------------------------------------------------------- sink */

// A bounded string builder. Every append either fits whole or is refused; the
// buffer is always terminated and never written past.
typedef struct {
    char *buf;
    size_t cap;
    size_t used;
} sink_t;

static void sink_init(sink_t *s, char *buf, size_t len) {
    s->buf = buf;
    s->cap = len;
    s->used = 0U;

    if (len > 0U) {
        buf[0] = '\0';
    }
}

static void sink_puts(sink_t *s, const char *text) {
    if (s->cap == 0U || text == NULL) {
        return;
    }

    const size_t n = strlen(text);

    if (s->used + n + 1U > s->cap) {
        return;
    }

    memcpy(s->buf + s->used, text, n);
    s->used += n;
    s->buf[s->used] = '\0';
}

static void sink_putf(sink_t *s, const char *fmt, ...) {
    if (s->cap == 0U || s->used + 1U >= s->cap) {
        return;
    }

    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(s->buf + s->used, s->cap - s->used, fmt, ap);
    va_end(ap);

    if (n < 0) {
        return;
    }

    if ((size_t) n >= s->cap - s->used) {
        // Truncated by vsnprintf, which still terminated it; drop the rest.
        s->used = s->cap - 1U;
        return;
    }

    s->used += (size_t) n;
}

// Appends a closing sequence, replacing the tail when there is no room, so a
// truncated document still reads as structurally closed.
static void sink_close(sink_t *s, const char *closers) {
    if (s->cap == 0U) {
        return;
    }

    const size_t n = strlen(closers);

    if (s->used + n + 1U <= s->cap) {
        memcpy(s->buf + s->used, closers, n);
        s->used += n;
        s->buf[s->used] = '\0';
        return;
    }

    if (s->used >= n) {
        memcpy(s->buf + s->used - n, closers, n);
        s->buf[s->used] = '\0';
    }
}

// Field cursor, so the commas between members are never forgotten.
typedef struct {
    sink_t *s;
    bool first;
} fields_t;

static void fields_begin(fields_t *f, sink_t *s) {
    f->s = s;
    f->first = true;
}

static void fields_sep(fields_t *f) {
    if (!f->first) {
        sink_puts(f->s, ",");
    }
    f->first = false;
}

static void kv_str(fields_t *f, const char *key, const char *val) {
    char esc[DIAG_TEXT * 2U + 8U];

    diag_json_escape(esc, sizeof(esc), val != NULL ? val : "");
    fields_sep(f);
    sink_putf(f->s, "\"%s\":%s", key, esc);
}

// Emits null for an empty/unknown string instead of "" (which reads like a
// value nobody filled in).
static void kv_str_or_null(fields_t *f, const char *key, const char *val) {
    if (val == NULL || val[0] == '\0') {
        fields_sep(f);
        sink_putf(f->s, "\"%s\":null", key);
        return;
    }

    kv_str(f, key, val);
}

static void kv_u32(fields_t *f, const char *key, uint32_t val) {
    fields_sep(f);
    sink_putf(f->s, "\"%s\":%lu", key, (unsigned long) val);
}

static void kv_i32(fields_t *f, const char *key, int32_t val) {
    fields_sep(f);
    sink_putf(f->s, "\"%s\":%ld", key, (long) val);
}

static void kv_u32_or_null(fields_t *f, const char *key, bool have,
                           uint32_t val) {
    if (!have) {
        fields_sep(f);
        sink_putf(f->s, "\"%s\":null", key);
        return;
    }

    kv_u32(f, key, val);
}

static void kv_i32_or_null(fields_t *f, const char *key, bool have, int32_t val) {
    if (!have) {
        fields_sep(f);
        sink_putf(f->s, "\"%s\":null", key);
        return;
    }

    kv_i32(f, key, val);
}

static void kv_bool(fields_t *f, const char *key, bool val) {
    fields_sep(f);
    sink_putf(f->s, "\"%s\":%s", key, val ? "true" : "false");
}

// A pre-built nested object, emitted as the value of `key`.
static void kv_raw(fields_t *f, const char *key, const char *json) {
    fields_sep(f);
    sink_putf(f->s, "\"%s\":%s", key, json);
}

/* ------------------------------------------------- nested sub-objects */

static void fmt_heap(const diag_snapshot_t *s, char *buf, size_t len) {
    if (!s->have_heap) {
        snprintf(buf, len, "null");
        return;
    }

    snprintf(buf, len, "{\"free\":%lu,\"free_min\":%lu,\"largest\":%lu}",
             (unsigned long) s->heap_free, (unsigned long) s->heap_free_min,
             (unsigned long) s->heap_largest);
}

static void fmt_psram_heap(const diag_snapshot_t *s, char *buf, size_t len) {
    if (!s->have_psram_heap) {
        snprintf(buf, len, "null");
        return;
    }

    snprintf(buf, len, "{\"free\":%lu,\"free_min\":%lu}",
             (unsigned long) s->psram_free, (unsigned long) s->psram_free_min);
}

static void fmt_psram(const diag_snapshot_t *s, char *buf, size_t len) {
    char size[24];

    if (s->have_psram_size) {
        snprintf(size, sizeof(size), "%lu", (unsigned long) s->psram_bytes);
    } else {
        snprintf(size, sizeof(size), "null");
    }

    snprintf(buf, len, "{\"initialized\":%s,\"bytes\":%s}",
             s->psram_initialized ? "true" : "false", size);
}

/* ------------------------------------------------------------ sections */

size_t diag_format_device(const diag_snapshot_t *s, char *buf, size_t len) {
    if (s == NULL || buf == NULL || len == 0U) {
        return 0U;
    }

    sink_t k;
    sink_init(&k, buf, len);

    fields_t f;
    fields_begin(&f, &k);
    sink_puts(&k, "{");

    kv_str(&f, "product", s->product);
    kv_str(&f, "device", s->device);
    kv_str(&f, "project", s->project);
    kv_str(&f, "version", s->version);
    kv_str_or_null(&f, "revision", s->revision);
    kv_str(&f, "build", s->build);
    kv_str_or_null(&f, "idf", s->idf);
    kv_str_or_null(&f, "build_date", s->build_date);
    kv_str_or_null(&f, "build_time", s->build_time);
    kv_str_or_null(&f, "chip_model", s->chip_model);
    kv_u32_or_null(&f, "chip_revision", s->have_chip_revision, s->chip_revision);
    kv_u32_or_null(&f, "chip_cores", s->have_chip_cores, s->chip_cores);
    kv_u32_or_null(&f, "flash_bytes", s->have_flash, s->flash_bytes);
    kv_str_or_null(&f, "elf_sha256", s->elf_sha256);

    // PSRAM "initialized" is a fact about this boot; the size is what the
    // silicon reports. They are separate because a board can bring PSRAM up and
    // still fail to read its size.
    {
        char psram[64];
        fmt_psram(s, psram, sizeof(psram));
        kv_raw(&f, "psram", psram);
    }

    kv_u32(&f, "config_schema", s->config_schema);
    kv_str_or_null(&f, "running_slot", s->running_slot);
    kv_u32_or_null(&f, "secure_version", s->have_secure_version,
                   s->secure_version);

    sink_close(&k, "}");

    return k.used;
}

size_t diag_format_system(const diag_snapshot_t *s, char *buf, size_t len) {
    if (s == NULL || buf == NULL || len == 0U) {
        return 0U;
    }

    sink_t k;
    sink_init(&k, buf, len);

    fields_t f;
    fields_begin(&f, &k);
    sink_puts(&k, "{");

    kv_u32(&f, "uptime_ms", s->uptime_ms);
    kv_str(&f, "power_state", diag_power_key(s->power_state));
    kv_u32(&f, "reset_reason", s->reset_reason);
    kv_str_or_null(&f, "reset_reason_text", s->reset_reason_text);
    kv_str_or_null(&f, "time_utc", s->have_time ? s->time_text : NULL);

    kv_u32_or_null(&f, "boot_count", s->have_boot_count, s->boot_count);
    kv_str_or_null(&f, "boot_confirm", s->boot_confirm);
    kv_bool(&f, "pending_verify", s->pending_verify);
    kv_bool(&f, "rollback_capable", s->rollback_capable);
    kv_bool(&f, "rollback_possible", s->rollback_possible);
    kv_bool(&f, "rolled_back", s->rolled_back);
    kv_u32_or_null(&f, "rollbacks", s->have_rollbacks, s->rollbacks);

    {
        char heap[96];
        fmt_heap(s, heap, sizeof(heap));
        kv_raw(&f, "heap", heap);
    }

    {
        char psram[80];
        fmt_psram_heap(s, psram, sizeof(psram));
        kv_raw(&f, "psram_heap", psram);
    }

    // The task watchdog is reported from the build configuration, which is the
    // only source IDF exposes; there is no runtime getter for it. Saying so is
    // better than a "status" nobody can read.
    fields_sep(&f);
    sink_putf(&k, "\"watchdog\":{\"enabled\":%s,\"timeout_s\":%lu,"
                  "\"panic\":%s}",
              s->wdt_enabled ? "true" : "false",
              (unsigned long) s->wdt_timeout_s,
              s->wdt_panic ? "true" : "false");

    sink_close(&k, "}");

    return k.used;
}

size_t diag_format_subsystem(const diag_snapshot_t *s, diag_subsys_id_t id,
                             char *buf, size_t len) {
    if (s == NULL || buf == NULL || len == 0U || id >= DIAG_SUB_COUNT) {
        return 0U;
    }

    const diag_subsys_t *sub = &s->subsys[id];

    sink_t k;
    sink_init(&k, buf, len);

    fields_t f;
    fields_begin(&f, &k);
    sink_puts(&k, "{");

    kv_str(&f, "key", diag_subsys_key(id));
    kv_str(&f, "label", diag_subsys_label(id));
    kv_str(&f, "state", diag_avail_key(sub->avail));
    kv_i32_or_null(&f, "err", sub->have_err, sub->err);
    kv_u32_or_null(&f, "fails", sub->have_fails, sub->fails);
    kv_u32_or_null(&f, "last_ok_ms", sub->have_last_ok, sub->last_ok_ms);
    kv_str_or_null(&f, "detail", sub->detail);

    sink_close(&k, "}");

    return k.used;
}

size_t diag_format_subsystems(const diag_snapshot_t *s, char *buf, size_t len) {
    if (s == NULL || buf == NULL || len == 0U) {
        return 0U;
    }

    sink_t k;
    sink_init(&k, buf, len);
    sink_puts(&k, "{\"subsystems\":[");

    for (int i = 0; i < (int) DIAG_SUB_COUNT; i++) {
        char one[DIAG_SUBSYS_ENTRY_MIN];
        diag_format_subsystem(s, (diag_subsys_id_t) i, one, sizeof(one));

        if (i > 0) {
            sink_puts(&k, ",");
        }
        sink_puts(&k, one);
    }

    sink_close(&k, "]}");

    return k.used;
}

size_t diag_format_firmware(const diag_snapshot_t *s, char *buf, size_t len) {
    if (s == NULL || buf == NULL || len == 0U) {
        return 0U;
    }

    sink_t k;
    sink_init(&k, buf, len);

    fields_t f;
    fields_begin(&f, &k);
    sink_puts(&k, "{");

    kv_str(&f, "version", s->version);
    kv_str_or_null(&f, "revision", s->revision);
    kv_str_or_null(&f, "running_slot", s->running_slot);
    kv_str_or_null(&f, "target_slot", s->have_target_slot ? s->target_slot : NULL);
    kv_u32_or_null(&f, "max_image", s->have_max_image, s->max_image);
    kv_u32_or_null(&f, "running_bytes", s->have_running_bytes,
                   s->running_bytes);
    // Whether a panel password is set. The password itself is never read here
    // and has no field to travel in.
    kv_bool(&f, "update_auth", s->update_auth);

    kv_str_or_null(&f, "boot_confirm", s->boot_confirm);
    kv_bool(&f, "pending_verify", s->pending_verify);
    kv_bool(&f, "rolled_back", s->rolled_back);
    kv_u32_or_null(&f, "rollbacks", s->have_rollbacks, s->rollbacks);

    {
        char esc_state[DIAG_TEXT];
        char esc_error[DIAG_TEXT];
        char esc_last_version[DIAG_TEXT];
        char esc_last_error[DIAG_TEXT];

        diag_json_escape(esc_state, sizeof(esc_state), s->ota_state);
        diag_json_escape(esc_error, sizeof(esc_error), s->ota_error);

        const bool have_last_version = s->ota_last_version[0] != '\0';
        const bool have_last_error = s->ota_last_error[0] != '\0';

        if (have_last_version) {
            diag_json_escape(esc_last_version, sizeof(esc_last_version),
                             s->ota_last_version);
        }
        if (have_last_error) {
            diag_json_escape(esc_last_error, sizeof(esc_last_error),
                             s->ota_last_error);
        }

        fields_sep(&f);
        sink_putf(&k,
                  "\"ota\":{\"state\":%s,\"error\":%s,\"busy\":%s,"
                  "\"percent\":%lu,\"have_last\":%s,\"last_ok\":%s,"
                  "\"last_version\":%s,\"last_error\":%s}",
                  esc_state, esc_error, s->ota_busy ? "true" : "false",
                  (unsigned long) s->ota_percent,
                  s->ota_have_last ? "true" : "false",
                  s->ota_last_ok ? "true" : "false",
                  have_last_version ? esc_last_version : "null",
                  have_last_error ? esc_last_error : "null");
    }

    sink_close(&k, "}");

    return k.used;
}

size_t diag_format_display(const diag_snapshot_t *s, char *buf, size_t len) {
    if (s == NULL || buf == NULL || len == 0U) {
        return 0U;
    }

    sink_t k;
    sink_init(&k, buf, len);

    fields_t f;
    fields_begin(&f, &k);
    sink_puts(&k, "{");

    kv_str(&f, "display", diag_avail_key(s->subsys[DIAG_SUB_DISPLAY].avail));
    kv_str(&f, "touch", diag_avail_key(s->subsys[DIAG_SUB_TOUCH].avail));

    kv_bool(&f, "care_enabled", s->care_enabled);
    kv_u32(&f, "care_interval_s", s->care_interval_s);
    kv_u32(&f, "care_dim_percent", s->care_dim_percent);
    kv_i32(&f, "care_shift_x", s->care_x);
    kv_i32(&f, "care_shift_y", s->care_y);
    kv_u32(&f, "care_shifts", s->care_shifts);
    kv_u32(&f, "care_sleeps", s->care_sleeps);
    kv_u32(&f, "care_wakes", s->care_wakes);
    kv_u32(&f, "care_active_s", s->care_active_s);
    kv_u32(&f, "care_dimmed_s", s->care_dimmed_s);
    kv_u32(&f, "care_sleep_s", s->care_sleep_s);
    kv_u32(&f, "care_brightness", s->care_brightness);

    kv_u32(&f, "configured_brightness", s->configured_brightness);
    kv_str(&f, "power_state", diag_power_key(s->power_state));
    kv_bool(&f, "on_battery", s->on_battery);
    kv_bool(&f, "panel_sleep_issued", s->panel_sleep_issued);
    kv_u32_or_null(&f, "screen_timeout_s", s->have_screen_timeout,
                   s->screen_timeout_s);

    sink_close(&k, "}");

    return k.used;
}

size_t diag_format_summary(const diag_snapshot_t *s, char *buf, size_t len) {
    if (s == NULL || buf == NULL || len == 0U) {
        return 0U;
    }

    sink_t k;
    sink_init(&k, buf, len);

    fields_t f;
    fields_begin(&f, &k);
    sink_puts(&k, "{");

    kv_str(&f, "status", diag_overall_key(s));
    kv_str(&f, "product", s->product);
    kv_str(&f, "device", s->device);
    kv_str(&f, "version", s->version);
    kv_str_or_null(&f, "revision", s->revision);
    kv_str_or_null(&f, "running_slot", s->running_slot);
    kv_u32(&f, "uptime_ms", s->uptime_ms);
    kv_str_or_null(&f, "reset_reason_text", s->reset_reason_text);
    kv_str_or_null(&f, "boot_confirm", s->boot_confirm);
    kv_bool(&f, "pending_verify", s->pending_verify);
    kv_bool(&f, "rolled_back", s->rolled_back);
    kv_u32_or_null(&f, "rollbacks", s->have_rollbacks, s->rollbacks);
    kv_str(&f, "ota_state", s->ota_state);
    kv_bool(&f, "ota_busy", s->ota_busy);
    kv_u32_or_null(&f, "heap_free", s->have_heap, s->heap_free);
    kv_u32_or_null(&f, "heap_free_min", s->have_heap, s->heap_free_min);
    kv_u32_or_null(&f, "psram_free", s->have_psram_heap, s->psram_free);
    kv_bool(&f, "care_enabled", s->care_enabled);
    kv_str(&f, "power_state", diag_power_key(s->power_state));
    kv_bool(&f, "have_events", s->have_events);
    kv_u32(&f, "event_count", s->event_count);

    sink_close(&k, "}");

    return k.used;
}

size_t diag_format_manifest(const diag_snapshot_t *s, char *buf, size_t len) {
    if (s == NULL || buf == NULL || len == 0U) {
        return 0U;
    }

    sink_t k;
    sink_init(&k, buf, len);

    fields_t f;
    fields_begin(&f, &k);
    sink_puts(&k, "{");

    kv_str(&f, "bundle", "airring-support");
    kv_u32(&f, "bundle_version", DIAG_BUNDLE_VERSION);
    kv_u32(&f, "generated_uptime_ms", s->uptime_ms);
    kv_str_or_null(&f, "generated_utc", s->have_time ? s->time_text : NULL);
    kv_str(&f, "product", s->product);
    kv_str(&f, "device", s->device);
    kv_str(&f, "version", s->version);
    kv_str_or_null(&f, "revision", s->revision);
    kv_str_or_null(&f, "chip_model", s->chip_model);
    kv_bool(&f, "pending_verify", s->pending_verify);
    kv_bool(&f, "rolled_back", s->rolled_back);
    kv_str(&f, "status", diag_overall_key(s));

    fields_sep(&f);
    sink_puts(&k, "\"sections\":[\"manifest\",\"device\",\"system\","
                  "\"subsystems\",\"firmware\",\"display\",\"events\"]");

    // Stated inside the artifact, so a bundle that is read somewhere else
    // carries its own disclosure note.
    fields_sep(&f);
    sink_puts(&k, "\"excluded\":[\"wifi_password\",\"mqtt_credentials\","
                  "\"panel_password\",\"nvs_contents\",\"private_keys\","
                  "\"user_entries\"]");

    sink_close(&k, "}");

    return k.used;
}

const char *diag_overall_key(const diag_snapshot_t *s) {
    if (s == NULL) {
        return "unknown";
    }

    // A panic or a boot that failed its own validation is an error. A rollback
    // recovered the device, so it is reported as degraded rather than as a
    // failure that is still happening.
    if (strcmp(s->reset_reason_text, "panic") == 0 ||
        strcmp(s->boot_confirm, "failed") == 0 ||
        strcmp(s->boot_confirm, "expired") == 0) {
        return "error";
    }

    // The display is the only subsystem whose long-term absence makes the
    // device unusable as an appliance; everything else is optional by design.
    if (s->subsys[DIAG_SUB_DISPLAY].avail == DIAG_AVAIL_UNAVAILABLE) {
        return "error";
    }

    if (s->rolled_back || s->pending_verify) {
        return "degraded";
    }

    for (int i = 0; i < (int) DIAG_SUB_COUNT; i++) {
        const diag_avail_t a = s->subsys[i].avail;

        if (a == DIAG_AVAIL_UNAVAILABLE || a == DIAG_AVAIL_DEGRADED) {
            return "degraded";
        }
    }

    return "ok";
}
