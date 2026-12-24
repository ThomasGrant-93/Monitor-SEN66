#include "fw_diag.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "fw_diag";

#define FW_DIAG_NS  "sen66"
#define FW_DIAG_KEY "diag"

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

void fw_diag_defaults(fw_diag_t *out, const char *version, const char *slot) {
    if (out == NULL) {
        return;
    }

    memset(out, 0, sizeof(*out));
    out->magic = FW_DIAG_MAGIC;
    out->schema = FW_DIAG_SCHEMA;
    out->boot_confirm = FW_DIAG_BOOT_UNKNOWN;
    out->previous_boot_confirm = FW_DIAG_BOOT_UNKNOWN;
    out->last_update_err = 0U; // OTA_ERR_NONE

    copy_text(out->running_version, sizeof(out->running_version), version);
    copy_text(out->running_slot, sizeof(out->running_slot), slot);
}

esp_err_t fw_diag_load(fw_diag_t *out) {
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;

    esp_err_t err = nvs_open(FW_DIAG_NS, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        return err;
    }

    fw_diag_t tmp;
    size_t len = sizeof(tmp);

    err = nvs_get_blob(handle, FW_DIAG_KEY, &tmp, &len);
    nvs_close(handle);

    if (err != ESP_OK) {
        return err;
    }

    // A shorter record is a previous schema: keep the part that is still
    // meaningful and let the caller fill the rest. A longer one is trimmed.
    if (len < sizeof(uint32_t) * 2U) {
        ESP_LOGW(TAG, "Diagnostic record too small (%zu bytes); ignoring", len);
        return ESP_ERR_INVALID_SIZE;
    }

    if (tmp.magic != FW_DIAG_MAGIC || tmp.schema != FW_DIAG_SCHEMA) {
        ESP_LOGW(TAG, "Diagnostic record is from another version; ignoring");
        return ESP_ERR_INVALID_VERSION;
    }

    if (len > sizeof(tmp)) {
        len = sizeof(tmp);
    }

    *out = tmp;
    return ESP_OK;
}

esp_err_t fw_diag_save(const fw_diag_t *in) {
    if (in == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    fw_diag_t tmp = *in;
    tmp.magic = FW_DIAG_MAGIC;
    tmp.schema = FW_DIAG_SCHEMA;

    nvs_handle_t handle;

    esp_err_t err = nvs_open(FW_DIAG_NS, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Unable to open NVS for diagnostics: %s",
                 esp_err_to_name(err));
        return err;
    }

    err = nvs_set_blob(handle, FW_DIAG_KEY, &tmp, sizeof(tmp));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Unable to save diagnostics: %s", esp_err_to_name(err));
    }

    return err;
}

const char *fw_diag_boot_key(fw_diag_boot_t value) {
    switch (value) {
    case FW_DIAG_BOOT_UNKNOWN:     return "unknown";
    case FW_DIAG_BOOT_PENDING:     return "pending";
    case FW_DIAG_BOOT_CONFIRMED:   return "confirmed";
    case FW_DIAG_BOOT_FAILED:      return "failed";
    case FW_DIAG_BOOT_EXPIRED:     return "expired";
    case FW_DIAG_BOOT_ROLLED_BACK: return "rolled_back";
    default:                       return "unknown";
    }
}
