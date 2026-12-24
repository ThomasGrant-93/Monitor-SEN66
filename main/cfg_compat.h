// Configuration compatibility policy.
//
// The settings live in one versioned NVS blob (see settings.c). This module is
// the decision about whether such a blob may be loaded at all, extracted so it
// can be tested on the host: the rules matter across an update and across a
// ROLLBACK, and they are the part that is easy to get silently wrong.
//
// The policy, in full:
//
//   * Only additive changes. Fields are appended to settings_t and never moved,
//     reused or removed: removal would shift every offset after it.
//   * Defaults first. settings_load() fills the struct with defaults and only
//     then overwrites it with the blob, so a field the blob does not cover keeps
//     its default. That is the entire migration for an added field, and it is
//     idempotent: loading the same blob twice gives the same result.
//   * Never destructive. A blob that cannot be read (wrong schema, wrong size)
//     leaves NVS untouched and the firmware runs on defaults in RAM. Nothing is
//     erased, so the data is still there for a firmware that can read it.
//   * Rollback-safe by construction. A newer firmware's blob is LONGER than the
//     struct an older firmware knows, so the older firmware refuses it by size
//     and runs on defaults: it does not mis-read the new fields, and it does not
//     overwrite them until the user saves settings again.
//   * No partially completed migration. There is no multi-step migration to
//     interrupt: either the blob is readable (and the tail comes from defaults)
//     or it is not, in which case nothing is written.
//
// A schema bump is the one irreversible case: an older firmware cannot read a
// newer schema and will fall back to defaults. It is not done here, and any
// future one has to be documented as such in the README.
//
// Pure C: no ESP-IDF, no LVGL, no NVS. settings.c calls it; tests/ calls it.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    // Compatible: load it. Fields past the end of the blob keep the defaults.
    CFG_VERDICT_OK = 0,

    // The blob was written by a firmware with a different configuration schema.
    // Not loaded, not erased.
    CFG_VERDICT_VERSION,

    // Shorter than the oldest layout this firmware understands, or longer than
    // the structure it knows (i.e. written by a newer firmware). Not loaded,
    // not erased.
    CFG_VERDICT_SIZE,

    CFG_VERDICT_COUNT
} cfg_verdict_t;

// The decision. `stored_version` is the version key that accompanies the blob,
// `running_version` the schema this firmware writes, `min_bytes` the shortest
// blob that can still be understood and `struct_bytes` sizeof(settings_t).
//
// The version is checked before the size, so a blob from another schema is
// reported as a schema mismatch even when its length would also be unusual.
cfg_verdict_t cfg_blob_verdict(uint32_t stored_version, size_t blob_len,
                               uint32_t running_version, size_t min_bytes,
                               size_t struct_bytes);

// True when the blob stops before the end of the current structure. The caller
// already filled the structure with defaults, so this is informational: it only
// decides whether the load is worth a warning in the log.
bool cfg_blob_missing_tail(size_t blob_len, size_t struct_bytes);

// Stable token for logs and the diagnostics record ("ok", "schema_mismatch"...).
const char *cfg_verdict_key(cfg_verdict_t verdict);

// One sentence for the log and the web panel.
const char *cfg_verdict_text(cfg_verdict_t verdict);

/* ------------------------------------------------------------ page mask ---
 *
 * The page mask is one bit per page, and the six pages were reorganised when
 * the screen was redesigned. The meaning of the bits changed (legacy: summary,
 * CO2, PM, gas, climate, noise; now: overview, particles, gases, environment,
 * history, system) while the blob layout and CFG_VERSION did NOT.
 *
 * THE MASK IS ONLY MEANINGFUL WITH ITS LAYOUT. The same byte is a different
 * set of pages in each one, so the mask does NOT identify its own
 * representation and every boundary has to name one:
 *
 *   boundary                       layout of the mask
 *   -----------------------------  ----------------------------------------
 *   NVS blob (settings.c)          LEGACY, always, in both directions
 *   settings_t / s_cfg, in RAM     RUNTIME
 *   web panel (form + JS)          RUNTIME
 *   backup file this firmware      RUNTIME, named by "pages_mask_layout"
 *   old backup file (no name)      LEGACY -- the field did not exist yet
 *   restore input                  named by the field, LEGACY when absent
 *   MQTT / Home Assistant          not exposed at all, so unchanged
 *
 * Neither of the two obvious migrations is available:
 *
 *   * Appending a field would make the blob longer, and an older firmware
 *     refuses a blob longer than the structure it knows -- on a rollback the
 *     whole configuration would be ignored and run on defaults.
 *   * Bumping CFG_VERSION is the one irreversible case: an older firmware
 *     cannot read a newer schema and falls back to defaults, losing every
 *     setting, not just the mask.
 *
 * So the mask is translated in RAM, on the way in and on the way out, and what
 * is STORED stays in the legacy layout that every firmware can read:
 *
 *      settings_load()  stored (legacy)  --decode-->  in-RAM (runtime)
 *      settings_save()  in-RAM (runtime) --encode-->  stored (legacy)
 *
 * Nothing is written at boot, and every other field of the blob is untouched.
 * A blob written by the current firmware and read by an older one therefore
 * still shows the pages those bits have always meant, and the current firmware
 * always works in the runtime layout, so the merge cannot be applied twice.
 *
 * MEASUREMENT-PRESERVING MAPPING. A legacy bit is merged into the page that
 * carries the same measurement, never permuted to a page that does not. The two
 * measurement pages of the old set grew into one:
 *
 *     stored bit 0 summary   -> overview    (bit 0)
 *     stored bit 1 CO2       -> gases       (bit 2)  CO2 in ppm, VOC and NOx
 *     stored bit 2 PM        -> particles   (bit 1)  PM1.0 / 2.5 / 4.0 / 10
 *     stored bit 3 gas       -> gases       (bit 2)  CO2, VOC and NOx
 *     stored bit 4 climate   -> environment (bit 3)  temperature and humidity
 *     stored bit 5 noise     -> environment (bit 3)  sound level
 *
 * The CO2 bit goes to Gases and NOT to History even though History also shows
 * the CO2 number: Gases is where the current CO2 reading lives, and a device
 * whose legacy Gas page was switched off must still reach CO2. History is a
 * trend, not the reading.
 *
 * HISTORY AND SYSTEM ARE ALWAYS AVAILABLE. Neither has a stored bit: System
 * has no legacy equivalent at all, and History has no bit left once CO2 and Gas
 * are merged into Gases. Making both unconditional is also what keeps
 * load -> save -> load stable, which an "encoded to a bit that decodes back to
 * another page" rule would not be. The mask therefore controls four of the six
 * pages, and the two the user cannot switch off degrade rather than disappear:
 * History says "no data" when its window is empty, and diagnostics must never
 * be unreachable.
 *
 * A mask that selects none of the four controllable pages is written as the
 * legacy "all" instead of zero, and a stored zero is read back as "all": the
 * established fallback, applied in both directions so what is written is what
 * is read.
 */

// Number of pages, and therefore the width of the mask, in both layouts.
#define CFG_PAGE_COUNT 6

// Which set of pages a mask value refers to. See the boundary table above.
typedef enum {
    // The layout every firmware before the six-page redesign used, and the one
    // the NVS blob still holds.
    CFG_MASK_LEGACY = 0,

    // The layout of the current pages. What settings_t holds and what the web
    // panel and a current backup file use.
    CFG_MASK_RUNTIME
} cfg_mask_layout_t;

// Legacy stored layout -> current in-RAM layout. A stored zero -- "no pages",
// which no writer produces -- keeps the established fallback of every page.
uint8_t cfg_page_mask_decode(uint8_t stored);

// Current in-RAM layout -> legacy stored layout, for the single writer
// (settings_save()). Not a bijection: History and System have no stored bit, so
// a mask that selects nothing else is stored as the legacy "all" (the same
// fallback decode() applies), and every other page survives the round trip
// unchanged.
uint8_t cfg_page_mask_encode(uint8_t visible);

// Bring a mask that arrived in `layout` into the canonical runtime layout. This
// is the one entry point for values from outside (a restore file, an older
// backup, the panel form), so a value is never reinterpreted by accident. The
// canonical form is the one the blob round trip produces: the two
// always-available bits set, and either at least one controllable page or the
// all-pages fallback.
uint8_t cfg_page_mask_normalize(uint8_t value, cfg_mask_layout_t layout);

// Stable token naming a layout, for the backup file ("legacy" / "runtime").
const char *cfg_mask_layout_key(cfg_mask_layout_t layout);

// Parse a layout token. Anything unrecognised -- including a missing field,
// which is what every backup written before the six-page redesign looks like --
// is read as the legacy layout, because that is what those files hold.
cfg_mask_layout_t cfg_mask_layout_parse(const char *key);
