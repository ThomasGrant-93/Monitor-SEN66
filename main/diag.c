#include "diag.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#include "display.h"
#include "fw_auth.h"
#include "fw_boot.h"
#include "fw_diag.h"
#include "fw_meta.h"
#include "fw_ota.h"
#include "ha_mqtt.h"
#include "mic.h"
#include "net.h"
#include "ota_state.h"
#include "pmu_axp2101.h"
#include "rtc_pcf85063.h"
#include "sen66.h"
#include "sound.h"
#include "ui.h"

// A clock earlier than this is the RTC's "never set" epoch, not a real time.
// The same threshold app_main.c uses before trusting the RTC or NTP.
#define DIAG_MIN_VALID_EPOCH ((time_t) 1700000000)

/* ------------------------------------------------------------ event log */
//
// One instance, owned here. The pure ring in diag_events.c has no locking of
// its own: a push can come from the sensor task, the MQTT callback or the LVGL
// timer, and a read comes from the HTTP server, so every access goes through a
// short critical section. Rendering copies the whole (fixed-size) ring out
// first, so no critical section is ever held while formatting.

static diag_events_t s_events;
static portMUX_TYPE s_events_mux = portMUX_INITIALIZER_UNLOCKED;

void diag_record(diag_code_t code, diag_sev_t severity, bool have_err,
                 int32_t err) {
    const uint32_t uptime_ms = (uint32_t) (esp_timer_get_time() / 1000);

    portENTER_CRITICAL(&s_events_mux);
    diag_events_push(&s_events, code, severity, have_err, err, uptime_ms);
    portEXIT_CRITICAL(&s_events_mux);
}

uint32_t diag_event_count(void) {
    portENTER_CRITICAL(&s_events_mux);
    const uint32_t count = diag_events_count(&s_events);
    portEXIT_CRITICAL(&s_events_mux);

    return count;
}

size_t diag_format_events(char *buf, size_t len) {
    diag_events_t copy;

    portENTER_CRITICAL(&s_events_mux);
    copy = s_events;
    portEXIT_CRITICAL(&s_events_mux);

    return diag_events_format_json(&copy, buf, len);
}

size_t diag_format_event(uint32_t index, char *buf, size_t len) {
    diag_event_t entry;
    bool found = false;

    portENTER_CRITICAL(&s_events_mux);
    const diag_event_t *at = diag_events_at(&s_events, index);
    if (at != NULL) {
        entry = *at;
        found = true;
    }
    portEXIT_CRITICAL(&s_events_mux);

    if (!found) {
        return 0U;
    }

    return diag_events_format_entry(&entry, buf, len);
}

void diag_init(void) {
    portENTER_CRITICAL(&s_events_mux);
    diag_events_init(&s_events);
    portEXIT_CRITICAL(&s_events_mux);

    // The boot event is recorded here rather than by the caller, so "the ring
    // always starts with why this boot happened" is a property of the module.
    fw_boot_info_t boot;
    fw_boot_info(&boot);

    if (boot.rolled_back) {
        diag_record(DIAG_CODE_ROLLBACK, DIAG_SEV_ERROR, false, 0);
    }

    diag_record(DIAG_CODE_BOOT, DIAG_SEV_INFO, false, 0);
}

/* ------------------------------------------------------------ collection */

static const char *chip_model_text(esp_chip_model_t model) {
    switch (model) {
    case CHIP_ESP32:    return "ESP32";
    case CHIP_ESP32S2:  return "ESP32-S2";
    case CHIP_ESP32S3:  return "ESP32-S3";
    case CHIP_ESP32C3:  return "ESP32-C3";
    case CHIP_ESP32C2:  return "ESP32-C2";
    case CHIP_ESP32C6:  return "ESP32-C6";
    case CHIP_ESP32H2:  return "ESP32-H2";
    case CHIP_ESP32P4:  return "ESP32-P4";
    default:            return "unknown";
    }
}

static void copy_text(char *dst, size_t len, const char *src) {
    if (len == 0U) {
        return;
    }

    snprintf(dst, len, "%s", src != NULL ? src : "");
}

// The subsystem report is built entry by entry, each from its own accessor.
// There is deliberately no shared "system up" input: if there were, one
// subsystem failing could drag the rest down with it.

static void collect_sen66(diag_subsys_t *sub) {
    if (sen66_present()) {
        sub->avail = DIAG_AVAIL_OK;
        copy_text(sub->detail, sizeof(sub->detail), "present");
    } else {
        // Not an error for the device and not an error for this subsystem
        // either: the sensor is a component that may simply not be connected.
        sub->avail = DIAG_AVAIL_UNAVAILABLE;
        copy_text(sub->detail, sizeof(sub->detail), "not detected");
    }
}

static void collect_wifi(diag_subsys_t *sub) {
    switch (net_state()) {
    case NET_CONNECTED:
        sub->avail = DIAG_AVAIL_OK;
        copy_text(sub->detail, sizeof(sub->detail), "connected");
        break;
    case NET_CONNECTING:
        sub->avail = DIAG_AVAIL_DEGRADED;
        copy_text(sub->detail, sizeof(sub->detail), "connecting");
        break;
    case NET_PORTAL:
        sub->avail = DIAG_AVAIL_DEGRADED;
        copy_text(sub->detail, sizeof(sub->detail), "setup portal");
        break;
    case NET_IDLE:
    default:
        sub->avail = DIAG_AVAIL_UNKNOWN;
        copy_text(sub->detail, sizeof(sub->detail), "idle");
        break;
    }
}

static void collect_mqtt(diag_subsys_t *sub) {
    // "Not connected" is the expected state when no broker is configured, so it
    // is reported as unavailable rather than as a fault.
    if (ha_mqtt_connected()) {
        sub->avail = DIAG_AVAIL_OK;
        copy_text(sub->detail, sizeof(sub->detail), "connected");
    } else {
        sub->avail = DIAG_AVAIL_DISABLED;
        copy_text(sub->detail, sizeof(sub->detail), "not connected");
    }
}

static void collect_rtc(diag_subsys_t *sub) {
    if (rtc_pcf85063_available()) {
        sub->avail = DIAG_AVAIL_OK;
        copy_text(sub->detail, sizeof(sub->detail), "present");
    } else {
        sub->avail = DIAG_AVAIL_UNAVAILABLE;
        copy_text(sub->detail, sizeof(sub->detail), "not detected");
    }
}

static void collect_pmu(diag_subsys_t *sub) {
    if (!pmu_available()) {
        sub->avail = DIAG_AVAIL_UNAVAILABLE;
        copy_text(sub->detail, sizeof(sub->detail), "not detected");
        return;
    }

    pmu_status_t battery;
    if (pmu_read(&battery) != ESP_OK) {
        sub->avail = DIAG_AVAIL_DEGRADED;
        copy_text(sub->detail, sizeof(sub->detail), "no response");
        return;
    }

    sub->avail = DIAG_AVAIL_OK;
    copy_text(sub->detail, sizeof(sub->detail),
              battery.present ? "battery present"
                              : (battery.vbus ? "USB power" : "no battery"));
}

static void collect_audio(diag_subsys_t *sub) {
    // The output codec and the microphone share the I2S clock core but are
    // otherwise independent: the microphone can work with the amplifier gone.
    if (sound_available()) {
        sub->avail = DIAG_AVAIL_OK;
        copy_text(sub->detail, sizeof(sub->detail), "output ready");
    } else if (sound_clocks_ready()) {
        sub->avail = DIAG_AVAIL_DEGRADED;
        copy_text(sub->detail, sizeof(sub->detail),
                  "no output; clocks up for the microphone");
    } else {
        sub->avail = DIAG_AVAIL_UNAVAILABLE;
        copy_text(sub->detail, sizeof(sub->detail), "codec unavailable");
    }
}

static void collect_mic(diag_subsys_t *sub) {
    if (!mic_available()) {
        sub->avail = DIAG_AVAIL_UNAVAILABLE;
        copy_text(sub->detail, sizeof(sub->detail), "not initialized");
        return;
    }

    sub->avail = DIAG_AVAIL_OK;
    // A short human sentence already maintained by the driver ("running",
    // "no live measurements (N reads, M errors)"). It is formatted into this
    // struct's own buffer, not read from a shared static, so the copy is
    // bounded and cannot be torn by a concurrent reader.
    mic_status_text(sub->detail, sizeof(sub->detail));
}

static void collect_display(diag_subsys_t *sub) {
    if (display_get() != NULL) {
        sub->avail = DIAG_AVAIL_OK;
        copy_text(sub->detail, sizeof(sub->detail), "panel ready");
    } else {
        sub->avail = DIAG_AVAIL_UNAVAILABLE;
        copy_text(sub->detail, sizeof(sub->detail), "not initialized");
    }
}

static void collect_touch(diag_subsys_t *sub) {
    if (display_touch_available()) {
        sub->avail = DIAG_AVAIL_OK;
        copy_text(sub->detail, sizeof(sub->detail), "ready");
    } else {
        sub->avail = DIAG_AVAIL_UNAVAILABLE;
        copy_text(sub->detail, sizeof(sub->detail), "not initialized");
    }
}

static void collect_ota_subsys(diag_subsys_t *sub) {
    fw_diag_t diag;
    fw_boot_diag(&diag);

    if (diag.update_count != 0U && !diag.last_update_ok) {
        sub->avail = DIAG_AVAIL_DEGRADED;
        copy_text(sub->detail, sizeof(sub->detail),
                  ota_err_key((ota_err_t) diag.last_update_err));
        return;
    }

    sub->avail = DIAG_AVAIL_OK;
    copy_text(sub->detail, sizeof(sub->detail),
              diag.update_count == 0U ? "no update yet" : "last update accepted");
}

// The platform half of the snapshot: everything except the UI-owned power and
// care fields and the event count. This is the part that reads the subsystems,
// the PMU and the firmware partitions, so it is the blocking one and only
// diag_system_refresh() calls it, from the sensor task.
static void diag_system_collect(diag_snapshot_t *out) {
    if (out == NULL) {
        return;
    }

    memset(out, 0, sizeof(*out));

    /* ---------------------------------------------------------- device */

    copy_text(out->product, sizeof(out->product), FW_PRODUCT_NAME);
    copy_text(out->device, sizeof(out->device), FW_DEVICE_NAME);
    copy_text(out->project, sizeof(out->project), FW_PROJECT_NAME);
    copy_text(out->version, sizeof(out->version), FW_VERSION);
    copy_text(out->revision, sizeof(out->revision), FW_GIT_REV);
    copy_text(out->build, sizeof(out->build), FW_BUILD_TYPE);
    out->config_schema = FW_CONFIG_SCHEMA;

    const esp_app_desc_t *app = esp_app_get_description();
    if (app != NULL) {
        copy_text(out->idf, sizeof(out->idf), app->idf_ver);
        copy_text(out->build_date, sizeof(out->build_date), app->date);
        copy_text(out->build_time, sizeof(out->build_time), app->time);

        // First four bytes of the ELF hash, matching /api/firmware: enough to
        // tell two builds apart, and not a security claim.
        snprintf(out->elf_sha256, sizeof(out->elf_sha256), "%02x%02x%02x%02x",
                 app->app_elf_sha256[0], app->app_elf_sha256[1],
                 app->app_elf_sha256[2], app->app_elf_sha256[3]);

        out->have_secure_version = true;
        out->secure_version = app->secure_version;
    } else {
        // An app descriptor that is not there is reported as missing, not
        // silently as empty strings.
        copy_text(out->idf, sizeof(out->idf), "");
        copy_text(out->elf_sha256, sizeof(out->elf_sha256), "");
    }

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    copy_text(out->chip_model, sizeof(out->chip_model),
              chip_model_text(chip.model));
    out->have_chip_revision = true;
    out->chip_revision = chip.revision;
    out->have_chip_cores = true;
    out->chip_cores = chip.cores;

    uint32_t flash_bytes = 0;
    if (esp_flash_get_size(NULL, &flash_bytes) == ESP_OK && flash_bytes != 0U) {
        out->have_flash = true;
        out->flash_bytes = flash_bytes;
    }

    // PSRAM is reported through the heap capability API, which belongs to the
    // `heap` component and is therefore always available. The `esp_psram`
    // component's own header is NOT one of IDF's common component requirements,
    // so including it needs an extra dependency to answer the same two facts
    // this already answers:
    //
    //   * initialized  -> the allocator has a PSRAM region
    //   * total size   -> the size of that region
    //
    // With CONFIG_SPIRAM_USE_MALLOC (what this project sets) the region is the
    // whole chip, so the total is the PSRAM size. A board without PSRAM gets a
    // zero total, and a zero total is reported as "not initialized" and a null
    // size, never as a fabricated zero.
    const size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

    out->psram_initialized = psram_total != 0U;
    if (psram_total != 0U) {
        out->have_psram_size = true;
        out->psram_bytes = (uint32_t) psram_total;
    }

    /* --------------------------------------------------------- runtime */

    fw_boot_info_t boot;
    fw_boot_info(&boot);

    out->uptime_ms = (uint32_t) (esp_timer_get_time() / 1000);

    out->reset_reason = (uint8_t) esp_reset_reason();
    copy_text(out->reset_reason_text, sizeof(out->reset_reason_text),
              fw_boot_reset_key());

    fw_diag_t diag;
    fw_boot_diag(&diag);

    out->have_boot_count = true;
    out->boot_count = diag.boot_count;
    out->have_rollbacks = true;
    out->rollbacks = diag.rollback_count;
    copy_text(out->boot_confirm, sizeof(out->boot_confirm),
              fw_diag_boot_key((fw_diag_boot_t) boot.boot_confirm));

    out->pending_verify = boot.pending_verify;
    out->rollback_capable = boot.rollback_capable;
    out->rollback_possible = boot.rollback_possible;
    out->rolled_back = boot.rolled_back;

    copy_text(out->running_slot, sizeof(out->running_slot), boot.running_slot);

    const time_t now = time(NULL);
    if (now > DIAG_MIN_VALID_EPOCH) {
        struct tm utc;
        if (gmtime_r(&now, &utc) != NULL &&
            strftime(out->time_text, sizeof(out->time_text),
                     "%Y-%m-%dT%H:%M:%SZ", &utc) > 0U) {
            out->have_time = true;
        }
    }

    /* ---------------------------------------------------------- memory */

    out->have_heap = true;
    out->heap_free = (uint32_t) heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    out->heap_free_min =
            (uint32_t) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    out->heap_largest =
            (uint32_t) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    if (out->psram_initialized) {
        out->have_psram_heap = true;
        out->psram_free = (uint32_t) heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        out->psram_free_min =
                (uint32_t) heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    }

    // The task watchdog has no runtime getter, so it is reported from the
    // configuration that was actually built. That is a fact about the firmware
    // and it is stated as one.
#if defined(CONFIG_ESP_TASK_WDT_EN) && CONFIG_ESP_TASK_WDT_EN
    out->wdt_enabled = true;
    out->wdt_timeout_s = (uint32_t) CONFIG_ESP_TASK_WDT_TIMEOUT_S;
#if defined(CONFIG_ESP_TASK_WDT_PANIC)
    out->wdt_panic = true;
#endif
#else
    out->wdt_enabled = false;
#endif

    /* ------------------------------------------------------ subsystems */

    collect_sen66(&out->subsys[DIAG_SUB_SEN66]);
    collect_wifi(&out->subsys[DIAG_SUB_WIFI]);
    collect_mqtt(&out->subsys[DIAG_SUB_MQTT]);
    collect_rtc(&out->subsys[DIAG_SUB_RTC]);
    collect_pmu(&out->subsys[DIAG_SUB_PMU]);
    collect_audio(&out->subsys[DIAG_SUB_AUDIO]);
    collect_mic(&out->subsys[DIAG_SUB_MIC]);
    collect_display(&out->subsys[DIAG_SUB_DISPLAY]);
    collect_touch(&out->subsys[DIAG_SUB_TOUCH]);
    collect_ota_subsys(&out->subsys[DIAG_SUB_OTA]);

    /* ---------------------------------------------------------- OTA */

    ota_ctx_t ota;
    fw_ota_status(&ota);

    copy_text(out->ota_state, sizeof(out->ota_state),
              ota_state_key(ota.state));
    copy_text(out->ota_error, sizeof(out->ota_error),
              ota_err_key(ota.state == OTA_STATE_ERROR ? ota.last_error
                                                       : OTA_ERR_NONE));
    out->ota_busy = fw_ota_busy();
    out->ota_percent = (uint32_t) ota_state_percent(&ota);

    ota_session_t last;
    ota_state_report(&ota, &last);
    out->ota_have_last = last.total_bytes != 0U || last.state != OTA_STATE_IDLE;
    out->ota_last_ok = last.state == OTA_STATE_READY;
    if (last.version[0] != '\0') {
        copy_text(out->ota_last_version, sizeof(out->ota_last_version),
                  last.version);
    }
    if (last.state == OTA_STATE_ERROR) {
        copy_text(out->ota_last_error, sizeof(out->ota_last_error),
                  ota_err_key(last.last_error));
    }

    const esp_partition_t *target = fw_ota_target();
    if (target != NULL) {
        out->have_target_slot = true;
        copy_text(out->target_slot, sizeof(out->target_slot), target->label);
    }

    const uint32_t max_image = fw_ota_max_image();
    if (max_image != 0U) {
        out->have_max_image = true;
        out->max_image = max_image;
    }

    const uint32_t running_bytes = fw_ota_running_bytes();
    if (running_bytes != 0U) {
        out->have_running_bytes = true;
        out->running_bytes = running_bytes;
    }

    out->update_auth = fw_auth_required();

    /* The display and AMOLED care fields, the UI-owned power fields and the
     * event count are NOT collected here: the UI half is published by the LVGL
     * task and the events are read by diag_collect(). Leaving them zeroed is
     * what lets diag_collect() tell "the platform did not report this" from a
     * real value. */
}

/* ------------------------------------------------------------ caching ---
 *
 * The platform half is expensive and is collected on the sensor task; readers
 * (the LVGL timer, the HTTP server) only ever copy the cache. The two are
 * separate structs so a reader can never see a torn snapshot: the write side
 * builds the whole thing in a staging struct first and then swaps it in under a
 * short critical section.
 */

static diag_snapshot_t s_sys_cache;
static portMUX_TYPE s_sys_mux = portMUX_INITIALIZER_UNLOCKED;

// Written only by the sensor task (the single caller of diag_system_refresh()),
// so it needs no lock of its own; the copy into the cache is what is guarded.
static diag_snapshot_t s_sys_staging;

void diag_system_refresh(void) {
    diag_system_collect(&s_sys_staging);

    portENTER_CRITICAL(&s_sys_mux);
    s_sys_cache = s_sys_staging;
    portEXIT_CRITICAL(&s_sys_mux);
}

static ui_debug_snapshot_t s_ui_cache;
static bool s_ui_cache_have;
static portMUX_TYPE s_ui_mux = portMUX_INITIALIZER_UNLOCKED;

void diag_publish_ui_debug(const struct ui_debug_snapshot *ui) {
    portENTER_CRITICAL(&s_ui_mux);
    if (ui != NULL) {
        s_ui_cache = *ui;
        s_ui_cache_have = true;
    } else {
        s_ui_cache_have = false;
    }
    portEXIT_CRITICAL(&s_ui_mux);
}

void diag_collect(diag_snapshot_t *out) {
    if (out == NULL) {
        return;
    }

    // Bound the whole operation to two struct copies and a counter read: no
    // accessor, no I2C, no NVS, no allocation, and no lock held while the
    // caller formats or renders.
    portENTER_CRITICAL(&s_sys_mux);
    *out = s_sys_cache;
    portEXIT_CRITICAL(&s_sys_mux);

    ui_debug_snapshot_t ui;
    bool have_ui = false;

    portENTER_CRITICAL(&s_ui_mux);
    if (s_ui_cache_have) {
        ui = s_ui_cache;
        have_ui = true;
    }
    portEXIT_CRITICAL(&s_ui_mux);

    if (have_ui) {
        out->power_state = ui.power.state;
        out->configured_brightness = ui.power.brightness;
        out->on_battery = ui.power.on_battery;
        out->panel_sleep_issued = ui.power.panel_sleep_issued;

        out->care_enabled = ui.power.care_enabled;
        out->care_dim_percent = ui.power.dim_percent;
        out->care_x = ui.care.offset.x;
        out->care_y = ui.care.offset.y;
        out->care_shifts = ui.care.shifts;
        out->care_sleeps = ui.care.sleep_transitions;
        out->care_wakes = ui.care.wake_transitions;
        out->care_active_s = ui.care.active_s;
        out->care_dimmed_s = ui.care.dimmed_s;
        out->care_sleep_s = ui.care.sleep_s;
        out->care_brightness = ui.care.brightness;

        out->care_interval_s = ui.care_interval_s;
        out->have_screen_timeout = true;
        out->screen_timeout_s = ui.configured_timeout_s;
    }

    out->have_events = true;
    out->event_count = diag_event_count();
}
