/*
 * Host tests for the OTA lifecycle state machine (main/ota_state.c).
 *
 * Pure C: no ESP-IDF, no LVGL and no flash. The engine (fw_ota.c) drives this
 * machine, so everything that must be true of an update before it touches the
 * panel is decided here and checked here:
 *
 *   * one session at a time,
 *   * a deterministic transition graph,
 *   * no reboot that was not preceded by verification,
 *   * a failure is terminal and leaves the old image alone.
 *
 * What is NOT here: the actual esp_ota_* calls, the HTTP transport and the
 * bootloader's own rollback. Those need the hardware.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ota_state.h"

static int s_failures;
static int s_checks;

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

// A session that got as far as writing, without going through the transport.
static void reach_writing(ota_ctx_t *ctx) {
    ota_state_begin(ctx, 1000U, "ota_1", 100U);
    ota_state_head_ready(ctx);
    ota_state_metadata_ok(ctx, "1.7.4", "monitor_sen66");
}

static void test_transition_graph(void) {
    printf("states: the whole graph\n");

    // The happy path, and only it.
    ota_ctx_t ctx;
    ota_state_init(&ctx);
    CHECK(ctx.state == OTA_STATE_IDLE, "starts idle");
    CHECK(ota_state_can_begin(&ctx), "idle can begin");
    CHECK(!ota_state_busy(&ctx), "idle is not busy");

    CHECK(ota_state_begin(&ctx, 1000U, "ota_1", 1U), "begin");
    CHECK(ctx.state == OTA_STATE_RECEIVING, "receiving");
    CHECK(ota_state_busy(&ctx), "receiving is busy");

    CHECK(ota_state_head_ready(&ctx), "head ready");
    CHECK(ctx.state == OTA_STATE_VALIDATING, "validating");

    CHECK(ota_state_metadata_ok(&ctx, "1.7.4", "monitor_sen66"), "metadata ok");
    CHECK(ctx.state == OTA_STATE_WRITING, "writing");
    CHECK(ctx.session.metadata_ok, "metadata flagged");

    CHECK(ota_state_transition(&ctx, OTA_STATE_FINALIZING), "finalizing");
    CHECK(ota_state_finalized(&ctx, 2U), "finalized");
    CHECK(ctx.state == OTA_STATE_READY, "ready");
    CHECK(ctx.session.integrity_ok, "integrity flagged only here");
    CHECK(ctx.session.written_bytes == ctx.session.total_bytes,
          "finalizing accounts for the whole image");

    CHECK(ota_state_reboot(&ctx), "reboot");
    CHECK(ctx.state == OTA_STATE_REBOOTING, "rebooting");
}

static void test_illegal_transitions(void) {
    printf("states: the moves that must not exist\n");

    // Nothing reaches REBOOTING except from READY. This is the property that
    // makes "no reboot before verification" a fact about the module.
    const ota_state_t all[] = {OTA_STATE_IDLE,       OTA_STATE_RECEIVING,
                               OTA_STATE_VALIDATING, OTA_STATE_WRITING,
                               OTA_STATE_FINALIZING, OTA_STATE_ERROR};

    for (size_t i = 0U; i < sizeof(all) / sizeof(all[0]); i++) {
        ota_ctx_t ctx;
        ota_state_init(&ctx);
        ctx.state = all[i];

        CHECK(!ota_state_transition(&ctx, OTA_STATE_REBOOTING),
              "state %d cannot reboot", (int) all[i]);
        CHECK(!ota_state_reboot(&ctx), "state %d cannot reboot via reboot()",
              (int) all[i]);
        CHECK(ctx.state == all[i], "a refused transition changes nothing");
    }

    // No jumping over the checks either.
    ota_ctx_t ctx;
    ota_state_init(&ctx);
    CHECK(!ota_state_transition(&ctx, OTA_STATE_WRITING), "idle cannot write");
    CHECK(!ota_state_transition(&ctx, OTA_STATE_READY), "idle cannot be ready");
    CHECK(!ota_state_transition(&ctx, OTA_STATE_FINALIZING),
          "idle cannot finalize");

    ota_state_begin(&ctx, 10U, "ota_1", 1U);
    CHECK(!ota_state_transition(&ctx, OTA_STATE_WRITING),
          "receiving cannot write directly");
    CHECK(!ota_state_finalized(&ctx, 2U), "receiving cannot finalize");

    // An unparsable state is refused rather than stored.
    CHECK(!ota_state_transition(&ctx, OTA_STATE_COUNT), "out of range");
}

static void test_one_session_at_a_time(void) {
    printf("states: one session at a time\n");

    ota_ctx_t ctx;
    ota_state_init(&ctx);
    reach_writing(&ctx);

    // A second upload while the first is writing is refused, and refusing does
    // not corrupt the session in progress.
    CHECK(!ota_state_begin(&ctx, 2000U, "ota_0", 5U), "a second begin is refused");
    CHECK(ctx.state == OTA_STATE_WRITING, "the first session is untouched");
    CHECK(ctx.session.total_bytes == 1000U, "its accounting is untouched");
    CHECK(ctx.started == 1U, "only one session was ever started");

    // After a failure the engine may take another one.
    ota_state_fail(&ctx, OTA_ERR_DISCONNECTED, 6U);
    CHECK(ota_state_can_begin(&ctx), "error can begin again");

    CHECK(ota_state_begin(&ctx, 2000U, "ota_1", 7U), "a new session");
    CHECK(ctx.started == 2U, "counted");
}

static void test_failure_is_terminal(void) {
    printf("states: failures\n");

    ota_ctx_t ctx;
    ota_state_init(&ctx);
    reach_writing(&ctx);

    ota_state_fail(&ctx, OTA_ERR_INTEGRITY, 9U);

    CHECK(ctx.state == OTA_STATE_ERROR, "error");
    CHECK(ctx.last_error == OTA_ERR_INTEGRITY, "the error is recorded");
    CHECK(ctx.failed == 1U, "counted as a failure");
    CHECK(ctx.succeeded == 0U, "not counted as a success");

    // Only the first error survives: a cancel that arrives after a flash
    // failure must not hide the flash failure.
    ota_state_fail(&ctx, OTA_ERR_CANCELED, 10U);
    CHECK(ctx.last_error == OTA_ERR_INTEGRITY, "the first error is kept");
    CHECK(ctx.failed == 1U, "and it is not counted twice");

    // No path out of ERROR except a new session.
    CHECK(!ota_state_transition(&ctx, OTA_STATE_WRITING), "error cannot write");
    CHECK(!ota_state_transition(&ctx, OTA_STATE_READY), "error cannot be ready");
    CHECK(!ota_state_reboot(&ctx), "error cannot reboot");

    // A failure drops the session state, so the bootloader does nothing: the
    // engine never called set_boot_partition, and this is the bookkeeping.
    ota_state_reset(&ctx);
    CHECK(ctx.state == OTA_STATE_IDLE, "reset");
    CHECK(ctx.last_error == OTA_ERR_NONE, "reset clears the error");

    // reset() must not be a way out of a running session.
    reach_writing(&ctx);
    ota_state_reset(&ctx);
    CHECK(ctx.state == OTA_STATE_WRITING, "reset does not touch a live session");
}

static void test_reporting(void) {
    printf("states: what the status endpoint sees\n");

    ota_ctx_t ctx;
    ota_state_init(&ctx);

    ota_session_t s;
    ota_state_report(&ctx, &s);
    CHECK(s.state == OTA_STATE_IDLE, "nothing has happened yet");

    ota_state_begin(&ctx, 4000U, "ota_1", 100U);
    ota_state_head_ready(&ctx);
    ota_state_metadata_ok(&ctx, "1.7.4", "monitor_sen66");
    ota_state_progress(&ctx, 1000U);

    ota_state_report(&ctx, &s);
    CHECK(s.state == OTA_STATE_WRITING, "the live session is reported");
    CHECK(s.written_bytes == 1000U, "progress");
    CHECK(s.total_bytes == 4000U, "total");
    CHECK(strcmp(s.version, "1.7.4") == 0, "the candidate version");
    CHECK(strcmp(s.slot, "ota_1") == 0, "the target slot");
    CHECK(ota_state_percent(&ctx) == 25U, "percent");

    // Out-of-order progress cannot report more than 100%.
    ota_state_progress(&ctx, 5000U);
    CHECK(ota_state_percent(&ctx) == 100U, "capped at 100");

    // After a failure the failure itself is what remains visible.
    ota_state_detail(&ctx, "size_mismatch");
    ota_state_fail(&ctx, OTA_ERR_IMAGE, 200U);
    ota_state_report(&ctx, &s);
    CHECK(s.state == OTA_STATE_ERROR, "the failed session is reported");
    CHECK(s.last_error == OTA_ERR_IMAGE, "with its error");
    CHECK(strcmp(s.detail, "size_mismatch") == 0,
          "the detail survives the failure, which is what the panel shows");

    // After a success, the success is.
    ota_state_init(&ctx);
    ota_state_begin(&ctx, 100U, "ota_0", 1U);
    ota_state_head_ready(&ctx);
    ota_state_metadata_ok(&ctx, "2.0.0", "monitor_sen66");
    ota_state_transition(&ctx, OTA_STATE_FINALIZING);
    ota_state_finalized(&ctx, 2U);
    ota_state_reboot(&ctx);

    ota_state_report(&ctx, &s);
    CHECK(s.state == OTA_STATE_REBOOTING, "rebooting is reported");
    CHECK(strcmp(s.version, "2.0.0") == 0, "with the installed version");
    CHECK(s.integrity_ok, "and the integrity flag");

    // A session with no declared length cannot divide by zero.
    ota_state_init(&ctx);
    ota_state_begin(&ctx, 0U, "ota_1", 1U);
    CHECK(ota_state_percent(&ctx) == 0U, "no total, no percent");

    // Defensive: NULL arguments are ignored, never dereferenced.
    ota_state_init(NULL);
    ota_state_begin(NULL, 1U, "ota_1", 1U);
    ota_state_fail(NULL, OTA_ERR_BUSY, 1U);
    ota_state_report(NULL, &s);
    ota_state_report(&ctx, NULL);
    CHECK(ota_state_percent(NULL) == 0U, "NULL context");
    CHECK(!ota_state_busy(NULL), "NULL is not busy");
    CHECK(!ota_state_can_begin(NULL), "NULL cannot begin");
}

static void test_disconnect_and_cancel(void) {
    printf("states: a client that goes away\n");

    // Neither a disconnect nor a cancel may look like a success, and neither
    // may leave the machine busy: the next attempt has to be possible.
    const ota_err_t ends[] = {OTA_ERR_DISCONNECTED, OTA_ERR_CANCELED,
                              OTA_ERR_WRITE_TIMEOUT, OTA_ERR_BUSY,
                              OTA_ERR_SIZE, OTA_ERR_NO_SLOT};

    for (size_t i = 0U; i < sizeof(ends) / sizeof(ends[0]); i++) {
        ota_ctx_t ctx;
        ota_state_init(&ctx);
        reach_writing(&ctx);
        ota_state_fail(&ctx, ends[i], 3U);

        CHECK(ctx.state == OTA_STATE_ERROR, "error %d ends the session",
              (int) ends[i]);
        CHECK(ctx.succeeded == 0U, "error %d is not a success", (int) ends[i]);
        CHECK(!ota_state_reboot(&ctx), "error %d cannot reboot", (int) ends[i]);
        CHECK(ota_state_can_begin(&ctx), "error %d frees the engine",
              (int) ends[i]);
    }
}

static void test_keys_and_text(void) {
    printf("states: every code has a key and a sentence\n");

    for (int i = 0; i < OTA_STATE_COUNT; i++) {
        const char *key = ota_state_key((ota_state_t) i);
        const char *text = ota_state_text((ota_state_t) i);

        CHECK(key != NULL && key[0] != '\0', "state %d key", i);
        CHECK(text != NULL && text[0] != '\0', "state %d text", i);
        CHECK(strcmp(key, "unknown") != 0, "state %d key is specific", i);
        CHECK(strcmp(text, "unknown") != 0, "state %d text is specific", i);
    }

    for (int i = 0; i < OTA_ERR_COUNT; i++) {
        const char *key = ota_err_key((ota_err_t) i);
        const char *text = ota_err_text((ota_err_t) i);

        CHECK(key != NULL && key[0] != '\0', "error %d key", i);
        CHECK(text != NULL && text[0] != '\0', "error %d text", i);
        CHECK(strcmp(key, "unknown") != 0, "error %d key is specific", i);
        CHECK(strcmp(text, "unknown") != 0, "error %d text is specific", i);
    }

    // The one sentence the panel shows for a rejected size, as a guard
    // against rewording it into something that no longer says why.
    CHECK(strstr(ota_err_text(OTA_ERR_SIZE), "size") != NULL,
          "the size error mentions the size");
    CHECK(strstr(ota_err_text(OTA_ERR_TARGET), "hardware") != NULL,
          "the target error mentions the hardware");
    CHECK(strstr(ota_err_text(OTA_ERR_INTEGRITY), "checksum") != NULL,
          "the integrity error mentions the checksum");
}

int main(void) {
    printf("ota_state tests\n");

    test_transition_graph();
    test_illegal_transitions();
    test_one_session_at_a_time();
    test_failure_is_terminal();
    test_reporting();
    test_disconnect_and_cancel();
    test_keys_and_text();

    printf("%d checks, %d failures\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
