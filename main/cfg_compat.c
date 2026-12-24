#include "cfg_compat.h"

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

uint8_t cfg_page_mask_decode(uint8_t stored) {
    stored &= CFG_PAGE_MASK_ALL;

    // Checked before the translation, not after: the two always-available
    // pages make every result non-zero, so a later zero test would never fire
    // and "no pages" would silently become "history and system only".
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

    if (stored & CFG_LEGACY_GAS) {
        visible |= CFG_PAGE_GASES;
    }

    if (stored & (CFG_LEGACY_CLIMATE | CFG_LEGACY_NOISE)) {
        visible |= CFG_PAGE_ENVIRONMENT;
    }

    if (stored & CFG_LEGACY_CO2) {
        visible |= CFG_PAGE_HISTORY;
    }

    // Always available: diagnostics must never be unreachable, and there is no
    // stored bit that means "system" to an older firmware.
    visible |= CFG_PAGE_SYSTEM;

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
        stored |= CFG_LEGACY_GAS;
    }

    if (visible & CFG_PAGE_ENVIRONMENT) {
        // Both legacy bits, so an older firmware that reads this blob shows
        // the climate and the noise page -- the two pages the environment
        // page was built from.
        stored |= CFG_LEGACY_CLIMATE | CFG_LEGACY_NOISE;
    }

    if (visible & CFG_PAGE_HISTORY) {
        stored |= CFG_LEGACY_CO2;
    }

    // CFG_PAGE_SYSTEM has no stored bit: it is always available.
    //
    // A value that selects nothing but the always-available pages would be
    // stored as zero, which reads back as "every page" (the fallback decode()
    // applies). Storing the legacy "all" instead keeps the two directions
    // consistent: what is written is what is read back.
    if (stored == 0U) {
        stored = (uint8_t) (CFG_LEGACY_SUMMARY | CFG_LEGACY_CO2 |
                            CFG_LEGACY_PM | CFG_LEGACY_GAS |
                            CFG_LEGACY_CLIMATE | CFG_LEGACY_NOISE);
    }

    return stored;
}
