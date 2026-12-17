#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "air.h"

// -----------------------------------------------------------------------------
// Air quality history
//
// Circular in-memory history.
//
// Default configuration:
//   1440 slots
//   60 seconds per slot
//   24 hours of history
//
// Each slot stores the average value of all valid measurements received
// during that time interval. Values are stored as scaled int16_t values.
//
// The history is indexed by absolute Unix time (epoch / slot_seconds).
// Clock corrections therefore do not shift individual measurements.
//
// The current slot is accumulated separately and exposes a partial average.
// Empty intervals are represented by NAN when reading the history.
// -----------------------------------------------------------------------------

#define AIR_HIST_SLOTS 1440

typedef struct {
    // Historical values, indexed by metric and circular buffer position.
    // INT16_MIN represents an empty slot.
    int16_t v[AIR_METRIC_COUNT][AIR_HIST_SLOTS];

    // Accumulated sum for the current slot.
    // When nacc reaches UINT16_MAX, acc maintains a saturated-count
    // running mean to avoid counter overflow.
    float acc[AIR_METRIC_COUNT];

    // Number of samples accumulated for each metric in the current slot.
    uint16_t nacc[AIR_METRIC_COUNT];

    // Duration of one history slot, in seconds.
    uint32_t slot_seconds;

    // Absolute Unix time slot currently being accumulated.
    // -1 means that no timestamp has been received yet.
    int64_t cur_slot;

    // Circular buffer position corresponding to the current slot.
    uint16_t head;

    // Number of completed time slots represented in the history.
    // Capped at AIR_HIST_SLOTS.
    uint32_t filled;
} air_history_t;

// -----------------------------------------------------------------------------
// Public API
// -----------------------------------------------------------------------------

/**
 * @brief Initialize or reset the history.
 *
 * All historical values are initialized as empty.
 *
 * @param h History instance.
 * @param slot_seconds Duration of each slot in seconds.
 *                     Zero selects the default of 60 seconds.
 */
void air_history_init(air_history_t *h, uint32_t slot_seconds);

/**
 * @brief Add a measurement and advance the history timeline.
 *
 * The current time slot is updated even when the sample is NULL or invalid.
 * This allows missing measurements to appear as gaps in the history.
 *
 * Call periodically, including when the sensor is unavailable.
 *
 * @param h History instance.
 * @param s Measurement sample, or NULL to advance time without adding data.
 * @param now Current Unix timestamp.
 */
void air_history_push(
    air_history_t *h,
    const air_sample_t *s,
    time_t now
);

/**
 * @brief Get a time series covering the requested history window.
 *
 * Output points are ordered from oldest to newest.
 * Missing intervals are represented by NAN.
 *
 * When the output contains more points than the requested number of
 * time slots, slot values are repeated to fill the output resolution.
 * When there are fewer output points, consecutive slots are averaged.
 *
 * @param h History instance.
 * @param m Metric to retrieve.
 * @param span_seconds Requested time window in seconds.
 * @param out Output array.
 * @param out_len Number of output points.
 *
 * @return Number of output points containing valid data.
 *         Zero if the arguments are invalid or no data is available.
 */
int air_history_series(
    const air_history_t *h,
    air_metric_t m,
    uint32_t span_seconds,
    float *out,
    int out_len
);

/**
 * @brief Get the minimum and maximum values in a history window.
 *
 * Empty intervals are ignored.
 *
 * @param h History instance.
 * @param m Metric to inspect.
 * @param span_seconds Requested time window in seconds.
 * @param out_min Output minimum value.
 * @param out_max Output maximum value.
 *
 * @return true if at least one valid value exists, false otherwise.
 */
bool air_history_range(
    const air_history_t *h,
    air_metric_t m,
    uint32_t span_seconds,
    float *out_min,
    float *out_max
);
