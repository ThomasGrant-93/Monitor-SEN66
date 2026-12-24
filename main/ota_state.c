#include "ota_state.h"

#include <string.h>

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

// The whole transition graph. Everything else is refused, including the moves
// that would be convenient but hide a bug (IDLE -> WRITING, READY -> WRITING,
// ERROR -> READY, anything -> REBOOTING except from READY).
static bool allowed(ota_state_t from, ota_state_t to) {
    switch (from) {
    case OTA_STATE_IDLE:
        return to == OTA_STATE_RECEIVING;
    case OTA_STATE_RECEIVING:
        return to == OTA_STATE_VALIDATING;
    case OTA_STATE_VALIDATING:
        return to == OTA_STATE_WRITING;
    case OTA_STATE_WRITING:
        return to == OTA_STATE_FINALIZING;
    case OTA_STATE_FINALIZING:
        return to == OTA_STATE_READY;
    case OTA_STATE_READY:
        return to == OTA_STATE_REBOOTING;
    case OTA_STATE_ERROR:
        return to == OTA_STATE_IDLE;
    case OTA_STATE_REBOOTING:
    default:
        return false;
    }
}

const char *ota_err_key(ota_err_t err) {
    switch (err) {
    case OTA_ERR_NONE:          return "none";
    case OTA_ERR_BUSY:          return "busy";
    case OTA_ERR_SIZE:          return "bad_size";
    case OTA_ERR_IMAGE:         return "invalid_image";
    case OTA_ERR_TARGET:        return "wrong_target";
    case OTA_ERR_VERSION:       return "no_version";
    case OTA_ERR_PROJECT:       return "wrong_product";
    case OTA_ERR_INTEGRITY:     return "integrity_failed";
    case OTA_ERR_FLASH:         return "flash_write_failed";
    case OTA_ERR_DISCONNECTED:  return "client_disconnected";
    case OTA_ERR_CANCELED:      return "canceled";
    case OTA_ERR_NO_SLOT:       return "no_ota_slot";
    case OTA_ERR_FINALIZE:      return "finalize_failed";
    case OTA_ERR_WRITE_TIMEOUT: return "write_timeout";
    default:                    return "unknown";
    }
}

const char *ota_err_text(ota_err_t err) {
    switch (err) {
    case OTA_ERR_NONE:
        return "no error";
    case OTA_ERR_BUSY:
        return "another update is already in progress";
    case OTA_ERR_SIZE:
        return "the file size is not valid for the application slot";
    case OTA_ERR_IMAGE:
        return "the file is not a valid firmware image";
    case OTA_ERR_TARGET:
        return "the image was built for different hardware";
    case OTA_ERR_VERSION:
        return "the image does not declare a usable version";
    case OTA_ERR_PROJECT:
        return "the image belongs to a different project";
    case OTA_ERR_INTEGRITY:
        return "the image did not pass its checksum verification";
    case OTA_ERR_FLASH:
        return "writing to the flash failed";
    case OTA_ERR_DISCONNECTED:
        return "the connection was closed before the file was complete";
    case OTA_ERR_CANCELED:
        return "the update was cancelled";
    case OTA_ERR_NO_SLOT:
        return "there is no free application slot";
    case OTA_ERR_FINALIZE:
        return "the image could not be finalized";
    case OTA_ERR_WRITE_TIMEOUT:
        return "the upload stalled and was given up";
    default:
        return "unknown update error";
    }
}

const char *ota_state_key(ota_state_t state) {
    switch (state) {
    case OTA_STATE_IDLE:       return "idle";
    case OTA_STATE_RECEIVING:  return "receiving";
    case OTA_STATE_VALIDATING: return "validating";
    case OTA_STATE_WRITING:    return "writing";
    case OTA_STATE_FINALIZING: return "finalizing";
    case OTA_STATE_READY:      return "ready_to_reboot";
    case OTA_STATE_REBOOTING:  return "rebooting";
    case OTA_STATE_ERROR:      return "error";
    default:                   return "unknown";
    }
}

const char *ota_state_text(ota_state_t state) {
    switch (state) {
    case OTA_STATE_IDLE:       return "idle";
    case OTA_STATE_RECEIVING:  return "receiving the image";
    case OTA_STATE_VALIDATING: return "checking the image";
    case OTA_STATE_WRITING:    return "writing to the spare slot";
    case OTA_STATE_FINALIZING: return "verifying the written image";
    case OTA_STATE_READY:      return "installed, waiting to reboot";
    case OTA_STATE_REBOOTING:  return "rebooting";
    case OTA_STATE_ERROR:      return "failed";
    default:                   return "unknown";
    }
}

void ota_state_init(ota_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->state = OTA_STATE_IDLE;
    ctx->last_error = OTA_ERR_NONE;
    ctx->session.state = OTA_STATE_IDLE;
    ctx->last.state = OTA_STATE_IDLE;
}

bool ota_state_can_begin(const ota_ctx_t *ctx) {
    if (ctx == NULL) {
        return false;
    }

    return ctx->state == OTA_STATE_IDLE || ctx->state == OTA_STATE_ERROR;
}

bool ota_state_busy(const ota_ctx_t *ctx) {
    if (ctx == NULL) {
        return false;
    }

    return !ota_state_can_begin(ctx);
}

bool ota_state_transition(ota_ctx_t *ctx, ota_state_t next) {
    if (ctx == NULL || next >= OTA_STATE_COUNT) {
        return false;
    }

    if (!allowed(ctx->state, next)) {
        return false;
    }

    ctx->state = next;
    return true;
}

bool ota_state_begin(ota_ctx_t *ctx, uint32_t total_bytes, const char *slot,
                     uint32_t now_ms) {
    if (!ota_state_can_begin(ctx)) {
        return false;
    }

    // A failed session is left behind through IDLE, the only exit the graph
    // has: starting a new one does not erase the fact that the previous one
    // failed, it just stops it from blocking the slot.
    if (ctx->state == OTA_STATE_ERROR &&
        !ota_state_transition(ctx, OTA_STATE_IDLE)) {
        return false;
    }

    if (!ota_state_transition(ctx, OTA_STATE_RECEIVING)) {
        return false;
    }

    memset(&ctx->session, 0, sizeof(ctx->session));
    ctx->session.state = OTA_STATE_RECEIVING;
    ctx->session.total_bytes = total_bytes;
    ctx->session.started_ms = now_ms;
    copy_text(ctx->session.slot, sizeof(ctx->session.slot), slot);

    ctx->last_error = OTA_ERR_NONE;
    ctx->started++;

    return true;
}

bool ota_state_head_ready(ota_ctx_t *ctx) {
    if (ctx == NULL || !ota_state_transition(ctx, OTA_STATE_VALIDATING)) {
        return false;
    }

    ctx->session.state = OTA_STATE_VALIDATING;
    return true;
}

bool ota_state_metadata_ok(ota_ctx_t *ctx, const char *version,
                           const char *project) {
    if (ctx == NULL || !ota_state_transition(ctx, OTA_STATE_WRITING)) {
        return false;
    }

    copy_text(ctx->session.version, sizeof(ctx->session.version), version);
    copy_text(ctx->session.project, sizeof(ctx->session.project), project);
    ctx->session.metadata_ok = true;
    ctx->session.state = OTA_STATE_WRITING;

    return true;
}

void ota_state_detail(ota_ctx_t *ctx, const char *key) {
    if (ctx == NULL) {
        return;
    }

    copy_text(ctx->session.detail, sizeof(ctx->session.detail), key);
}

void ota_state_progress(ota_ctx_t *ctx, uint32_t written_bytes) {
    if (ctx == NULL) {
        return;
    }

    ctx->session.written_bytes = written_bytes;
}

void ota_state_fail(ota_ctx_t *ctx, ota_err_t err, uint32_t now_ms) {
    if (ctx == NULL || ctx->state == OTA_STATE_REBOOTING) {
        return;
    }

    // The first error is the root cause: a cancel that arrives after a write
    // failure must not overwrite it with "cancelled".
    if (ctx->state == OTA_STATE_ERROR) {
        return;
    }

    ctx->last_error = err;
    ctx->session.last_error = err;
    ctx->session.ended_ms = now_ms;
    ctx->session.state = OTA_STATE_ERROR;
    ctx->last = ctx->session;

    // A cancel and a disconnect are session failures too: what they are not is
    // a reason to touch the slot the device is running from.
    ctx->failed++;

    ctx->state = OTA_STATE_ERROR;
}

bool ota_state_finalized(ota_ctx_t *ctx, uint32_t now_ms) {
    if (ctx == NULL || !ota_state_transition(ctx, OTA_STATE_READY)) {
        return false;
    }

    ctx->session.state = OTA_STATE_READY;
    ctx->session.ended_ms = now_ms;
    ctx->session.integrity_ok = true;
    ctx->session.written_bytes = ctx->session.total_bytes;
    ctx->last = ctx->session;
    ctx->succeeded++;

    return true;
}

bool ota_state_reboot(ota_ctx_t *ctx) {
    if (ctx == NULL || !ota_state_transition(ctx, OTA_STATE_REBOOTING)) {
        return false;
    }

    ctx->session.state = OTA_STATE_REBOOTING;
    ctx->last = ctx->session;

    return true;
}

void ota_state_reset(ota_ctx_t *ctx) {
    if (ctx == NULL) {
        return;
    }

    if (ctx->state != OTA_STATE_ERROR && ctx->state != OTA_STATE_READY &&
        ctx->state != OTA_STATE_IDLE) {
        return;
    }

    ctx->state = OTA_STATE_IDLE;
    ctx->last_error = OTA_ERR_NONE;
    memset(&ctx->session, 0, sizeof(ctx->session));
    ctx->session.state = OTA_STATE_IDLE;
}

uint32_t ota_state_percent(const ota_ctx_t *ctx) {
    if (ctx == NULL || ctx->session.total_bytes == 0U) {
        return 0U;
    }

    const uint64_t done = ctx->session.written_bytes;
    const uint64_t total = ctx->session.total_bytes;
    uint64_t percent = (done * 100U) / total;

    if (percent > 100U) {
        percent = 100U;
    }

    return (uint32_t) percent;
}

void ota_state_report(const ota_ctx_t *ctx, ota_session_t *out) {
    if (ctx == NULL || out == NULL) {
        return;
    }

    *out = ota_state_busy(ctx) ? ctx->session : ctx->last;
}
