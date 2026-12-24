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

// The four pages the mask actually controls, and the two it does not.
#define VIS_CONTROLLED  (VIS_OVERVIEW | VIS_PARTICLES | VIS_GASES | VIS_ENVIRONMENT)
#define VIS_ALWAYS      (VIS_HISTORY | VIS_SYSTEM)

// The legacy stored bits.
#define LEGACY_SUMMARY 0x01U
#define LEGACY_CO2     0x02U
#define LEGACY_PM      0x04U
#define LEGACY_GAS     0x08U
#define LEGACY_CLIMATE 0x10U
#define LEGACY_NOISE   0x20U
#define LEGACY_ALL     0x3FU

/*
 * The measurement groups, which is what the mapping has to preserve. A legacy
 * selection must leave the measurements it asked for reachable on SOME visible
 * page; the page numbering itself may change, the readings may not disappear.
 */
#define MEAS_CO2      0x01U
#define MEAS_PM       0x02U
#define MEAS_VOC_NOX  0x04U
#define MEAS_TEMP_HUM 0x08U
#define MEAS_NOISE    0x10U

// Which measurements the current page carries. Written out from the pages
// themselves (ui.c), independently of the translation under test.
static uint8_t page_measures(uint8_t page) {
    switch (page) {
    case VIS_OVERVIEW:    return MEAS_CO2 | MEAS_PM | MEAS_TEMP_HUM;
    case VIS_PARTICLES:   return MEAS_PM;
    case VIS_GASES:       return MEAS_CO2 | MEAS_VOC_NOX;
    case VIS_ENVIRONMENT: return MEAS_TEMP_HUM | MEAS_NOISE;
    case VIS_HISTORY:     return MEAS_CO2 | MEAS_PM;
    default:              return 0U; // system: no measurement
    }
}

static uint8_t visible_measures(uint8_t visible) {
    uint8_t measures = 0U;

    for (unsigned page = 0; page < 6U; page++) {
        if ((visible & (1U << page)) != 0U) {
            measures |= page_measures((uint8_t) (1U << page));
        }
    }

    return measures;
}

// What the legacy page a stored bit selected actually showed. Only the
// measurements named in the requirement are claimed: a legacy selection asks
// for a reading, and after the upgrade that reading must still have a page.
static uint8_t legacy_measures(unsigned bit) {
    switch (1U << bit) {
    case LEGACY_SUMMARY: return MEAS_CO2;
    case LEGACY_CO2:     return MEAS_CO2;
    case LEGACY_PM:      return MEAS_PM;
    case LEGACY_GAS:     return MEAS_VOC_NOX;
    case LEGACY_CLIMATE: return MEAS_TEMP_HUM;
    case LEGACY_NOISE:   return MEAS_NOISE;
    default:             return 0U;
    }
}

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
        {LEGACY_SUMMARY, VIS_OVERVIEW, "summary -> overview"},
        {LEGACY_CO2, VIS_GASES, "CO2 -> gases (where the CO2 reading is)"},
        {LEGACY_PM, VIS_PARTICLES, "PM -> particles"},
        {LEGACY_GAS, VIS_GASES, "gas -> gases"},
        {LEGACY_CLIMATE, VIS_ENVIRONMENT, "climate -> environment"},
        {LEGACY_NOISE, VIS_ENVIRONMENT, "noise -> environment"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK(cfg_page_mask_decode(cases[i].stored) ==
              (uint8_t) (cases[i].visible | VIS_ALWAYS),
              "%s (and the always-available pages)", cases[i].what);
    }

    // Merged destinations: two stored bits that land on the same page do not
    // produce anything extra.
    CHECK(cfg_page_mask_decode(LEGACY_CO2 | LEGACY_GAS) ==
          (VIS_GASES | VIS_ALWAYS),
          "CO2 and gas together are one gases page");
    CHECK(cfg_page_mask_decode(LEGACY_CLIMATE | LEGACY_NOISE) ==
          (VIS_ENVIRONMENT | VIS_ALWAYS),
          "climate and noise together are one environment page");
}

// The semantic half of the mapping: not "which bit", but "is the reading still
// there". This is the test the P0 defect failed.
static void test_page_mask_measurements_survive(void) {
    printf("page mask: a legacy selection keeps its measurements\n");

    for (unsigned stored = 0; stored < 64U; stored++) {
        const uint8_t visible = cfg_page_mask_decode((uint8_t) stored);
        const uint8_t reachable = visible_measures(visible);

        for (unsigned bit = 0; bit < 6U; bit++) {
            if ((stored & (1U << bit)) == 0U) {
                continue;
            }

            const uint8_t wanted = legacy_measures(bit);

            CHECK(wanted == 0U || (reachable & wanted) == wanted,
                  "stored 0x%02X bit %u: measures 0x%02X reachable, got 0x%02X",
                  stored, bit, wanted, reachable);
        }

        // And the cases the requirement names explicitly, so a failure says
        // which one broke rather than only which byte.
        if (stored & LEGACY_CO2) {
            CHECK((reachable & MEAS_CO2) != 0U,
                  "stored 0x%02X keeps CO2 reachable", stored);
        }
        if (stored & LEGACY_GAS) {
            CHECK((reachable & MEAS_VOC_NOX) != 0U,
                  "stored 0x%02X keeps VOC/NOx reachable", stored);
        }
        if (stored & LEGACY_PM) {
            CHECK((reachable & MEAS_PM) != 0U,
                  "stored 0x%02X keeps the particles reachable", stored);
        }
        if (stored & LEGACY_CLIMATE) {
            CHECK((reachable & MEAS_TEMP_HUM) != 0U,
                  "stored 0x%02X keeps temperature/humidity reachable", stored);
        }
        if (stored & LEGACY_NOISE) {
            CHECK((reachable & MEAS_NOISE) != 0U,
                  "stored 0x%02X keeps the noise reachable", stored);
        }
    }
}

static void test_page_mask_reachability(void) {
    printf("page mask: every legacy selection stays reachable\n");

    for (unsigned stored = 0; stored < 64U; stored++) {
        const uint8_t visible = cfg_page_mask_decode((uint8_t) stored);

        CHECK(visible != 0U, "stored 0x%02X shows at least one page", stored);
        CHECK((visible & ~VIS_ALL) == 0U,
              "stored 0x%02X stays inside the page count", stored);

        // The always-available pages: a legacy mask can never hide them and
        // neither can an empty one.
        CHECK((visible & VIS_ALWAYS) == VIS_ALWAYS,
              "stored 0x%02X keeps history and system", stored);

        // A legacy selection that means something must come out with a
        // controllable page; the one "no pages" value (zero) is the
        // established all-pages fallback and nothing else can produce it.
        CHECK((visible & VIS_CONTROLLED) != 0U || visible == VIS_ALL,
              "stored 0x%02X is not a blank panel", stored);
    }
}

static void test_page_mask_round_trip(void) {
    printf("page mask: what the web panel writes comes back\n");

    for (unsigned visible = 0; visible < 64U; visible++) {
        const uint8_t stored = cfg_page_mask_encode((uint8_t) visible);
        const uint8_t back = cfg_page_mask_decode(stored);

        // Nothing the panel asked for may be dropped by the round trip: the
        // translation only ever ADDS the two always-available pages.
        CHECK((back & visible) == visible,
              "visible 0x%02X survives the round trip (got 0x%02X)",
              visible, back);

        // The same statement, exactly. A value that selects none of the four
        // controllable pages is the fallback, and it comes back as everything.
        const uint8_t expected =
                ((visible & VIS_CONTROLLED) != 0U)
                    ? (uint8_t) ((visible & VIS_CONTROLLED) | VIS_ALWAYS)
                    : VIS_ALL;

        CHECK(back == expected,
              "visible 0x%02X decodes to 0x%02X (got 0x%02X)",
              visible, expected, back);

        // And the semantic property holds on the way back too.
        CHECK((visible_measures(back) &
               visible_measures((uint8_t) visible)) ==
              visible_measures((uint8_t) visible),
              "visible 0x%02X keeps its measurements after a save", visible);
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

    // Concretely, the cases a user will actually hit, including the upgrade ->
    // save -> rollback -> upgrade path the requirement names.

    // All pages: saved, then read by an older firmware, is still every page.
    CHECK(cfg_page_mask_encode(VIS_ALL) == LEGACY_ALL,
          "saving every page keeps the legacy all-pages value");

    // Particles is saved on its own legacy bit.
    CHECK(cfg_page_mask_encode(VIS_PARTICLES | VIS_ALWAYS) == LEGACY_PM,
          "particles is saved on its legacy PM bit");

    // Gases is saved on BOTH legacy bits that carried its readings, so an
    // older firmware shows its CO2 page and its gas page rather than only one
    // of them.
    CHECK(cfg_page_mask_encode(VIS_GASES | VIS_ALWAYS) ==
          (LEGACY_CO2 | LEGACY_GAS),
          "gases is saved on the legacy CO2 and gas bits");

    // Environment likewise: the older firmware has no single page for it.
    CHECK(cfg_page_mask_encode(VIS_ENVIRONMENT | VIS_ALWAYS) ==
          (LEGACY_CLIMATE | LEGACY_NOISE),
          "environment is saved on the legacy climate and noise bits");

    // The documented History-only consequence: History has no legacy bit, so a
    // selection that asks for nothing else is stored as the legacy "all" and
    // comes back as every page. It is a fallback, not a misread.
    CHECK(cfg_page_mask_encode(VIS_HISTORY | VIS_SYSTEM) == LEGACY_ALL,
          "history alone is stored as the legacy all-pages value");
    CHECK(cfg_page_mask_decode(cfg_page_mask_encode(VIS_HISTORY | VIS_SYSTEM)) ==
          VIS_ALL, "and reads back as every page, never as another measurement");

    // A legacy CO2 selection that is saved again writes both gas bits, so the
    // CO2 reading is still reachable on the other side of the round trip.
    {
        const uint8_t visible = cfg_page_mask_decode(LEGACY_CO2);
        const uint8_t resaved = cfg_page_mask_encode(visible);
        const uint8_t reloaded = cfg_page_mask_decode(resaved);

        CHECK(resaved == (LEGACY_CO2 | LEGACY_GAS),
              "a legacy CO2 selection is saved on both gas bits (got 0x%02X)",
              resaved);
        CHECK((visible_measures(reloaded) & MEAS_CO2) != 0U,
              "and reloads with CO2 still reachable");
    }
}

// The mask only means something next to its layout, so a value that arrives
// from outside goes through one named entry point.
static void test_page_mask_layouts(void) {
    printf("page mask: the layout is named, never guessed\n");

    CHECK(strcmp(cfg_mask_layout_key(CFG_MASK_LEGACY), "legacy") == 0,
          "the legacy token");
    CHECK(strcmp(cfg_mask_layout_key(CFG_MASK_RUNTIME), "runtime") == 0,
          "the runtime token");

    CHECK(cfg_mask_layout_parse("runtime") == CFG_MASK_RUNTIME,
          "the runtime token parses");
    CHECK(cfg_mask_layout_parse("legacy") == CFG_MASK_LEGACY,
          "the legacy token parses");

    // A backup written before the layouts were named has no field at all, and
    // its value is a legacy one. So does anything unrecognised: guessing
    // "runtime" would silently reinterpret every old file.
    CHECK(cfg_mask_layout_parse(NULL) == CFG_MASK_LEGACY,
          "a missing field is the legacy layout");
    CHECK(cfg_mask_layout_parse("") == CFG_MASK_LEGACY,
          "an empty field is the legacy layout");
    CHECK(cfg_mask_layout_parse("RUNTIME") == CFG_MASK_LEGACY,
          "an unknown token is the legacy layout");
    CHECK(cfg_mask_layout_parse("2") == CFG_MASK_LEGACY,
          "a number is the legacy layout");

    for (unsigned value = 0; value < 64U; value++) {
        // Legacy input goes through the same translation the blob does.
        CHECK(cfg_page_mask_normalize((uint8_t) value, CFG_MASK_LEGACY) ==
              cfg_page_mask_decode((uint8_t) value),
              "legacy 0x%02X normalises like the blob", value);

        // Runtime input is canonicalised to the form the blob round trip
        // produces, so a restored mask and a rebooted one agree.
        const uint8_t canonical =
                cfg_page_mask_decode(cfg_page_mask_encode((uint8_t) value));
        CHECK(cfg_page_mask_normalize((uint8_t) value, CFG_MASK_RUNTIME) ==
              canonical, "runtime 0x%02X is canonicalised", value);

        // Bits above the page count are not a page count in either layout: a
        // 0xC0 pattern must not turn into extra pages.
        CHECK(cfg_page_mask_normalize((uint8_t) (value | 0xC0U),
                                      CFG_MASK_RUNTIME) == canonical,
              "runtime 0x%02X ignores the bits above the page count", value);
    }

    // The canonical runtime form is a fixed point: normalising what
    // normalising produced changes nothing.
    for (unsigned value = 0; value < 64U; value++) {
        const uint8_t once =
                cfg_page_mask_normalize((uint8_t) value, CFG_MASK_RUNTIME);

        CHECK(cfg_page_mask_normalize(once, CFG_MASK_RUNTIME) == once,
              "runtime 0x%02X is idempotent", value);
        CHECK((once & VIS_ALWAYS) == VIS_ALWAYS,
              "runtime 0x%02X keeps the always-available pages", value);
    }
}

// The four boundaries that carry a mask, each through the entry point it
// actually uses. The point is that a value is never reinterpreted by accident:
// the blob is legacy in both directions, the live settings object, the panel
// and a current backup file are runtime, and a restored file says which one it
// is.
static void test_page_mask_boundaries(void) {
    printf("page mask: the call paths that carry it\n");

    for (unsigned stored = 0; stored < 64U; stored++) {
        const uint8_t s = (uint8_t) stored;

        // settings_load(): NVS blob (legacy) -> settings_t (runtime).
        const uint8_t loaded = cfg_page_mask_decode(s);
        // settings_save(): settings_t (runtime) -> NVS blob (legacy).
        const uint8_t written = cfg_page_mask_encode(loaded);
        // A reboot reads the blob again and lands on the same pages.
        CHECK(cfg_page_mask_decode(written) == loaded,
              "blob 0x%02X survives the settings path", s);

        // The web settings object is the runtime layout, and a mask the panel
        // posts is normalised as runtime.
        CHECK(cfg_page_mask_normalize(loaded, CFG_MASK_RUNTIME) == loaded,
              "the panel accepts the loaded runtime 0x%02X as it is", loaded);

        // A current backup names its layout: value + "runtime" restores to the
        // same runtime mask.
        const char *key = cfg_mask_layout_key(CFG_MASK_RUNTIME);
        CHECK(cfg_page_mask_normalize(loaded, cfg_mask_layout_parse(key)) ==
              loaded, "a current backup round-trips 0x%02X", loaded);

        // An OLD backup has no layout field at all. Its value is the legacy
        // layout, so restoring it goes through the translation rather than
        // being dropped in as a runtime mask (which would open the wrong
        // pages).
        CHECK(cfg_page_mask_normalize(s, cfg_mask_layout_parse(NULL)) == loaded,
              "a legacy backup 0x%02X restores through decode", s);
        CHECK(cfg_page_mask_normalize(s, cfg_mask_layout_parse("legacy")) ==
              loaded, "and one that names legacy behaves the same");

        // The two interpretations are genuinely different sets of pages for
        // most bytes: a legacy value read as runtime is NOT the legacy decode.
        // That difference is exactly what the named layout prevents.
        CHECK(cfg_page_mask_normalize(s, CFG_MASK_RUNTIME) ==
              cfg_page_mask_decode(cfg_page_mask_encode(s)),
              "0x%02X as runtime is canonicalised", s);
    }

    // The value the previous firmware stored for "all pages" is 0x1F (it had a
    // five-page mask with a special case) and it has to keep working: it is
    // what an upgrade from that firmware reads.
    CHECK(cfg_page_mask_decode(0x1FU) == VIS_ALL,
          "a five-page \"all\" restores as every page");

    // The whole reason the layout has to be named: the same byte is two
    // different panels. 0x02 was "CO2" in the legacy layout (now Gases) and is
    // "Particles" in the runtime one. Reading a legacy file as runtime, or the
    // reverse, opens the wrong page rather than failing.
    CHECK(cfg_page_mask_normalize(LEGACY_CO2, CFG_MASK_LEGACY) !=
          cfg_page_mask_normalize(LEGACY_CO2, CFG_MASK_RUNTIME),
          "the same byte is not the same panel in the two layouts");
}

static void test_page_mask_backup_restore(void) {
    printf("page mask: a backup is a file, and the file says its layout\n");

    // The backup writer emits (pages_mask, pages_mask_layout) and the restorer
    // reads the pair back. Modelled here as the exact pair of calls webcfg.c
    // makes, so a change in either the writer's key or the restorer's parse
    // shows up as a failure.
    for (unsigned visible = 0; visible < 64U; visible++) {
        const uint8_t runtime = cfg_page_mask_normalize((uint8_t) visible,
                                                        CFG_MASK_RUNTIME);
        const uint8_t blob = cfg_page_mask_encode(runtime);

        // Backup: the file holds the runtime mask under the runtime key, and
        // the blob stays where it belongs (NVS).
        const char *written_key = cfg_mask_layout_key(CFG_MASK_RUNTIME);

        // Restore into a fresh settings object.
        uint8_t restored = 0xFFU;
        restored = cfg_page_mask_normalize(runtime,
                                           cfg_mask_layout_parse(written_key));

        CHECK(restored == runtime,
              "visible 0x%02X backs up and restores unchanged", visible);

        // The blob and the backup describe the same panel whenever the mask
        // selects at least one of the four controllable pages. When it selects
        // none -- only the always-available ones, which the panel can produce --
        // there is no legacy value that means it, so the blob stores the
        // all-pages fallback while the file keeps the exact mask. That is the
        // one documented consequence of History and System having no bit.
        const uint8_t from_blob = cfg_page_mask_decode(blob);
        if ((runtime & VIS_CONTROLLED) != 0U) {
            CHECK(from_blob == restored,
                  "visible 0x%02X: the blob and the backup agree", visible);
        } else {
            CHECK(from_blob == VIS_ALL,
                  "visible 0x%02X: the blob falls back to all pages", visible);
        }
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
    test_page_mask_basics();
    test_page_mask_individual_bits();
    test_page_mask_measurements_survive();
    test_page_mask_reachability();
    test_page_mask_round_trip();
    test_page_mask_load_save_cycle();
    test_page_mask_layouts();
    test_page_mask_boundaries();
    test_page_mask_backup_restore();

    printf("%d checks, %d failures\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
