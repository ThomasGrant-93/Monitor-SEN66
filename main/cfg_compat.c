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
