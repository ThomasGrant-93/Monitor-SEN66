#include "history.h"

#include <limits.h>
#include <math.h>
#include <string.h>

// INT16_MIN is reserved as the empty-slot marker.
#define HIST_EMPTY INT16_MIN

// -----------------------------------------------------------------------------
// Internal helpers
// -----------------------------------------------------------------------------

// Storage scale for each metric.
//
// CO2 is stored without scaling because multiplying it by 10 could exceed
// the int16_t range. Other metrics retain one decimal place.
static float hist_scale(air_metric_t metric) {
    return metric == AIR_CO2 ? 1.0f : 10.0f;
}

// Clear all accumulated values for the current slot.
static void clear_accumulator(air_history_t *h) {
    memset(h->acc, 0, sizeof(h->acc));
    memset(h->nacc, 0, sizeof(h->nacc));
}

// Clear all completed historical slots.
static void clear_slots(air_history_t *h) {
    for (int m = 0; m < AIR_METRIC_COUNT; m++) {
        for (int i = 0; i < AIR_HIST_SLOTS; i++) {
            h->v[m][i] = HIST_EMPTY;
        }
    }
}

// Clamp a metric to the range representable by the history storage.
static float clamp_for_storage(air_metric_t metric, float value) {
    const float scale = hist_scale(metric);
    const float limit = 32767.0f / scale;

    if (value > limit) {
        return limit;
    }

    if (value < -limit) {
        return -limit;
    }

    return value;
}

// Convert a floating-point value into the internal int16_t representation.
static int16_t to_raw(air_metric_t metric, float value) {
    if (!isfinite(value)) {
        return HIST_EMPTY;
    }

    const float scaled = clamp_for_storage(metric, value) *
                         hist_scale(metric);

    return (int16_t) lrintf(scaled);
}

// Convert an internal value back to float.
static float from_raw(air_metric_t metric, int16_t raw) {
    if (raw == HIST_EMPTY) {
        return NAN;
    }

    return (float) raw / hist_scale(metric);
}

// Calculate the number of slots required to cover the requested time span.
//
// Rounds up so a partial slot at the beginning of the window is included.
static int span_slot_count(
    const air_history_t *h,
    uint32_t span_seconds) {
    if (h == NULL || h->slot_seconds == 0) {
        return 0;
    }

    uint64_t slots;

    if (span_seconds == 0) {
        slots = 1;
    } else {
        slots =
                ((uint64_t) span_seconds + h->slot_seconds - 1) /
                h->slot_seconds;
    }

    if (slots < 1) {
        slots = 1;
    }

    if (slots > AIR_HIST_SLOTS) {
        slots = AIR_HIST_SLOTS;
    }

    return (int) slots;
}

// -----------------------------------------------------------------------------
// Slot accumulation
// -----------------------------------------------------------------------------

// Commit the current slot into the circular buffer and reset accumulators.
static void commit(air_history_t *h) {
    for (int m = 0; m < AIR_METRIC_COUNT; m++) {
        if (h->nacc[m] > 0) {
            const float average =
                    h->acc[m] / (float) h->nacc[m];

            h->v[m][h->head] = to_raw(
                (air_metric_t) m,
                average
            );
        } else {
            h->v[m][h->head] = HIST_EMPTY;
        }

        h->acc[m] = 0.0f;
        h->nacc[m] = 0;
    }

    if (h->filled < AIR_HIST_SLOTS) {
        h->filled++;
    }
}

// Add a single valid metric value to the current slot.
//
// Values are clamped before accumulation to guarantee that the sum remains
// finite and representable. The counter is protected against uint16_t
// overflow by maintaining a running mean once it reaches UINT16_MAX.
static void accumulate_metric(
    air_history_t *h,
    air_metric_t metric,
    float value) {
    if (!isfinite(value)) {
        return;
    }

    value = clamp_for_storage(metric, value);

    const uint16_t count = h->nacc[metric];

    if (count < UINT16_MAX) {
        h->acc[metric] += value;
        h->nacc[metric] = (uint16_t) (count + 1);
    } else {
        // Keep the count saturated and update the running mean.
        const float mean = h->acc[metric] / (float) count;

        h->acc[metric] += value - mean;
    }
}

// -----------------------------------------------------------------------------
// Initialization
// -----------------------------------------------------------------------------

void air_history_init(air_history_t *h, uint32_t slot_seconds) {
    if (h == NULL) {
        return;
    }

    memset(h, 0, sizeof(*h));

    h->slot_seconds = slot_seconds != 0 ? slot_seconds : 60;
    h->cur_slot = -1;
    h->head = 0;
    h->filled = 0;

    clear_slots(h);
}

// -----------------------------------------------------------------------------
// History update
// -----------------------------------------------------------------------------

void air_history_push(
    air_history_t *h,
    const air_sample_t *s,
    time_t now) {
    if (h == NULL || h->slot_seconds == 0) {
        return;
    }

    const int64_t timestamp = (int64_t) now;

    // Negative Unix timestamps are not supported by this history.
    if (timestamp < 0) {
        return;
    }

    const int64_t slot =
            timestamp / (int64_t) h->slot_seconds;

    // First timestamp received.
    if (h->cur_slot < 0) {
        h->cur_slot = slot;
        h->head = 0;
    }

    // Clock moved backwards, for example after NTP synchronization.
    // Reset instead of mixing measurements from different time periods.
    else if (slot < h->cur_slot) {
        const uint32_t interval = h->slot_seconds;

        air_history_init(h, interval);

        h->cur_slot = slot;
        h->head = 0;
    }

    // Advance the circular buffer when one or more slots have elapsed.
    else if (slot > h->cur_slot) {
        const uint64_t gap =
                (uint64_t) (slot - h->cur_slot);

        if (gap > AIR_HIST_SLOTS) {
            // The previous history is older than the retained time window.
            // All slots before the new current slot are now empty.
            clear_slots(h);
            clear_accumulator(h);

            h->head = 0;
            h->filled = AIR_HIST_SLOTS;
            h->cur_slot = slot;
        } else {
            // Commit the old current slot and create empty slots for
            // every elapsed interval without measurements.
            for (uint64_t i = 0; i < gap; i++) {
                commit(h);

                h->head = (uint16_t) (
                    (h->head + 1) % AIR_HIST_SLOTS
                );
            }

            h->cur_slot = slot;
        }
    }

    // The timeline has already advanced, even when the sample carries no
    // measurement. Each metric is accepted or skipped individually by
    // accumulate_metric() depending on whether its value is finite, so a
    // sample that only carries noise still records noise while the air
    // quality metrics remain gaps.
    if (s == NULL) {
        return;
    }

    for (int m = 0; m < AIR_METRIC_COUNT; m++) {
        accumulate_metric(
            h,
            (air_metric_t) m,
            s->v[m]
        );
    }
}

// -----------------------------------------------------------------------------
// Slot lookup
// -----------------------------------------------------------------------------

// Retrieve a value from an absolute time slot.
//
// The current slot is returned as a partial average from the accumulators.
// Completed slots are read from the circular buffer.
//
// NAN is returned when the slot is empty or outside the retained history.
static float slot_value(
    const air_history_t *h,
    air_metric_t metric,
    int64_t slot) {
    if (h == NULL ||
        (unsigned) metric >= AIR_METRIC_COUNT ||
        h->cur_slot < 0 ||
        h->slot_seconds == 0 ||
        h->head >= AIR_HIST_SLOTS) {
        return NAN;
    }

    const int64_t back = h->cur_slot - slot;

    // Future slots are not available.
    if (back < 0) {
        return NAN;
    }

    // The history window includes the current partial slot and
    // AIR_HIST_SLOTS - 1 previous slots.
    if (back >= AIR_HIST_SLOTS) {
        return NAN;
    }

    // Do not expose uninitialized slots from before the history started.
    if (back > (int64_t) h->filled) {
        return NAN;
    }

    // Current slot: return the partial average.
    if (back == 0) {
        if (h->nacc[metric] == 0) {
            return NAN;
        }

        const float average =
                h->acc[metric] / (float) h->nacc[metric];

        return isfinite(average) ? average : NAN;
    }

    // Completed slot: resolve its circular buffer position.
    int index = (int) h->head - (int) back;

    if (index < 0) {
        index += AIR_HIST_SLOTS;
    }

    return from_raw(
        metric,
        h->v[metric][index]
    );
}

// -----------------------------------------------------------------------------
// Time series
// -----------------------------------------------------------------------------

int air_history_series(
    const air_history_t *h,
    air_metric_t metric,
    uint32_t span_seconds,
    float *out,
    int out_len) {
    if (out == NULL || out_len <= 0) {
        return 0;
    }

    // Initialize the whole output so all missing intervals are represented
    // by NAN, including when the input arguments are invalid.
    for (int i = 0; i < out_len; i++) {
        out[i] = NAN;
    }

    if (h == NULL ||
        (unsigned) metric >= AIR_METRIC_COUNT ||
        h->cur_slot < 0 ||
        h->slot_seconds == 0) {
        return 0;
    }

    const int span_slots = span_slot_count(
        h,
        span_seconds
    );

    if (span_slots <= 0) {
        return 0;
    }

    int found = 0;

    for (int i = 0; i < out_len; i++) {
        float sum = 0.0f;
        int count = 0;

        if (span_slots >= out_len) {
            // Lower output resolution than the history:
            // average the slots assigned to this output point.
            const int lo = (int) (
                (uint64_t) span_slots * (uint64_t) i /
                (uint64_t) out_len
            );

            const int hi = (int) (
                (uint64_t) span_slots * (uint64_t) (i + 1) /
                (uint64_t) out_len
            );

            for (int k = lo; k < hi; k++) {
                // Output index zero represents the oldest slot.
                const int64_t slot =
                        h->cur_slot - (span_slots - 1 - k);

                const float value = slot_value(
                    h,
                    metric,
                    slot
                );

                if (!isfinite(value)) {
                    continue;
                }

                sum += value;
                count++;
            }
        } else {
            // Higher output resolution than the history:
            // map each output point to the nearest slot center.
            // Multiple output points may reference the same slot.
            const uint64_t numerator =
                    (2ULL * (uint64_t) i + 1ULL) *
                    (uint64_t) span_slots;

            const uint64_t denominator =
                    2ULL * (uint64_t) out_len;

            const int k = (int) (numerator / denominator);

            const int64_t slot =
                    h->cur_slot - (span_slots - 1 - k);

            const float value = slot_value(
                h,
                metric,
                slot
            );

            if (isfinite(value)) {
                sum = value;
                count = 1;
            }
        }

        if (count > 0) {
            out[i] = sum / (float) count;
            found++;
        }
    }

    return found;
}

// -----------------------------------------------------------------------------
// History range
// -----------------------------------------------------------------------------

bool air_history_range(
    const air_history_t *h,
    air_metric_t metric,
    uint32_t span_seconds,
    float *out_min,
    float *out_max) {
    if (out_min != NULL) {
        *out_min = NAN;
    }

    if (out_max != NULL) {
        *out_max = NAN;
    }

    if (h == NULL ||
        (unsigned) metric >= AIR_METRIC_COUNT ||
        out_min == NULL ||
        out_max == NULL ||
        h->cur_slot < 0 ||
        h->slot_seconds == 0) {
        return false;
    }

    const int span_slots = span_slot_count(
        h,
        span_seconds
    );

    if (span_slots <= 0) {
        return false;
    }

    float min_value = INFINITY;
    float max_value = -INFINITY;

    for (int k = 0; k < span_slots; k++) {
        const int64_t slot = h->cur_slot - k;

        const float value = slot_value(
            h,
            metric,
            slot
        );

        if (!isfinite(value)) {
            continue;
        }

        if (value < min_value) {
            min_value = value;
        }

        if (value > max_value) {
            max_value = value;
        }
    }

    if (!isfinite(min_value) || !isfinite(max_value)) {
        return false;
    }

    *out_min = min_value;
    *out_max = max_value;

    return true;
}

// -----------------------------------------------------------------------------
// Window state
// -----------------------------------------------------------------------------

air_window_state_t air_history_window_state(int valid, int points, bool live,
                                            bool stale) {
    // Clamp so a caller cannot pass a state that does not exist: the chart
    // draws `points` points and at most that many can carry a value.
    if (points <= 0) {
        points = 1;
    }

    if (valid < 0) {
        valid = 0;
    } else if (valid > points) {
        valid = points;
    }

    // Nothing current and nothing stored: the source is not reporting at all.
    if (!live && valid == 0) {
        return AIR_WIN_UNAVAILABLE;
    }

    // A stale reading is about the reading, not the window: the stored samples
    // are what they are and the line still draws them.
    if (stale) {
        return AIR_WIN_STALE;
    }

    // A current reading but an empty window.
    if (valid == 0) {
        return AIR_WIN_GAP;
    }

    // Some points but not all: startup, or a gap inside the window. Never
    // "no data", because there is data.
    if (valid < points) {
        return AIR_WIN_PARTIAL;
    }

    return AIR_WIN_COMPLETE;
}
