/*
 * Host tests for the configuration compatibility policy (main/cfg_compat.c).
 *
 * This is the rule that decides whether a settings blob written by another
 * firmware may be loaded, and it is the same rule settings_load() applies, so
 * these cases are checked without a board and without NVS.
 *
 * What is NOT here: the NVS read itself, the field-by-field migration of a
 * legacy blob (settings.c: the night-brightness -> dim percentage derivation)
 * and the fact that NVS is never erased. Those need the flash; the recipes for
 * checking them by hand are in CLAUDE.md.
 *
 * The page-mask translation that used to be a one-line special case in
 * settings.c IS here: it is pure, and it is the part most likely to be got
 * silently wrong, so it is tested exhaustively (all 64 stored values in, all
 * 64 current values out).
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

/* ------------------------------------------------------------ page mask ---
 *
 * The mask changed meaning when the display was redesigned, without a schema
 * bump and without a longer blob. These tests pin the exact translation and,
 * more importantly, the two promises that make it safe:
 *
 *   1. every measurement a legacy mask selected is still reachable, and
 *   2. the load/save cycle is stable, so the translation cannot stack up.
 *
 * The expected mapping is written out here independently of the
 * implementation, so a wrong implementation fails the test rather than
 * agreeing with itself.
 */

#define VIS_OVERVIEW    0x01U
#define VIS_PARTICLES   0x02U
#define VIS_GASES       0x04U
#define VIS_ENVIRONMENT 0x08U
#define VIS_HISTORY     0x10U
#define VIS_SYSTEM      0x20U
#define VIS_ALL         0x3FU

#define LEGACY_PM       0x04U

// Stored bit i -> the current-layout page that must carry its measurement.
static const uint8_t LEGACY_TO_VISIBLE[6] = {
    VIS_OVERVIEW,    // 0 summary
    VIS_HISTORY,     // 1 CO2      -> the CO2 number and its trend
    VIS_PARTICLES,   // 2 PM
    VIS_GASES,       // 3 gas      -> VOC and NOx indices
    VIS_ENVIRONMENT, // 4 climate
    VIS_ENVIRONMENT, // 5 noise
};

static void test_page_mask_basics(void) {
    printf("page mask: defaults and fallbacks\n");

    // Out of the box every page is visible, and that has to be true in both
    // directions or the first save would change what the panel shows.
    CHECK(cfg_page_mask_decode(VIS_ALL) == VIS_ALL, "all pages decode to all");
    CHECK(cfg_page_mask_encode(VIS_ALL) == VIS_ALL, "all pages encode to all");
    CHECK(cfg_page_mask_decode(cfg_page_mask_encode(VIS_ALL)) == VIS_ALL,
          "and that value is a fixed point");

    // The five-page era stored 0x1F for "everything"; the loader used to
    // special-case it. It must still come out as every page.
    CHECK(cfg_page_mask_decode(0x1FU) == VIS_ALL, "the legacy all-pages mask");

    // The established fallback: an empty mask means every page, not none, and
    // the check has to happen before the translation (afterwards the always
    // available page would make the value non-zero and nothing would fire).
    CHECK(cfg_page_mask_decode(0x00U) == VIS_ALL, "an empty mask means all");

    // Bits the layout does not have are not a page count: they are masked off.
    CHECK(cfg_page_mask_decode(0xFFU) == cfg_page_mask_decode(VIS_ALL),
          "bits above the page count are ignored on load");
    CHECK(cfg_page_mask_encode(0xFFU) == cfg_page_mask_encode(VIS_ALL),
          "and on save");
}

static void test_page_mask_individual_bits(void) {
    printf("page mask: one legacy bit at a time\n");

    // A saved selection of a single measurement must open the page that has it.
    static const struct {
        uint8_t stored;
        uint8_t visible;
        const char *what;
    } cases[] = {
        {0x01U, VIS_OVERVIEW, "summary -> overview"},
        {0x02U, VIS_HISTORY, "CO2 -> history"},
        {0x04U, VIS_PARTICLES, "PM -> particles"},
        {0x08U, VIS_GASES, "gas -> gases"},
        {0x10U, VIS_ENVIRONMENT, "climate -> environment"},
        {0x20U, VIS_ENVIRONMENT, "noise -> environment"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(cfg_page_mask_decode(cases[i].stored) ==
              (uint8_t) (cases[i].visible | VIS_SYSTEM),
              "%s (and system)", cases[i].what);
    }

    // Merged destinations: two stored bits that land on the same page do not
    // produce anything extra.
    CHECK(cfg_page_mask_decode(0x10U | 0x20U) == (VIS_ENVIRONMENT | VIS_SYSTEM),
          "climate and noise together are one environment page");
    CHECK(cfg_page_mask_decode(0x01U | 0x02U | 0x04U | 0x08U | 0x10U) ==
          VIS_ALL, "everything but noise, plus the always-available pages");
}

static void test_page_mask_reachability(void) {
    printf("page mask: every legacy selection stays reachable\n");

    for (unsigned stored = 0; stored < 64U; stored++) {
        const uint8_t visible = cfg_page_mask_decode((uint8_t) stored);

        CHECK(visible != 0U, "stored 0x%02X shows at least one page", stored);
        CHECK((visible & ~VIS_ALL) == 0U,
              "stored 0x%02X stays inside the page count", stored);

        // The always-available page, and the one measurement rule: whatever the
        // legacy mask selected, its measurement is on a page that is visible.
        CHECK((visible & VIS_SYSTEM) != 0U,
              "stored 0x%02X keeps the system page", stored);

        for (unsigned bit = 0; bit < 6U; bit++) {
            if ((stored & (1U << bit)) == 0U) {
                continue;
            }

            CHECK((visible & LEGACY_TO_VISIBLE[bit]) != 0U,
                  "stored 0x%02X bit %u is still reachable",
                  stored, bit);
        }
    }
}

static void test_page_mask_round_trip(void) {
    printf("page mask: what the web panel writes comes back\n");

    for (unsigned visible = 0; visible < 64U; visible++) {
        const uint8_t stored = cfg_page_mask_encode((uint8_t) visible);
        const uint8_t back = cfg_page_mask_decode(stored);

        // Nothing the panel asked for may be dropped by the round trip. The
        // only thing the translation adds back is the page that has no stored
        // bit, and it can only ever ADD: a mask cannot lose a page it selected.
        CHECK((back & visible) == visible,
              "visible 0x%02X survives the round trip (got 0x%02X)",
              visible, back);

        // The same statement, exactly: only the system page is forced on.
        const uint8_t expected =
                ((visible & 0x1FU) != 0U)
                    ? (uint8_t) ((visible & 0x1FU) | VIS_SYSTEM)
                    : VIS_ALL;

        CHECK(back == expected,
              "visible 0x%02X decodes to 0x%02X (got 0x%02X)",
              visible, expected, back);
    }
}

static void test_page_mask_load_save_cycle(void) {
    printf("page mask: load then save then load is stable\n");

    // The property that matters in the field: settings_load() decodes and
    // settings_save() encodes, so a boot/save/boot cycle must land on the same
    // visible set. Decode(Encode(Decode(x))) == Decode(x) for every stored x.
    for (unsigned stored = 0; stored < 64U; stored++) {
        const uint8_t visible = cfg_page_mask_decode((uint8_t) stored);
        const uint8_t resaved = cfg_page_mask_encode(visible);
        const uint8_t reloaded = cfg_page_mask_decode(resaved);

        CHECK(reloaded == visible,
              "stored 0x%02X is stable across a save (got 0x%02X)",
              stored, reloaded);
    }

    // Concretely, the two cases that a user will actually hit.
    // All pages: saved, then read by an older firmware, is still every page
    // (this is the value that firmware's own five-page migration expects).
    CHECK(cfg_page_mask_encode(VIS_ALL) == VIS_ALL,
          "saving every page keeps the legacy all-pages value");
    // A selective mask lands on the legacy bit that means the same measurement.
    CHECK(cfg_page_mask_encode(VIS_PARTICLES | VIS_SYSTEM) == LEGACY_PM,
          "particles is saved on its legacy bit");
    CHECK(cfg_page_mask_encode(VIS_HISTORY | VIS_SYSTEM) == 0x02U,
          "history is saved on the legacy CO2 bit");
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
    test_page_mask_basics();
    test_page_mask_individual_bits();
    test_page_mask_reachability();
    test_page_mask_round_trip();
    test_page_mask_load_save_cycle();

    printf("%d checks, %d failures\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
