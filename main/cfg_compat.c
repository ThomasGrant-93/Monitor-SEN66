#include "cfg_compat.h"

#include <string.h>

cfg_verdict_t cfg_blob_verdict(uint32_t stored_version, size_t blob_len,
                               uint32_t running_version, size_t min_bytes,
                               size_t struct_bytes) {
    // The schema is checked first: a blob from a different schema has no
    // offsets that can be trusted, whatever its length.
    if (stored_version != running_version) {
        return CFG_VERDICT_VERSION;
    }

    if (blob_len < min_bytes || blob_len > struct_bytes) {
        return CFG_VERDICT_SIZE;
    }

    return CFG_VERDICT_OK;
}

bool cfg_blob_missing_tail(size_t blob_len, size_t struct_bytes) {
    return blob_len < struct_bytes;
}

const char *cfg_verdict_key(cfg_verdict_t verdict) {
    switch (verdict) {
    case CFG_VERDICT_OK:      return "ok";
    case CFG_VERDICT_VERSION: return "schema_mismatch";
    case CFG_VERDICT_SIZE:    return "bad_size";
    default:                  return "unknown";
    }
}

const char *cfg_verdict_text(cfg_verdict_t verdict) {
    switch (verdict) {
    case CFG_VERDICT_OK:
        return "the saved settings are compatible";
    case CFG_VERDICT_VERSION:
        return "the saved settings were written by a firmware with a different "
               "configuration schema; defaults are in use and nothing was "
               "deleted";
    case CFG_VERDICT_SIZE:
        return "the saved settings have a length this firmware cannot read; "
               "defaults are in use and nothing was deleted";
    default:
        return "unknown settings state";
    }
}

/* ------------------------------------------------------------ page mask ---
 * The layout and the reasoning are in cfg_compat.h. The two functions are
 * deliberately literal: a six-bit table with eight branches, small enough to
 * read against the comment, and exhaustive to test (64 stored values in, 64
 * current values out).
 */

#define CFG_PAGE_MASK_ALL ((uint8_t) ((1U << CFG_PAGE_COUNT) - 1U))

// Bits of the stored (legacy) layout.
#define CFG_LEGACY_SUMMARY 0x01U
#define CFG_LEGACY_CO2     0x02U
#define CFG_LEGACY_PM      0x04U
#define CFG_LEGACY_GAS     0x08U
#define CFG_LEGACY_CLIMATE 0x10U
#define CFG_LEGACY_NOISE   0x20U

// Bits of the current layout.
#define CFG_PAGE_OVERVIEW    0x01U
#define CFG_PAGE_PARTICLES   0x02U
#define CFG_PAGE_GASES       0x04U
#define CFG_PAGE_ENVIRONMENT 0x08U
#define CFG_PAGE_HISTORY     0x10U
#define CFG_PAGE_SYSTEM      0x20U

// The legacy "every page" value, used as the fallback in both directions.
#define CFG_LEGACY_ALL ((uint8_t) (CFG_LEGACY_SUMMARY | CFG_LEGACY_CO2 | \
                                   CFG_LEGACY_PM | CFG_LEGACY_GAS | \
                                   CFG_LEGACY_CLIMATE | CFG_LEGACY_NOISE))

uint8_t cfg_page_mask_decode(uint8_t stored) {
    stored &= CFG_PAGE_MASK_ALL;

    // Checked before the translation, not after: the always-available pages
    // make every result non-zero, so a later zero test would never fire and
    // "no pages" would silently become "history and system only".
    if (stored == 0U) {
        return CFG_PAGE_MASK_ALL;
    }

    uint8_t visible = 0U;

    if (stored & CFG_LEGACY_SUMMARY) {
        visible |= CFG_PAGE_OVERVIEW;
    }

    if (stored & CFG_LEGACY_PM) {
        visible |= CFG_PAGE_PARTICLES;
    }

    // Both of the pages that carried the SEN66's gas readings grew into the one
    // Gases page: CO2 in ppm plus the VOC and NOx indices. Mapping the CO2 bit
    // to History instead would leave a device that had turned the legacy Gas
    // page off with no way to see its CO2 reading at all.
    if (stored & (CFG_LEGACY_CO2 | CFG_LEGACY_GAS)) {
        visible |= CFG_PAGE_GASES;
    }

    if (stored & (CFG_LEGACY_CLIMATE | CFG_LEGACY_NOISE)) {
        visible |= CFG_PAGE_ENVIRONMENT;
    }

    // Always available. Neither has a stored bit an older firmware would get
    // wrong, and neither may become unreachable: History degrades to "no data"
    // and the diagnostics must always be one page away.
    visible |= CFG_PAGE_HISTORY | CFG_PAGE_SYSTEM;

    return visible;
}

uint8_t cfg_page_mask_encode(uint8_t visible) {
    visible &= CFG_PAGE_MASK_ALL;

    uint8_t stored = 0U;

    if (visible & CFG_PAGE_OVERVIEW) {
        stored |= CFG_LEGACY_SUMMARY;
    }

    if (visible & CFG_PAGE_PARTICLES) {
        stored |= CFG_LEGACY_PM;
    }

    if (visible & CFG_PAGE_GASES) {
        // Both legacy bits, so the pages a user of the older firmware would
        // reach are the ones holding the current CO2, VOC and NOx readings.
        // Where decode() merges two bits into one page, encode() has to light
        // both of them up again.
        stored |= CFG_LEGACY_CO2 | CFG_LEGACY_GAS;
    }

    if (visible & CFG_PAGE_ENVIRONMENT) {
        // Both legacy bits, for the same reason: climate and noise are the two
        // pages the environment page was built from.
        stored |= CFG_LEGACY_CLIMATE | CFG_LEGACY_NOISE;
    }

    // CFG_PAGE_HISTORY and CFG_PAGE_SYSTEM have no stored bit: they are always
    // available. Ignoring them here is exactly what keeps the round trip
    // stable, because decode() adds both of them back.
    //
    // A value that selects none of the four controllable pages would be stored
    // as zero, which reads back as "every page" (the fallback decode()
    // applies). Storing the legacy "all" instead keeps the two directions
    // consistent: what is written is what is read back.
    if (stored == 0U) {
        stored = CFG_LEGACY_ALL;
    }

    return stored;
}

uint8_t cfg_page_mask_normalize(uint8_t value, cfg_mask_layout_t layout) {
    if (layout == CFG_MASK_LEGACY) {
        return cfg_page_mask_decode(value);
    }

    // Runtime input still has to be brought into canonical form: the mask the
    // panel or a current backup carries may or may not set the two
    // always-available bits, and may select none of the four controllable
    // pages. decode(encode(x)) is exactly the form the blob round trip
    // produces, so a restored mask and a rebooted one cannot disagree -- and it
    // is idempotent, so normalising twice changes nothing.
    return cfg_page_mask_decode(cfg_page_mask_encode(value));
}

const char *cfg_mask_layout_key(cfg_mask_layout_t layout) {
    return layout == CFG_MASK_RUNTIME ? "runtime" : "legacy";
}

cfg_mask_layout_t cfg_mask_layout_parse(const char *key) {
    if (key != NULL && strcmp(key, "runtime") == 0) {
        return CFG_MASK_RUNTIME;
    }

    // Everything else, including a missing field: the value came from a file
    // written before the layouts were named, and those hold legacy values.
    return CFG_MASK_LEGACY;
}
