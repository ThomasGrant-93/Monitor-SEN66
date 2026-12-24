#include "fw_ota.h"

#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "fw_diag.h"

static const char *TAG = "fw_ota";

// The chip the firmware is built for must be the chip every candidate is
// checked against, or the check silently passes everything.
#if defined(CONFIG_IDF_FIRMWARE_CHIP_ID) && \
        (CONFIG_IDF_FIRMWARE_CHIP_ID != FW_TARGET_CHIP_ID)
#error "FW_TARGET_CHIP_ID in fw_meta.h does not match the configured target chip"
#endif

// One sector per write: the flash wants whole sectors anyway and the buffer
// stays small enough to live on the HTTP server task's stack.
#define FW_OTA_CHUNK_BYTES 4096U

// Report progress (and update the shared state) every this many bytes. The
// status endpoint polls at 1 Hz, so this is more resolution than anyone can
// use, and it keeps the per-chunk work off the hot path.
#define FW_OTA_PROGRESS_STEP (64U * 1024U)

static ota_ctx_t s_ctx;
static SemaphoreHandle_t s_session;
static volatile bool s_cancel;

// The state machine context is written by the upload task that owns the
// session, and read from other tasks by fw_ota_status()/fw_ota_busy() (the
// HTTP status endpoint and the UI's system page). Those reads used to take a
// plain struct copy while a progress update could land inside it -- a data
// race that can produce a torn (state, detail) pair or a progress value from
// two different sessions.
//
// The guard is a short spinlock held ONLY around the (pure, O(1))
// state-machine calls and the snapshot copy. It is never held across a flash
// erase, a socket read, a log, a malloc or the JSON/formatting the caller does
// afterwards, because the read side must never wait for a 2 MB transfer to
// finish. There is no lock-order interaction: the session mutex is always
// taken first and given last, and this one is always innermost and held for
// microseconds.
static portMUX_TYPE s_ctx_mux = portMUX_INITIALIZER_UNLOCKED;

static void ctx_lock(void) {
    portENTER_CRITICAL(&s_ctx_mux);
}

static void ctx_unlock(void) {
    portEXIT_CRITICAL(&s_ctx_mux);
}

static const esp_partition_t *s_running;
static uint32_t s_running_bytes;
static fw_accept_policy_t s_policy;
static char s_running_slot[16] = "?";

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

static uint32_t now_ms(void) {
    return (uint32_t) (esp_timer_get_time() / 1000LL);
}

// Deferred reset, used only from fw_ota_reboot(): it must run on another task
// so the HTTP response is in flight before the device goes down.
static void reboot_task(void *arg) {
    (void) arg;
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static bool partition_read(void *ctx, uint32_t offset, void *dst, size_t len) {
    const esp_partition_t *part = (const esp_partition_t *) ctx;
    return esp_partition_read(part, offset, dst, len) == ESP_OK;
}

static ota_err_t map_image_err(fw_image_err_t err) {
    switch (err) {
    case FW_IMAGE_ERR_CHIP:
    case FW_IMAGE_ERR_FLASH_MODE:
        return OTA_ERR_TARGET;
    case FW_IMAGE_ERR_VERSION:
        return OTA_ERR_VERSION;
    case FW_IMAGE_ERR_PROJECT:
        return OTA_ERR_PROJECT;
    case FW_IMAGE_ERR_NO_HASH:
        return OTA_ERR_INTEGRITY;
    case FW_IMAGE_ERR_SIZE:
        return OTA_ERR_SIZE;
    default:
        return OTA_ERR_IMAGE;
    }
}

// One compact diagnostics write per finished session. Never during progress:
// each of these costs an NVS erase, and the progress has a status endpoint.
static void diag_record(bool ok, ota_err_t err, const char *version,
                        const char *from) {
    fw_diag_t d;

    if (fw_diag_load(&d) != ESP_OK) {
        fw_diag_defaults(&d, FW_VERSION, s_running_slot);
    }

    d.last_update_ok = ok ? 1U : 0U;
    d.last_update_err = (uint8_t) err;

    if (ok) {
        d.update_count = (uint16_t) (d.update_count + 1U);
    }

    if (version != NULL && version[0] != '\0') {
        copy_text(d.last_update_version, sizeof(d.last_update_version), version);
    }
    if (from != NULL && from[0] != '\0') {
        copy_text(d.last_update_from, sizeof(d.last_update_from), from);
    }

    fw_diag_save(&d);
}

esp_err_t fw_ota_init(void) {
    ctx_lock();
    ota_state_init(&s_ctx);
    ctx_unlock();

    if (s_session == NULL) {
        s_session = xSemaphoreCreateMutex();
        if (s_session == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    s_running = esp_ota_get_running_partition();
    if (s_running != NULL) {
        copy_text(s_running_slot, sizeof(s_running_slot), s_running->label);
    }

    // Start from the constants and then trust the running image over them: a
    // fork that renames the project, or another board, keeps working because
    // both sides of the comparison come from the same source.
    s_policy = fw_accept_policy_default();

    if (s_running != NULL) {
        fw_image_t img;
        uint32_t body = 0U;
        uint32_t total = 0U;

        const fw_image_err_t err =
                fw_image_measure(partition_read, (void *) s_running,
                                 s_running->size, &img, &body, &total);
        if (err == FW_IMAGE_OK) {
            s_running_bytes = total;
            s_policy.expected_chip = img.chip_id;

            // Only comparable when both images declare a mode, which
            // fw_image_accept() checks before using it.
            s_policy.expected_flash_mode = img.desc.spi_flash_mode;

            if (img.desc.project[0] != '\0') {
                copy_text(s_policy.expected_project,
                          sizeof(s_policy.expected_project), img.desc.project);
            }

            ESP_LOGI(TAG,
                     "Running image: %s, %lu of %lu bytes, version %s, chip 0x%04x",
                     s_running_slot, (unsigned long) total,
                     (unsigned long) s_running->size, img.desc.version,
                     (unsigned) img.chip_id);
        } else {
            ESP_LOGW(TAG,
                     "Unable to read back the running image (%s); the candidate "
                     "is checked against the configured target instead",
                     fw_image_err_key(err));
        }
    }

    return ESP_OK;
}

const esp_partition_t *fw_ota_target(void) {
    return esp_ota_get_next_update_partition(NULL);
}

uint32_t fw_ota_max_image(void) {
    const esp_partition_t *target = fw_ota_target();
    return target != NULL ? target->size : 0U;
}

uint32_t fw_ota_running_bytes(void) {
    return s_running_bytes;
}

const char *fw_ota_running_slot(void) {
    return s_running_slot;
}

void fw_ota_status(ota_ctx_t *out) {
    if (out == NULL) {
        return;
    }

    // A bounded snapshot copy inside the short critical section: the caller
    // formats a consistent record, and the upload task is never delayed by
    // more than the copy itself.
    ctx_lock();
    *out = s_ctx;
    ctx_unlock();
}

bool fw_ota_busy(void) {
    ctx_lock();
    const bool busy = ota_state_busy(&s_ctx);
    ctx_unlock();

    return busy;
}

void fw_ota_request_cancel(void) {
    // A single byte store, polled by the streaming loop: the worst case is one
    // more chunk written before the abort. It is a request, not a kill; only
    // the session itself stops its own flash write, so the handle is never
    // used after it was aborted.
    s_cancel = true;
}

// Shared tail of every failure path, so an abort can never be forgotten.
// The detail is attached BEFORE the failure: ota_state_fail() freezes the
// session into `last`, and that copy is what the status endpoint reports.
static esp_err_t fail_session(esp_ota_handle_t handle, ota_err_t err,
                              const char *detail, const char *version,
                              esp_err_t result) {
    if (handle != 0) {
        esp_ota_abort(handle);
    }

    if (detail != NULL) {
        ctx_lock();
        ota_state_detail(&s_ctx, detail);
        ctx_unlock();
    }

    ctx_lock();
    ota_state_fail(&s_ctx, err, now_ms());
    ctx_unlock();
    diag_record(false, err, version, FW_VERSION);

    return result;
}

esp_err_t fw_ota_receive(const fw_ota_source_t *source) {
    if (source == NULL || source->read == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_session == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    // One session at a time, decided here and not by the HTTP layer: a second
    // upload is refused immediately instead of racing for the same slot.
    if (xSemaphoreTake(s_session, 0) != pdTRUE) {
        ctx_lock();
        ota_state_fail(&s_ctx, OTA_ERR_BUSY, now_ms());
        ctx_unlock();
        ESP_LOGW(TAG, "Refused a second update session: one is already running");
        return ESP_ERR_INVALID_STATE;
    }

    s_cancel = false;

    const uint32_t declared = source->total_bytes;
    const esp_partition_t *target = fw_ota_target();
    const uint32_t capacity = target != NULL ? target->size : 0U;

    ESP_LOGI(TAG, "Update requested: %lu bytes for slot %s",
             (unsigned long) declared,
             target != NULL ? target->label : "(none)");

    ctx_lock();
    ota_state_begin(&s_ctx, declared, target != NULL ? target->label : "",
                    now_ms());
    ctx_unlock();

    if (target == NULL) {
        xSemaphoreGive(s_session);
        return fail_session(0, OTA_ERR_NO_SLOT, NULL, "", ESP_ERR_NOT_FOUND);
    }

    // Size first, and before anything is erased. A file that cannot fit, or a
    // request with no declared length at all, is refused without touching the
    // slot the device would fall back to.
    if (declared == 0U || declared > capacity) {
        ESP_LOGE(TAG, "Refused %lu bytes for a %lu byte slot",
                 (unsigned long) declared, (unsigned long) capacity);
        xSemaphoreGive(s_session);
        return fail_session(0, OTA_ERR_SIZE, "slot_capacity", "", ESP_ERR_INVALID_SIZE);
    }

    // 1. Pull the head, which is all the metadata that has to be checked
    //    before committing to an erase.
    uint8_t head[FW_IMAGE_MIN_HEAD_BYTES];
    size_t head_len = 0U;

    while (head_len < sizeof(head)) {
        size_t got = 0U;
        const esp_err_t read_err = source->read(source->ctx, head + head_len,
                                                sizeof(head) - head_len, &got);

        if (s_cancel) {
            const esp_err_t result =
                    fail_session(0, OTA_ERR_CANCELED, "", "", ESP_ERR_INVALID_STATE);
            xSemaphoreGive(s_session);
            return result;
        }

        if (read_err != ESP_OK) {
            const esp_err_t result = fail_session(
                    0,
                    read_err == ESP_ERR_TIMEOUT ? OTA_ERR_WRITE_TIMEOUT
                                                : OTA_ERR_DISCONNECTED,
                    NULL, "", read_err);
            xSemaphoreGive(s_session);
            return result;
        }

        if (got == 0U) {
            ESP_LOGE(TAG, "The upload ended before the image header");
            const esp_err_t result =
                    fail_session(0, OTA_ERR_IMAGE, "too_short", "", ESP_ERR_INVALID_SIZE);
            xSemaphoreGive(s_session);
            return result;
        }

        head_len += got;
    }

    ctx_lock();
    ota_state_head_ready(&s_ctx);
    ctx_unlock();

    fw_image_t img;
    fw_image_err_t image_err = fw_image_parse(head, sizeof(head), &img);

    if (image_err == FW_IMAGE_OK) {
        image_err = fw_image_accept(&img, &s_policy);
    }

    if (image_err != FW_IMAGE_OK) {
        const ota_err_t ota_err = map_image_err(image_err);
        ESP_LOGE(TAG, "Rejected before erasing anything: %s (%s)",
                 fw_image_err_key(image_err), fw_image_err_text(image_err));

        const esp_err_t result =
                fail_session(0, ota_err, fw_image_err_key(image_err),
                             img.has_desc ? img.desc.version : "", ESP_ERR_INVALID_ARG);
        xSemaphoreGive(s_session);
        return result;
    }

    ESP_LOGI(TAG, "Candidate accepted: %s %s", img.desc.project, img.desc.version);

    ctx_lock();
    ota_state_metadata_ok(&s_ctx, img.desc.version, img.desc.project);
    ctx_unlock();

    // 2. From here on the inactive slot is written. The running one is never
    //    touched: esp_ota_begin() refuses the partition being executed.
    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(target, declared, &handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin(%s) failed: %s", target->label,
                 esp_err_to_name(err));
        esp_err_t result = fail_session(0, OTA_ERR_FLASH,
                                        esp_err_to_name(err), img.desc.version,
                                        err);
        xSemaphoreGive(s_session);
        return result;
    }

    // The head is already in hand: it is the first thing written.
    err = esp_ota_write(handle, head, sizeof(head));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_write failed at the header: %s",
                 esp_err_to_name(err));
        const esp_err_t result =
                fail_session(handle, OTA_ERR_FLASH, esp_err_to_name(err),
                             img.desc.version, err);
        xSemaphoreGive(s_session);
        return result;
    }

    uint32_t written = (uint32_t) sizeof(head);
    uint32_t next_progress = written + FW_OTA_PROGRESS_STEP;

    uint8_t *chunk = malloc(FW_OTA_CHUNK_BYTES);
    if (chunk == NULL) {
        const esp_err_t result = fail_session(handle, OTA_ERR_FLASH, "no_memory",
                                              img.desc.version, ESP_ERR_NO_MEM);
        xSemaphoreGive(s_session);
        return result;
    }

    while (written < declared) {
        const uint32_t left = declared - written;
        const size_t want =
                left < FW_OTA_CHUNK_BYTES ? (size_t) left : FW_OTA_CHUNK_BYTES;
        size_t got = 0U;

        const esp_err_t read_err = source->read(source->ctx, chunk, want, &got);

        if (s_cancel) {
            ESP_LOGW(TAG, "Update cancelled at %lu of %lu bytes",
                     (unsigned long) written, (unsigned long) declared);
            free(chunk);
            const esp_err_t result =
                    fail_session(handle, OTA_ERR_CANCELED, "", img.desc.version,
                                 ESP_ERR_INVALID_STATE);
            xSemaphoreGive(s_session);
            return result;
        }

        if (read_err != ESP_OK) {
            ESP_LOGW(TAG, "The upload stopped at %lu of %lu bytes",
                     (unsigned long) written, (unsigned long) declared);
            free(chunk);
            const esp_err_t result = fail_session(
                    handle,
                    read_err == ESP_ERR_TIMEOUT ? OTA_ERR_WRITE_TIMEOUT
                                                : OTA_ERR_DISCONNECTED,
                    NULL, img.desc.version, read_err);
            xSemaphoreGive(s_session);
            return result;
        }

        if (got == 0U) {
            ESP_LOGW(TAG, "The upload ended early at %lu of %lu bytes",
                     (unsigned long) written, (unsigned long) declared);
            free(chunk);
            const esp_err_t result =
                    fail_session(handle, OTA_ERR_IMAGE, "truncated",
                                 img.desc.version, ESP_ERR_INVALID_SIZE);
            xSemaphoreGive(s_session);
            return result;
        }

        err = esp_ota_write(handle, chunk, got);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed at %lu bytes: %s",
                     (unsigned long) written, esp_err_to_name(err));
            free(chunk);
            const esp_err_t result =
                    fail_session(handle, OTA_ERR_FLASH, esp_err_to_name(err),
                                 img.desc.version, err);
            xSemaphoreGive(s_session);
            return result;
        }

        written += (uint32_t) got;

        if (written >= next_progress) {
            next_progress = written + FW_OTA_PROGRESS_STEP;
            ctx_lock();
            ota_state_progress(&s_ctx, written);
            ctx_unlock();
            if (source->progress != NULL) {
                source->progress(source->ctx, written, declared);
            }
        }
    }

    free(chunk);

    // 3. Structural check on what actually landed, before the digest check
    //    that esp_ota_end() performs. A truncated or padded file is rejected
    //    here, with a message that says what happened.
    {
        fw_image_t flashed;
        uint32_t body = 0U;
        uint32_t total = 0U;
        const fw_image_err_t measured =
                fw_image_measure(partition_read, (void *) target, capacity,
                                 &flashed, &body, &total);

        if (measured != FW_IMAGE_OK || total != declared) {
            ESP_LOGE(TAG, "The written image is not the one that was sent "
                          "(%s, %lu of %lu bytes)",
                     fw_image_err_key(measured), (unsigned long) total,
                     (unsigned long) declared);
            const esp_err_t result =
                    fail_session(handle,
                                 measured == FW_IMAGE_OK ? OTA_ERR_IMAGE
                                                         : map_image_err(measured),
                                 measured == FW_IMAGE_OK ? "size_mismatch"
                                                         : fw_image_err_key(measured),
                                 img.desc.version, ESP_ERR_INVALID_SIZE);
            xSemaphoreGive(s_session);
            return result;
        }
    }

    ctx_lock();
    const bool to_finalizing = ota_state_transition(&s_ctx, OTA_STATE_FINALIZING);
    ctx_unlock();

    if (!to_finalizing) {
        const esp_err_t result =
                fail_session(handle, OTA_ERR_FINALIZE, "bad_state",
                             img.desc.version, ESP_ERR_INVALID_STATE);
        xSemaphoreGive(s_session);
        return result;
    }

    // esp_ota_end() verifies the image: segment table, checksums and the
    // SHA-256 the build appends. This is the INTEGRITY check. It is not an
    // authenticity check, because Secure Boot is not enabled in this project.
    err = esp_ota_end(handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "The image did not pass verification: %s",
                 esp_err_to_name(err));
        const esp_err_t result =
                fail_session(0, OTA_ERR_INTEGRITY, esp_err_to_name(err),
                             img.desc.version, err);
        xSemaphoreGive(s_session);
        return result;
    }

    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Unable to select %s for the next boot: %s", target->label,
                 esp_err_to_name(err));
        const esp_err_t result =
                fail_session(0, OTA_ERR_FINALIZE, esp_err_to_name(err),
                             img.desc.version, err);
        xSemaphoreGive(s_session);
        return result;
    }

    ctx_lock();
    ota_state_progress(&s_ctx, declared);
    ota_state_finalized(&s_ctx, now_ms());
    ctx_unlock();

    diag_record(true, OTA_ERR_NONE, img.desc.version, FW_VERSION);

    ESP_LOGW(TAG,
             "%s %s installed in %s; it boots in PENDING_VERIFY and must "
             "confirm itself before the bootloader accepts it",
             img.desc.project, img.desc.version, target->label);

    xSemaphoreGive(s_session);
    return ESP_OK;
}

esp_err_t fw_ota_reboot(void) {
    ctx_lock();
    const bool can_reboot = ota_state_reboot(&s_ctx);
    ctx_unlock();

    if (!can_reboot) {
        ESP_LOGW(TAG, "Refusing to reboot: no finalized update");
        return ESP_ERR_INVALID_STATE;
    }

    // Nothing is writing to flash at this point: the image was finalized and
    // esp_ota_set_boot_partition() already returned.
    if (xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL) != pdPASS) {
        esp_restart();
    }

    return ESP_OK;
}
