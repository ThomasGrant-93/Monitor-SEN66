#include "fw_boot.h"

#include <string.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "diag.h"
#include "fw_meta.h"

static const char *TAG = "fw_boot";

#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
#define FW_ROLLBACK_ENABLED 1
#else
// Without the bootloader option there is nothing to confirm: the image is
// accepted as soon as it boots, exactly as it was before this module existed.
#define FW_ROLLBACK_ENABLED 0
#endif

static boot_state_t s_state;
static fw_boot_info_t s_info;
static fw_diag_t s_diag;
static SemaphoreHandle_t s_lock;
static int64_t s_start_us;
static bool s_concluded;

static void copy_text(char *dst, size_t len, const char *src) {
    if (len == 0U) {
        return;
    }

    if (src == NULL) {
        dst[0] = '\0';
        return;
    }

    size_t i = 0U;
    for (; i + 1U < len && src[i] != '\0'; i++) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

static uint16_t sat_inc(uint16_t value) {
    return value == UINT16_MAX ? value : (uint16_t) (value + 1U);
}

static const char *reset_reason_key(void) {
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "power on";
    case ESP_RST_EXT:       return "external reset";
    case ESP_RST_SW:        return "software reset";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_SDIO:      return "sdio";
    default:                return "unknown";
    }
}

const char *fw_boot_reset_key(void) {
    return reset_reason_key();
}

static void update_elapsed(void) {
    const int64_t elapsed_us = esp_timer_get_time() - s_start_us;
    s_state.elapsed_ms = elapsed_us > 0
                             ? (uint32_t) (elapsed_us / 1000LL)
                             : 0U;
}

void fw_boot_begin(void) {
    s_start_us = esp_timer_get_time();
    boot_state_init(&s_state);

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }

    memset(&s_info, 0, sizeof(s_info));
    s_info.rollback_capable = FW_ROLLBACK_ENABLED ? true : false;
    s_info.reset_reason = (uint8_t) esp_reset_reason();
    s_info.first_bad = "unknown";

    // Idempotent, and the same call settings.c makes: whoever gets there first
    // initializes it. It does NOT erase on error, matching the existing policy.
    const esp_err_t nvs_err = nvs_flash_init();
    boot_state_set(&s_state, BOOT_COMPONENT_NVS,
                   nvs_err == ESP_OK ? BOOT_RESULT_PASSED : BOOT_RESULT_FAILED);

    if (nvs_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS is not usable: %s", esp_err_to_name(nvs_err));
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running != NULL) {
        copy_text(s_info.running_slot, sizeof(s_info.running_slot),
                  running->label);
    }

    // PENDING_VERIFY is set by the bootloader for an image that has just been
    // installed and has not confirmed itself yet.
    esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
    if (running != NULL && esp_ota_get_state_partition(running, &state) == ESP_OK) {
        s_info.pending_verify = state == ESP_OTA_IMG_PENDING_VERIFY;
    }

#if FW_ROLLBACK_ENABLED
    s_info.rollback_possible = esp_ota_check_rollback_is_possible();
#else
    s_info.rollback_possible = false;
#endif

    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    if (invalid != NULL) {
        copy_text(s_info.previous_slot, sizeof(s_info.previous_slot),
                  invalid->label);
    }

    // Diagnostics: one write per boot. The previous record is what makes a
    // rollback detectable without asking the bootloader: the image that went
    // pending is the one whose slot is not this one.
    const bool have = fw_diag_load(&s_diag) == ESP_OK;

    if (!have) {
        fw_diag_defaults(&s_diag, FW_VERSION, s_info.running_slot);
        s_diag.boot_count = 0U;
        s_diag.previous_boot_confirm = FW_DIAG_BOOT_UNKNOWN;
    }

    const fw_diag_boot_t previous_confirm =
            have ? (fw_diag_boot_t) s_diag.boot_confirm : FW_DIAG_BOOT_UNKNOWN;
    const bool other_slot = have && s_diag.running_slot[0] != '\0' &&
                            strcmp(s_diag.running_slot, s_info.running_slot) != 0;

    s_info.rolled_back = other_slot && previous_confirm == FW_DIAG_BOOT_PENDING;

    s_diag.boot_count = sat_inc(s_diag.boot_count);
    s_diag.previous_boot_confirm = (uint8_t) previous_confirm;
    s_diag.last_reset_reason = s_info.reset_reason;

    if (s_info.rolled_back) {
        s_diag.rollback_count = sat_inc(s_diag.rollback_count);
    }

    if (invalid != NULL) {
        copy_text(s_diag.last_invalid_slot, sizeof(s_diag.last_invalid_slot),
                  invalid->label);
    }

    copy_text(s_diag.running_version, sizeof(s_diag.running_version), FW_VERSION);
    copy_text(s_diag.running_slot, sizeof(s_diag.running_slot),
              s_info.running_slot);

    s_info.boot_confirm = s_info.pending_verify ? FW_DIAG_BOOT_PENDING
                                                : FW_DIAG_BOOT_CONFIRMED;
    s_diag.boot_confirm = s_info.boot_confirm;

    fw_diag_save(&s_diag);

    ESP_LOGI(TAG,
             "%s v%s (%s, %s, config schema %u) running from %s; boot #%u, %s",
             FW_PRODUCT_NAME, FW_VERSION, FW_GIT_REV, FW_BUILD_TYPE,
             (unsigned) FW_CONFIG_SCHEMA, s_info.running_slot,
             (unsigned) s_diag.boot_count, reset_reason_key());

    if (s_info.rolled_back) {
        ESP_LOGW(TAG, "%s was abandoned and %s is running again: %u rollback(s)",
                 s_info.previous_slot, s_info.running_slot,
                 (unsigned) s_diag.rollback_count);
    }

    if (s_info.pending_verify) {
        ESP_LOGW(TAG,
                 "%s is PENDING_VERIFY: it stays unconfirmed until every "
                 "mandatory check passes (deadline %u ms)%s",
                 s_info.running_slot, (unsigned) BOOT_CONFIRM_DEADLINE_MS,
                 s_info.rollback_capable
                         ? ""
                         : ", and rollback is not enabled in this build");
    }
}

void fw_boot_note(boot_component_t component, bool ok) {
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }

    boot_state_set(&s_state, component,
                   ok ? BOOT_RESULT_PASSED : BOOT_RESULT_FAILED);

    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

boot_verdict_t fw_boot_verdict(void) {
    boot_component_t first_bad = BOOT_COMPONENT_COUNT;
    boot_verdict_t verdict;

    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }

    update_elapsed();
    verdict = boot_policy_evaluate(&s_state, &first_bad);
    s_info.first_bad = boot_component_key(first_bad);
    s_info.verdict = verdict;

    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }

    return verdict;
}

void fw_boot_conclude(void) {
    if (s_concluded || !s_info.pending_verify) {
        return;
    }

    const boot_verdict_t verdict = fw_boot_verdict();

    if (verdict == BOOT_VERDICT_WAIT) {
        return;
    }

    s_concluded = true;

    if (verdict == BOOT_VERDICT_CONFIRM) {
#if FW_ROLLBACK_ENABLED
        const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Unable to confirm %s: %s", s_info.running_slot,
                     esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "All mandatory checks passed: %s is confirmed",
                     s_info.running_slot);
        }
#else
        ESP_LOGI(TAG, "All mandatory checks passed (rollback is not enabled)");
#endif

        s_info.confirmed = true;
        s_info.boot_confirm = FW_DIAG_BOOT_CONFIRMED;
        s_diag.boot_confirm = FW_DIAG_BOOT_CONFIRMED;
        fw_diag_save(&s_diag);
        diag_record(DIAG_CODE_BOOT_CONFIRMED, DIAG_SEV_INFO, false, 0);
        return;
    }

    if (verdict == BOOT_VERDICT_FAILED) {
        ESP_LOGE(TAG, "Mandatory check failed: %s", s_info.first_bad);

        s_info.boot_confirm = FW_DIAG_BOOT_FAILED;
        s_diag.boot_confirm = FW_DIAG_BOOT_FAILED;
        fw_diag_save(&s_diag);
        // Recorded before the rollback below, which does not return.
        diag_record(DIAG_CODE_BOOT_FAILED, DIAG_SEV_ERROR, false, 0);

#if FW_ROLLBACK_ENABLED
        if (s_info.rollback_possible) {
            // Do not leave a broken image running until somebody resets the
            // device: ask the bootloader to go back now. This does not return
            // when it succeeds.
            ESP_LOGE(TAG, "Rolling back to the previous firmware now");
            esp_ota_mark_app_invalid_rollback_and_reboot();
            ESP_LOGE(TAG, "Rollback failed; %s stays pending and the next "
                          "reset will abandon it", s_info.running_slot);
        } else {
            ESP_LOGE(TAG, "No rollback is possible; %s stays pending",
                     s_info.running_slot);
        }
#else
        ESP_LOGE(TAG, "%s stays pending (rollback is not enabled in this build)",
                 s_info.running_slot);
#endif
        return;
    }

    // Expired: the checks never finished. Not a reason to reboot, and not a
    // reason to confirm either: the image stays pending, and the next reset
    // makes the bootloader take the device back to the previous one.
    ESP_LOGE(TAG, "Startup did not finish inside %u ms; %s stays pending",
             (unsigned) BOOT_CONFIRM_DEADLINE_MS, s_info.running_slot);

    s_info.boot_confirm = FW_DIAG_BOOT_EXPIRED;
    s_diag.boot_confirm = FW_DIAG_BOOT_EXPIRED;
    fw_diag_save(&s_diag);
    diag_record(DIAG_CODE_BOOT_EXPIRED, DIAG_SEV_ERROR, false, 0);
}

void fw_boot_info(fw_boot_info_t *out) {
    if (out == NULL) {
        return;
    }

    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }

    *out = s_info;

    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

void fw_boot_diag(fw_diag_t *out) {
    if (out != NULL) {
        *out = s_diag;
    }
}
