/*
 * Host tests for the air quality classification (main/air.c) and the history
 * window (main/history.c). Both are pure -- no ESP-IDF, no LVGL, no board -- so
 * the two behaviours the UI depends on are checked here:
 *
 *   * the overall air quality must not be suppressed when CO2 is missing. The
 *     Overview page used to blank its advice whenever CO2 was unavailable,
 *     hiding a valid PM2.5 / VOC / NOx classification. air_overall() already
 *     ignores metrics with no level, and this pins that down.
 *
 *   * "valid_count == points" really means a complete window, and every other
 *     combination of startup fill, partial fill, internal gap, trailing gap and
 *     a stale current reading maps to the documented state -- and a series with
 *     at least one valid point is NEVER reported as "no data".
 *
 * The window-state function is the one ui.c paints, so a regression in the
 * History page's word fails here without a screen.
 */

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "air.h"
#include "history.h"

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

// The number of points the History chart draws. Kept in step with ui.c by hand;
// the tests below use it as the width of the window, so a drift shows up as a
// failing expectation rather than as a silently different meaning.
#define POINTS 60

/* ------------------------------------------------------ air classification */

// A sample with everything unavailable, ready to have metrics filled in.
static air_sample_t bare_sample(void) {
    air_sample_t s;
    air_sample_clear(&s);

    // A sample that carries at least one air quality reading is "valid": that
    // is what gates the overall level.
    s.valid = true;

    return s;
}

// The Overview page must classify what it can, from whatever is present. These
// are the scenarios the requirement names, checked against air_overall() and
// air_overall_driver() -- the two calls the page actually makes.
static void test_overall_without_co2(void) {
    printf("overview: a missing CO2 never hides the other metrics\n");

    // PM2.5 elevated, CO2 absent. 30 ug/m3 is in the third band (25..50).
    {
        air_sample_t s = bare_sample();
        s.v[AIR_PM25] = 30.0f;

        CHECK(air_overall(&s) == AIR_LVL_POOR,
              "PM2.5 alone classifies (got %d)", (int) air_overall(&s));
        CHECK(air_overall_driver(&s) == AIR_PM25,
              "and PM2.5 is the driver");
    }

    // VOC elevated (200 is in the second band, 150..250).
    {
        air_sample_t s = bare_sample();
        s.v[AIR_VOC] = 200.0f;

        CHECK(air_overall(&s) == AIR_LVL_FAIR,
              "VOC alone classifies (got %d)", (int) air_overall(&s));
        CHECK(air_overall_driver(&s) == AIR_VOC, "and VOC is the driver");
    }

    // NOx elevated (350 is in the fourth band, 300..400).
    {
        air_sample_t s = bare_sample();
        s.v[AIR_NOX] = 350.0f;

        CHECK(air_overall(&s) == AIR_LVL_POOR,
              "NOx alone classifies (got %d)", (int) air_overall(&s));
        CHECK(air_overall_driver(&s) == AIR_NOX, "and NOx is the driver");
    }

    // CO2 present, everything else absent: the mirror, and the case the page's
    // numbers are built around.
    {
        air_sample_t s = bare_sample();
        s.v[AIR_CO2] = 1200.0f;

        CHECK(air_overall(&s) == AIR_LVL_MODERATE,
              "CO2 alone classifies (got %d)", (int) air_overall(&s));
        CHECK(air_overall_driver(&s) == AIR_CO2, "and CO2 is the driver");
    }

    // Anything at all unavailable: the truly empty case, which the page shows
    // as "waiting", not as a blank driven by CO2.
    {
        air_sample_t s = bare_sample();

        CHECK(air_overall(&s) == AIR_LVL_UNKNOWN,
              "nothing available is UNKNOWN");
        CHECK(air_overall_driver(&s) == AIR_METRIC_UNKNOWN,
              "and has no driver");
    }

    // An invalid sample is UNKNOWN whatever the fields say: the sensor has not
    // produced a reading yet.
    {
        air_sample_t s = bare_sample();
        s.valid = false;
        s.v[AIR_PM25] = 30.0f;

        CHECK(air_overall(&s) == AIR_LVL_UNKNOWN,
              "an invalid sample is UNKNOWN even with values in it");
        CHECK(air_overall_driver(&s) == AIR_METRIC_UNKNOWN,
              "and has no driver");
    }
}

// The microphone is a subsystem of its own: a fresh noise reading must not be
// turned into an air quality classification, and must not be lost either.
static void test_noise_is_independent(void) {
    printf("overview: noise is never part of the air quality level\n");

    air_sample_t s = bare_sample();
    s.v[AIR_NOISE] = 80.0f; // louder than the worst band

    CHECK(air_overall(&s) == AIR_LVL_UNKNOWN,
          "loud noise alone does not classify the air");
    CHECK(air_overall_driver(&s) == AIR_METRIC_UNKNOWN,
          "and does not become the driver");
    CHECK(isfinite(s.v[AIR_NOISE]), "the noise reading is still there");
}

// The stale decision belongs to app_main.c / ui.c (age_s vs stale_after_s), but
// the classification input is air_overall() and it must be independent of it:
// the same sample classifies the same whether or not the caller thinks it is
// stale. This pins the split that the Overview fix relies on.
static void test_classification_is_age_independent(void) {
    printf("overview: classification does not depend on the age field\n");

    air_sample_t s = bare_sample();
    s.v[AIR_PM25] = 30.0f;

    const air_level_t before = air_overall(&s);
    s.age_s = 3600;

    CHECK(air_overall(&s) == before,
          "a sample classifies the same at any age (the staleness gate is the "
          "caller's)");
}

/* ---------------------------------------------------------- history window */

static air_sample_t good_sample(float co2, float pm25) {
    air_sample_t s;

    air_sample_clear(&s);
    s.valid = true;
    s.v[AIR_CO2] = co2;
    s.v[AIR_PM25] = pm25;

    return s;
}

// Push `n` consecutive slots starting at `base`, optionally leaving a metric
// out of every slot.
static void fill(air_history_t *h, int n, time_t base, float co2, float pm25) {
    for (int i = 0; i < n; i++) {
        air_sample_t s = good_sample(co2, pm25);
        air_history_push(h, &s, base + (time_t) i * 60);
    }
}

static void test_history_window_states(void) {
    printf("history: startup, partial, gaps and a complete window\n");

    const uint32_t span = (uint32_t) POINTS * 60U;
    float out[POINTS];

    // Empty: no push at all. Nothing in the window and nothing current.
    {
        air_history_t h;
        air_history_init(&h, 60);

        const int valid = air_history_series(&h, AIR_CO2, span, out, POINTS);
        CHECK(valid == 0, "an untouched history has no points (got %d)", valid);
        CHECK(air_history_window_state(valid, POINTS, false, false) ==
              AIR_WIN_UNAVAILABLE, "and is UNAVAILABLE, not GAP");
    }

    // Startup: one reading. The window is nearly empty but the reading is
    // current, so the series is PARTIAL -- a real value with a mostly empty
    // window, never "no data".
    {
        air_history_t h;
        air_history_init(&h, 60);
        fill(&h, 1, 1000000, 800, 5);

        const int valid = air_history_series(&h, AIR_CO2, span, out, POINTS);
        CHECK(valid == 1, "one reading is one point (got %d)", valid);
        CHECK(air_history_window_state(valid, POINTS, true, false) ==
              AIR_WIN_PARTIAL, "a single reading is PARTIAL, not no data");
    }

    // Partial fill: 30 of 60.
    {
        air_history_t h;
        air_history_init(&h, 60);
        fill(&h, 30, 1000000, 800, 5);

        const int valid = air_history_series(&h, AIR_CO2, span, out, POINTS);
        CHECK(valid == 30, "30 slots are 30 points (got %d)", valid);
        CHECK(air_history_window_state(valid, POINTS, true, false) ==
              AIR_WIN_PARTIAL, "a half-filled window is PARTIAL");
    }

    // A full window: exactly POINTS valid points. This is the definition of
    // "complete" the state word uses.
    {
        air_history_t h;
        air_history_init(&h, 60);
        fill(&h, POINTS, 1000000, 800, 5);

        const int valid = air_history_series(&h, AIR_CO2, span, out, POINTS);
        CHECK(valid == POINTS, "a full window is %d points (got %d)", POINTS,
              valid);
        CHECK(air_history_window_state(valid, POINTS, true, false) ==
              AIR_WIN_COMPLETE, "and is COMPLETE");
        CHECK(air_history_window_state(valid, POINTS, true, true) ==
              AIR_WIN_STALE, "and a stale reading is STALE");

        // No current reading for this metric while the window is full: the word
        // describes the window, and the window is complete. "This reading is
        // missing right now" is the readout's job (it shows --), not the state
        // word's: the line the word sits next to is unbroken.
        CHECK(air_history_window_state(valid, POINTS, false, false) ==
              AIR_WIN_COMPLETE, "a full window is COMPLETE with or without a "
                                "current reading");
    }

    // Internal gap: one slot in the middle never got a measurement. 59 of 60,
    // so the window is PARTIAL and the range ignores the hole.
    {
        air_history_t h;
        air_history_init(&h, 60);

        const time_t base = 1000000;
        for (int i = 0; i < POINTS; i++) {
            if (i == 30) {
                air_history_push(&h, NULL, base + (time_t) i * 60);
                continue;
            }
            air_sample_t s = good_sample(800, 5);
            air_history_push(&h, &s, base + (time_t) i * 60);
        }

        const int valid = air_history_series(&h, AIR_CO2, span, out, POINTS);
        CHECK(valid == POINTS - 1, "one hole leaves 59 points (got %d)", valid);
        CHECK(air_history_window_state(valid, POINTS, true, false) ==
              AIR_WIN_PARTIAL, "a window with a hole is PARTIAL");

        float lo;
        float hi;
        CHECK(air_history_range(&h, AIR_CO2, span, &lo, &hi),
              "the window still has a range");
        CHECK(lo == 800.0f && hi == 800.0f,
              "the hole is not a zero in the range (%f..%f)", lo, hi);
    }

    // Trailing gap: a full window, then five slots with nothing current. The
    // oldest five fall out of the window; the newest five are empty, so 55.
    {
        air_history_t h;
        air_history_init(&h, 60);

        const time_t base = 1000000;
        fill(&h, POINTS, base, 800, 5);

        for (int i = 0; i < 5; i++) {
            air_history_push(&h, NULL,
                             base + (time_t) (POINTS + i) * 60);
        }

        const int valid = air_history_series(&h, AIR_CO2, span, out, POINTS);
        CHECK(valid == POINTS - 5, "five empty trailing slots leave 55 (got %d)",
              valid);
        CHECK(air_history_window_state(valid, POINTS, true, false) ==
              AIR_WIN_PARTIAL, "with a current reading it is PARTIAL");
        // The trailing gap is the window's own defect, so it reads PARTIAL
        // whether or not the metric has a current reading: an unbroken-looking
        // word over a line that stops five points early would be the lie.
        CHECK(air_history_window_state(valid, POINTS, false, false) ==
              AIR_WIN_PARTIAL, "and it is PARTIAL without one too");
    }
}

// The two series on the History page are independent: one can be complete while
// the other has a hole, and each gets its own state.
static void test_history_series_are_independent(void) {
    printf("history: CO2 and PM2.5 fail independently\n");

    const uint32_t span = (uint32_t) POINTS * 60U;
    float out[POINTS];

    air_history_t h;
    air_history_init(&h, 60);

    const time_t base = 1000000;

    for (int i = 0; i < POINTS; i++) {
        // CO2 in every slot; PM2.5 only in the first half.
        air_sample_t s = good_sample(800, NAN);

        if (i < POINTS / 2) {
            s.v[AIR_PM25] = 5.0f;
        }

        air_history_push(&h, &s, base + (time_t) i * 60);
    }

    const int valid_co2 = air_history_series(&h, AIR_CO2, span, out, POINTS);
    const int valid_pm = air_history_series(&h, AIR_PM25, span, out, POINTS);

    CHECK(valid_co2 == POINTS, "CO2 is complete (got %d)", valid_co2);
    CHECK(valid_pm == POINTS / 2, "PM2.5 filled half the window (got %d)",
          valid_pm);

    // The page derives one state per series, so the same window reads two ways.
    CHECK(air_history_window_state(valid_co2, POINTS, true, false) ==
          AIR_WIN_COMPLETE, "CO2 reads COMPLETE");
    CHECK(air_history_window_state(valid_pm, POINTS, true, false) ==
          AIR_WIN_PARTIAL, "PM2.5 reads PARTIAL");
}

// The pure state function itself: total over its domain, and the one property
// that matters -- a series with a valid point is never said to have no data.
static void test_window_state_is_total(void) {
    printf("history: the state function never calls a valid series empty\n");

    static const int valids[] = {-1, 0, 1, 30, POINTS - 1, POINTS, POINTS + 5};

    for (size_t v = 0; v < sizeof(valids) / sizeof(valids[0]); v++) {
        for (int live = 0; live < 2; live++) {
            for (int stale = 0; stale < 2; stale++) {
                const air_window_state_t st = air_history_window_state(
                        valids[v], POINTS, live != 0, stale != 0);

                // Boundary: a valid series (1..POINTS points) is never
                // UNAVAILABLE, and when live is false it is not GAP either --
                // there is data to draw, so "no data" would be a lie.
                if (valids[v] >= 1) {
                    CHECK(st != AIR_WIN_UNAVAILABLE,
                          "valid=%d live=%d is never UNAVAILABLE", valids[v],
                          live);
                }

                // stale is about the reading and wins over the window counts.
                if (stale != 0 && !(live == 0 && valids[v] <= 0)) {
                    CHECK(st == AIR_WIN_STALE,
                          "valid=%d stale=1 is STALE", valids[v]);
                }
            }
        }
    }

    // A degenerate point count is clamped, not divided by: one point, one
    // valid point, is complete.
    CHECK(air_history_window_state(1, 0, true, false) == AIR_WIN_COMPLETE,
          "a zero point count is treated as one");
    CHECK(air_history_window_state(0, 0, true, false) == AIR_WIN_GAP,
          "a current reading with no points is GAP");
    CHECK(air_history_window_state(POINTS + 5, POINTS, true, false) ==
          AIR_WIN_COMPLETE, "more valid points than points is clamped");
    CHECK(air_history_window_state(-3, POINTS, true, false) == AIR_WIN_GAP,
          "a negative count is clamped to zero");
}

int main(void) {
    printf("air and history tests\n");

    test_overall_without_co2();
    test_noise_is_independent();
    test_classification_is_age_independent();
    test_history_window_states();
    test_history_series_are_independent();
    test_window_state_is_total();

    printf("%d checks, %d failures\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
