#include "fw_auth.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "fw_auth";

#define FW_AUTH_NS  "sen66"
#define FW_AUTH_KEY "otapw"

static char s_token[FW_AUTH_TOKEN_MAX + 1];

// Printable ASCII without whitespace: the token travels in the X-OTA-Token
// header, and only characters that survive header transport unchanged can be
// compared against it without ambiguity. Query-string authentication is
// deliberately not supported, so no URL encoding is involved either.
static bool token_valid(const char *token, size_t *len) {
    if (token == NULL) {
        return false;
    }

    const size_t n = strlen(token);
    if (n < FW_AUTH_TOKEN_MIN || n > FW_AUTH_TOKEN_MAX) {
        return false;
    }

    for (size_t i = 0U; i < n; i++) {
        const unsigned char c = (unsigned char) token[i];
        if (c < 0x21U || c > 0x7EU) {
            return false;
        }
    }

    if (len != NULL) {
        *len = n;
    }

    return true;
}

esp_err_t fw_auth_load(void) {
    s_token[0] = '\0';

    nvs_handle_t handle;
    esp_err_t err = nvs_open(FW_AUTH_NS, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No upload token stored; the panel keeps its open default");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Unable to open NVS for the upload token: %s",
                 esp_err_to_name(err));
        return err;
    }

    size_t len = sizeof(s_token);
    err = nvs_get_str(handle, FW_AUTH_KEY, s_token, &len);
    nvs_close(handle);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No upload token stored; the panel keeps its open default");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Unable to read the upload token: %s", esp_err_to_name(err));
        s_token[0] = '\0';
        return err;
    }

    if (!token_valid(s_token, NULL)) {
        ESP_LOGW(TAG, "Stored upload token is not usable; ignoring it");
        s_token[0] = '\0';
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGW(TAG, "Upload token is set: every write request must carry it");

    return ESP_OK;
}

bool fw_auth_required(void) {
    return s_token[0] != '\0';
}

esp_err_t fw_auth_set(const char *token) {
    // An empty value is the way to remove the guard.
    if (token == NULL || token[0] == '\0') {
        nvs_handle_t handle;
        esp_err_t err = nvs_open(FW_AUTH_NS, NVS_READWRITE, &handle);
        if (err != ESP_OK) {
            return err;
        }

        err = nvs_erase_key(handle, FW_AUTH_KEY);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
            nvs_close(handle);
            return err;
        }

        err = nvs_commit(handle);
        nvs_close(handle);

        s_token[0] = '\0';
        ESP_LOGW(TAG, "Upload token cleared: the panel is open again");

        return err;
    }

    if (!token_valid(token, NULL)) {
        ESP_LOGW(TAG, "Rejected upload token: %u to %u printable characters, no spaces",
                 (unsigned) FW_AUTH_TOKEN_MIN, (unsigned) FW_AUTH_TOKEN_MAX);
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(FW_AUTH_NS, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(handle, FW_AUTH_KEY, token);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err == ESP_OK) {
        strlcpy(s_token, token, sizeof(s_token));
        ESP_LOGW(TAG, "Upload token stored: write requests now require it");
    }

    return err;
}

bool fw_auth_verify(const char *token) {
    if (!fw_auth_required()) {
        return true; // no guard configured
    }

    if (token == NULL) {
        return false;
    }

    // Not constant time in the cryptographic sense; it does avoid stopping at
    // the first difference and leaking the length through timing.
    const size_t want = strlen(s_token);
    const size_t got = strlen(token);
    unsigned char diff = (unsigned char) (want ^ got);

    for (size_t i = 0U; i < FW_AUTH_TOKEN_MAX; i++) {
        const unsigned char a = (i < want) ? (unsigned char) s_token[i] : 0U;
        const unsigned char b = (i < got) ? (unsigned char) token[i] : 0U;
        diff = (unsigned char) (diff | (a ^ b));
    }

    return diff == 0U;
}
