/*
 * Host tests for the configuration compatibility policy (main/cfg_compat.c).
 *
 * This is the rule that decides whether a settings blob written by another
 * firmware may be loaded, and it is the same rule settings_load() applies, so
 * these cases are checked without a board and without NVS.
 *
 * What is NOT here: the NVS read itself, the field-by-field migration of a
 * legacy blob (settings.c: page mask 0x1F and the night-brightness -> dim
 * percentage derivation) and the fact that NVS is never erased. Those need the
 * flash; the recipes for checking them by hand are in CLAUDE.md.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cfg_compat.h"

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

// A stand-in for the real numbers, with the same shape: an old minimum, the
// current structure, and a couple of intermediate lengths.
#define MIN_BYTES   40U
#define STRUCT_BYTES 96U

static cfg_verdict_t verdict(uint32_t stored_version, size_t len) {
    return cfg_blob_verdict(stored_version, len, 1U, MIN_BYTES, STRUCT_BYTES);
}

static void test_current_blob(void) {
    printf("config: a blob this firmware wrote\n");

    CHECK(verdict(1U, STRUCT_BYTES) == CFG_VERDICT_OK, "the current length");
    CHECK(verdict(1U, MIN_BYTES) == CFG_VERDICT_OK, "the oldest length");

    for (size_t len = MIN_BYTES; len <= STRUCT_BYTES; len++) {
        CHECK(verdict(1U, len) == CFG_VERDICT_OK, "%zu bytes is acceptable", len);
    }

    CHECK(!cfg_blob_missing_tail(STRUCT_BYTES, STRUCT_BYTES),
          "a full blob has no missing tail");
    CHECK(cfg_blob_missing_tail(STRUCT_BYTES - 1U, STRUCT_BYTES),
          "one byte short is a missing tail");
}

static void test_legacy_blob(void) {
    printf("config: a blob from an older firmware\n");

    // Same schema, shorter structure: that is an ADDED FIELD, not a different
    // layout, and every one of those lengths has to load so the fields the blob
    // does not carry keep their defaults.
    CHECK(verdict(1U, STRUCT_BYTES - 1U) == CFG_VERDICT_OK, "one field short");
    CHECK(cfg_blob_missing_tail(STRUCT_BYTES - 1U, STRUCT_BYTES),
          "and it is reported as a missing tail");
    CHECK(verdict(1U, MIN_BYTES - 1U) == CFG_VERDICT_SIZE,
          "shorter than the oldest layout is refused, not guessed");

    // A legacy blob is not a migration job: it loads as-is, with defaults in the
    // tail. Loading it twice has to give the same answer (idempotent), because
    // nothing is rewritten until the user saves.
    CHECK(verdict(1U, 60U) == verdict(1U, 60U), "the verdict is deterministic");
}

static void test_newer_blob(void) {
    printf("config: a blob from a newer firmware\n");

    // The rollback case. A newer firmware appended fields, so its blob is
    // LONGER than this structure. It must be refused, and refusing it must not
    // be the same as erasing it: the caller returns an error and leaves NVS
    // alone (settings_load() never calls nvs_erase here).
    CHECK(verdict(1U, STRUCT_BYTES + 1U) == CFG_VERDICT_SIZE, "one byte longer");
    CHECK(verdict(1U, STRUCT_BYTES + 64U) == CFG_VERDICT_SIZE, "a whole new field");
    CHECK(verdict(1U, 4096U) == CFG_VERDICT_SIZE, "an implausible length");

    // A newer schema with the same length is refused too, and as a schema
    // mismatch rather than a size problem.
    CHECK(verdict(2U, STRUCT_BYTES) == CFG_VERDICT_VERSION,
          "a bumped schema is refused even at the right length");

    // An empty or truncated blob is not "no settings": it is a size problem,
    // and the caller falls back to defaults in RAM.
    CHECK(verdict(1U, 0U) == CFG_VERDICT_SIZE, "an empty blob");
}

static void test_schema(void) {
    printf("config: the schema is checked before the length\n");

    // A different schema with an also-suspicious length reports the schema, so
    // the log says what is actually wrong.
    CHECK(verdict(2U, 4U) == CFG_VERDICT_VERSION, "schema first, too short");
    CHECK(verdict(0U, STRUCT_BYTES) == CFG_VERDICT_VERSION, "schema zero");
    CHECK(verdict(0xFFFFFFFFU, STRUCT_BYTES) == CFG_VERDICT_VERSION,
          "a garbage schema is not silently accepted");

    // Every other version is refused: there is no silent upgrade path, which is
    // the point (a real migration has to be written and documented).
    for (uint32_t v = 0U; v < 8U; v++) {
        if (v == 1U) {
            continue;
        }

        CHECK(verdict(v, STRUCT_BYTES) == CFG_VERDICT_VERSION,
              "schema %u is not readable", (unsigned) v);
    }
}

static void test_texts(void) {
    printf("config: keys and sentences\n");

    for (int i = 0; i < CFG_VERDICT_COUNT; i++) {
        const char *key = cfg_verdict_key((cfg_verdict_t) i);
        const char *text = cfg_verdict_text((cfg_verdict_t) i);

        CHECK(key != NULL && key[0] != '\0', "verdict %d key", i);
        CHECK(text != NULL && text[0] != '\0', "verdict %d text", i);
        CHECK(strcmp(key, "unknown") != 0, "verdict %d key is specific", i);
    }

    // The one promise the panel and the log make about a blob that cannot be
    // read: it is not deleted.
    CHECK(strstr(cfg_verdict_text(CFG_VERDICT_VERSION), "nothing was deleted") !=
          NULL, "a schema mismatch says the data was kept");
    CHECK(strstr(cfg_verdict_text(CFG_VERDICT_SIZE), "nothing was deleted") !=
          NULL, "a size refusal says the data was kept");

    CHECK(strcmp(cfg_verdict_key(CFG_VERDICT_OK), "ok") == 0,
          "the key the diagnostics record uses");
}

int main(void) {
    printf("cfg_compat tests\n");

    test_current_blob();
    test_legacy_blob();
    test_newer_blob();
    test_schema();
    test_texts();

    printf("%d checks, %d failures\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
