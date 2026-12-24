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
