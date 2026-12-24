/*
 * Host tests for the AMOLED care policy (main/oled_care.c).
 *
 * The module is pure C with no ESP-IDF and no LVGL, so these tests run on the
 * development machine with `make test` and no board attached.
 *
 * What is NOT here: the pixel geometry of the real UI (that needs LVGL; the
 * simulator checks it with --border-check) and the flash migration of the
 * settings blob (that needs NVS). Those two are verified by hand and the
 * recipes are in CLAUDE.md.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oled_care.h"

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

static oled_care_config_t balanced(void) {
    return oled_care_default_config();
}

static oled_care_decision_t update(oled_care_t *oc, oled_care_state_t state,
                                   uint32_t now_ms) {
    oled_care_decision_t d = {0};

    oled_care_update(oc, state, now_ms, &d);

    return d;
}

// -----------------------------------------------------------------------------
// Pixel shifting
// -----------------------------------------------------------------------------

static void test_shift_initial_and_interval(void) {
    printf("shift: initial position and interval\n");

    oled_care_config_t cfg = balanced();
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    oled_care_stats_t st;
    oled_care_get_stats(&oc, &st);

    CHECK(st.offset.x == 0 && st.offset.y == 0, "initial offset must be (0,0)");
    CHECK(st.shifts == 0, "no shifts at startup");

    // Just before the interval: nothing, however many ticks happen.
    for (uint32_t t = 1000; t < 300000; t += 1000) {
        oled_care_decision_t d = update(&oc, OLED_CARE_STATE_ACTIVE, t);

        CHECK(!d.offset_changed || t >= 300000,
              "unexpected shift at %u ms", t);
    }

    oled_care_get_stats(&oc, &st);

    CHECK(st.shifts == 0, "no shift before %us, got %u",
          (unsigned) OLED_CARE_SHIFT_INTERVAL_DEFAULT_S, (unsigned) st.shifts);
    CHECK(st.offset.x == 0 && st.offset.y == 0, "still at the origin");

    // At the interval: exactly one shift, to the second position.
    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_ACTIVE, 300000);

    CHECK(d.offset_changed, "a shift must happen at the interval");
    CHECK(d.offset.x == 2 && d.offset.y == 0, "second position is (+2,0)");

    oled_care_get_stats(&oc, &st);
    CHECK(st.shifts == 1, "shift counted once, got %u", (unsigned) st.shifts);
}

static void test_shift_sequence(void) {
    printf("shift: the fixed eight-position sequence\n");

    oled_care_config_t cfg = balanced();
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    oled_care_stats_t st;
    oled_care_get_stats(&oc, &st);

    int8_t last_x = st.offset.x;
    int8_t last_y = st.offset.y;

    for (unsigned i = 1; i <= 16; i++) {
        const oled_care_offset_t *expected =
                oled_care_position(i % OLED_CARE_POSITION_COUNT);

        CHECK(expected != NULL, "position %u must exist", i % 8U);

        oled_care_decision_t d =
                update(&oc, OLED_CARE_STATE_ACTIVE, i * 300000U);

        oled_care_get_stats(&oc, &st);

        CHECK(d.offset_changed, "shift %u must be reported", i);
        CHECK(st.offset.x == expected->x && st.offset.y == expected->y,
              "shift %u: expected (%d,%d), got (%d,%d)", i, (int) expected->x,
              (int) expected->y, (int) st.offset.x, (int) st.offset.y);

        // A repeat would mean the panel sits on the same pixels twice.
        CHECK(st.offset.x != last_x || st.offset.y != last_y,
              "shift %u repeated the previous position (%d,%d)", i,
              (int) st.offset.x, (int) st.offset.y);

        // Every position stays in the documented +-2 px box.
        CHECK(st.offset.x >= -2 && st.offset.x <= 2 && st.offset.y >= -2 &&
                      st.offset.y <= 2,
              "shift %u left the +-2 px box: (%d,%d)", i, (int) st.offset.x,
              (int) st.offset.y);

        last_x = st.offset.x;
        last_y = st.offset.y;
    }
}

static void test_all_positions_are_the_documented_set(void) {
    printf("shift: the position table is the documented set\n");

    static const oled_care_offset_t expected[OLED_CARE_POSITION_COUNT] = {
        {  0,  0 }, { +2,  0 }, { +2, +2 }, {  0, +2 },
        { -2, +2 }, { -2,  0 }, { -2, -2 }, {  0, -2 },
    };

    for (unsigned i = 0; i < OLED_CARE_POSITION_COUNT; i++) {
        const oled_care_offset_t *p = oled_care_position(i);

        CHECK(p != NULL, "position %u must exist", i);
        CHECK(p->x == expected[i].x && p->y == expected[i].y,
              "position %u is (%d,%d), expected (%d,%d)", i, (int) p->x,
              (int) p->y, (int) expected[i].x, (int) expected[i].y);
    }

    CHECK(oled_care_position(OLED_CARE_POSITION_COUNT) == NULL,
          "out-of-range position must return NULL");
}

static void test_shift_is_driven_by_time_alone(void) {
    printf("shift: time alone drives it (no activity, no callers)\n");

    oled_care_config_t cfg = balanced();
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    // Nothing but the clock advances: no "activity" call exists in this module
    // and none is needed, which is the point.
    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_ACTIVE, 300000);

    CHECK(d.offset_changed, "the shift must not need any other signal");
}

static void test_sleep_suspends_shifting(void) {
    printf("shift: sleep stops the schedule and parks at the origin\n");

    oled_care_config_t cfg = balanced();
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    // Get away from the origin first.
    update(&oc, OLED_CARE_STATE_ACTIVE, 300000);
    update(&oc, OLED_CARE_STATE_ACTIVE, 600000);

    oled_care_stats_t st;
    oled_care_get_stats(&oc, &st);
    CHECK(st.offset.x != 0 || st.offset.y != 0, "test needs a non-zero offset");

    // Entering sleep parks at the origin.
    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_SLEEP, 900000);

    CHECK(d.offset_changed, "entering SLEEP must report the return to (0,0)");
    CHECK(d.offset.x == 0 && d.offset.y == 0, "SLEEP parks at the origin");
    CHECK(!d.brightness_changed,
          "SLEEP must not emit a brightness (that would wake the panel)");

    oled_care_get_stats(&oc, &st);
    const uint32_t shifts_at_sleep = st.shifts;
    CHECK(st.sleep_transitions == 1, "one sleep transition");

    // An hour of sleeping must not queue a burst of shifts.
    for (uint32_t t = 900000 + 1000; t <= 900000 + 3600000; t += 1000) {
        d = update(&oc, OLED_CARE_STATE_SLEEP, t);
        CHECK(!d.offset_changed, "no shift while asleep (t=%u)", t);
    }

    oled_care_get_stats(&oc, &st);
    CHECK(st.shifts == shifts_at_sleep, "shift count frozen while asleep");
    CHECK(st.sleep_s >= 3599, "sleep exposure accumulated, got %us",
          (unsigned) st.sleep_s);
}

static void test_wake_restarts_the_interval(void) {
    printf("shift: wake starts a fresh interval\n");

    oled_care_config_t cfg = balanced();
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    update(&oc, OLED_CARE_STATE_ACTIVE, 300000);
    update(&oc, OLED_CARE_STATE_SLEEP, 400000);

    // Wake a long time later.
    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_ACTIVE, 5000000);

    CHECK(!d.offset_changed, "no shift in the same update as the wake");
    CHECK(d.brightness_changed, "wake restores the configured brightness");
    CHECK(d.brightness == cfg.active_brightness, "wake brightness is the "
                                                 "configured one");

    oled_care_stats_t st;
    oled_care_get_stats(&oc, &st);
    CHECK(st.wake_transitions == 1, "one wake transition");

    // Just before a full fresh interval: still nothing, even though the panel
    // was asleep for far longer than the interval.
    d = update(&oc, OLED_CARE_STATE_ACTIVE, 5000000 + 299000);
    CHECK(!d.offset_changed, "the sleep time must not count towards the shift");

    // Exactly one interval after the wake: the first shift.
    d = update(&oc, OLED_CARE_STATE_ACTIVE, 5000000 + 300000);
    CHECK(d.offset_changed, "the first shift after a wake lands one interval "
                            "after the wake");
}

static void test_runtime_interval_change(void) {
    printf("shift: changing the interval at runtime restarts the schedule\n");

    oled_care_config_t cfg = balanced();
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    // Almost at the default interval.
    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_ACTIVE, 290000);
    CHECK(!d.offset_changed, "no shift before the interval");

    // The web panel shortens it to 5 s. The schedule restarts, so the shift
    // that was 10 s away does not fire on the next tick.
    cfg.shift_interval_s = OLED_CARE_SHIFT_INTERVAL_MIN_S;
    oled_care_set_config(&oc, &cfg);

    d = update(&oc, OLED_CARE_STATE_ACTIVE, 291000);
    CHECK(!d.offset_changed,
          "a shorter interval must not fire the pending shift at once");

    // And then it really is 5 s, not 300.
    d = update(&oc, OLED_CARE_STATE_ACTIVE, 291000 + 5000);
    CHECK(d.offset_changed, "the new interval takes effect from the change");
}

static void test_disabled_parks_at_origin(void) {
    printf("shift: disabling parks the UI back at the origin\n");

    oled_care_config_t cfg = balanced();
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    update(&oc, OLED_CARE_STATE_ACTIVE, 300000);

    oled_care_stats_t st;
    oled_care_get_stats(&oc, &st);
    CHECK(st.offset.x != 0, "test needs a shift first");

    cfg.enabled = false;
    oled_care_set_config(&oc, &cfg);

    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_ACTIVE, 400000);

    CHECK(d.offset_changed, "disabling must undo the shift on screen");
    CHECK(d.offset.x == 0 && d.offset.y == 0, "offset back to (0,0)");

    // And it must stay there, even past many intervals.
    for (uint32_t t = 500000; t < 2000000; t += 100000) {
        d = update(&oc, OLED_CARE_STATE_ACTIVE, t);
        CHECK(!d.offset_changed, "disabled: no shift at t=%u", t);
    }
}

// -----------------------------------------------------------------------------
// Brightness
// -----------------------------------------------------------------------------

static void test_brightness_profile(void) {
    printf("brightness: the Balanced profile\n");

    oled_care_config_t cfg = balanced();
    cfg.active_brightness = 200;
    cfg.dim_percent = 25;

    CHECK(oled_care_effective_brightness(&cfg, OLED_CARE_STATE_ACTIVE) == 200,
          "ACTIVE is the configured brightness");
    CHECK(oled_care_effective_brightness(&cfg, OLED_CARE_STATE_DIMMED) == 50,
          "DIMMED is 25%% of 200 = 50, got %u",
          (unsigned) oled_care_effective_brightness(&cfg,
                                                    OLED_CARE_STATE_DIMMED));
    CHECK(oled_care_effective_brightness(&cfg, OLED_CARE_STATE_SLEEP) == 0,
          "SLEEP reports 0 (the panel is off)");
}

static void test_brightness_never_exceeds_configured(void) {
    printf("brightness: never above the user's setting, never below 1\n");

    oled_care_config_t cfg = balanced();

    // A low brightness must not be lifted by the percentage.
    cfg.active_brightness = 4;
    cfg.dim_percent = 25;
    CHECK(oled_care_dim_brightness(&cfg) == 1,
          "4 at 25%% must clamp to 1, got %u",
          (unsigned) oled_care_dim_brightness(&cfg));

    cfg.active_brightness = 1;
    cfg.dim_percent = 100;
    CHECK(oled_care_dim_brightness(&cfg) == 1, "1 stays 1");

    // A high brightness with a large percentage must not exceed it.
    cfg.active_brightness = 255;
    cfg.dim_percent = 100;
    CHECK(oled_care_dim_brightness(&cfg) == 255,
          "100%% must not exceed the configured brightness");

    // The migration case: brightness 180 with the old night level of 20 is
    // 11 %, and 11 % of 180 rounds back to 20.
    cfg.active_brightness = 180;
    cfg.dim_percent = 11;
    CHECK(oled_care_dim_brightness(&cfg) == 20,
          "11%% of 180 must reproduce the old absolute level 20, got %u",
          (unsigned) oled_care_dim_brightness(&cfg));
}

static void test_brightness_decisions(void) {
    printf("brightness: decisions only when the value changes\n");

    oled_care_config_t cfg = balanced();
    cfg.active_brightness = 200;
    cfg.dim_percent = 25;

    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    // First update in ACTIVE: the applied value already matches, so no command.
    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_ACTIVE, 1000);
    CHECK(!d.brightness_changed, "no redundant ACTIVE brightness command");

    // Dim: one command, at the percentage.
    d = update(&oc, OLED_CARE_STATE_DIMMED, 2000);
    CHECK(d.brightness_changed, "dimming must emit a brightness");
    CHECK(d.brightness == 50, "dimmed brightness is 50, got %u",
          (unsigned) d.brightness);

    // Staying dimmed: nothing more.
    d = update(&oc, OLED_CARE_STATE_DIMMED, 3000);
    CHECK(!d.brightness_changed, "no repeated DIMMED brightness command");

    // Sleep: the caller owns the panel-off sequence, so no brightness here.
    d = update(&oc, OLED_CARE_STATE_SLEEP, 4000);
    CHECK(!d.brightness_changed, "SLEEP must not emit a brightness");

    // The caller applied 0 to the panel itself.
    oled_care_note_applied_brightness(&oc, 0);

    // Wake: back to the configured brightness.
    d = update(&oc, OLED_CARE_STATE_ACTIVE, 5000);
    CHECK(d.brightness_changed, "wake must emit a brightness");
    CHECK(d.brightness == 200, "wake restores 200, got %u",
          (unsigned) d.brightness);

    // The caller applied it (the wake sequence does), so no repeat.
    oled_care_note_applied_brightness(&oc, 200);
    d = update(&oc, OLED_CARE_STATE_ACTIVE, 6000);
    CHECK(!d.brightness_changed, "wake must not be followed by a repeat");
}

static void test_disabled_leaves_the_idle_panel_undimmed(void) {
    printf("brightness: with care off, DIMMED keeps the configured level\n");

    oled_care_config_t cfg = balanced();
    cfg.active_brightness = 200;
    cfg.dim_percent = 25;
    cfg.enabled = false;

    CHECK(oled_care_effective_brightness(&cfg, OLED_CARE_STATE_ACTIVE) == 200,
          "ACTIVE is unaffected by the switch");
    CHECK(oled_care_effective_brightness(&cfg, OLED_CARE_STATE_DIMMED) == 200,
          "care off: DIMMED must not dim, got %u",
          (unsigned) oled_care_effective_brightness(&cfg,
                                                    OLED_CARE_STATE_DIMMED));
    CHECK(oled_care_effective_brightness(&cfg, OLED_CARE_STATE_SLEEP) == 0,
          "SLEEP is unaffected by the switch");

    // And a runtime flip back off leaves the panel where it is, with no
    // command at all: the effective level does not change.
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    cfg.enabled = false;
    oled_care_set_config(&oc, &cfg);

    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_DIMMED, 1000);
    CHECK(!d.brightness_changed,
          "care off must not send a brightness, got %u (changed=%d)",
          (unsigned) d.brightness, (int) d.brightness_changed);

    // Turning it back on dims again on the next update, which is what the
    // switch at runtime is for.
    cfg.enabled = true;
    oled_care_set_config(&oc, &cfg);

    d = update(&oc, OLED_CARE_STATE_DIMMED, 2000);
    CHECK(d.brightness_changed && d.brightness == 50,
          "care back on must dim to 50, got %u", (unsigned) d.brightness);
}

static void test_brightness_change_while_dimmed(void) {
    printf("brightness: changing the configured value while DIMMED\n");

    oled_care_config_t cfg = balanced();
    cfg.active_brightness = 200;
    cfg.dim_percent = 25;

    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    oled_care_decision_t d = update(&oc, OLED_CARE_STATE_DIMMED, 1000);
    CHECK(d.brightness == 50, "baseline dim is 50");

    // The user raises the brightness to 240 while the panel is dimmed: the dim
    // level has to follow it.
    cfg.active_brightness = 240;
    oled_care_set_config(&oc, &cfg);

    d = update(&oc, OLED_CARE_STATE_DIMMED, 2000);
    CHECK(d.brightness_changed, "the dim level must follow the new maximum");
    CHECK(d.brightness == 60, "25%% of 240 = 60, got %u", (unsigned) d.brightness);

    // And a change to the percentage itself.
    cfg.dim_percent = 50;
    oled_care_set_config(&oc, &cfg);

    d = update(&oc, OLED_CARE_STATE_DIMMED, 3000);
    CHECK(d.brightness_changed, "the dim percentage change must be applied");
    CHECK(d.brightness == 120, "50%% of 240 = 120, got %u",
          (unsigned) d.brightness);
}

// -----------------------------------------------------------------------------
// Exposure statistics
// -----------------------------------------------------------------------------

static void test_exposure_accounting(void) {
    printf("stats: exposure time is attributed to the right state\n");

    oled_care_config_t cfg = balanced();
    oled_care_t oc;
    oled_care_init(&oc, &cfg, 0);

    update(&oc, OLED_CARE_STATE_DIMMED, 10000);   // 10 s in ACTIVE
    update(&oc, OLED_CARE_STATE_DIMMED, 20000);   // 10 s in DIMMED
    update(&oc, OLED_CARE_STATE_SLEEP, 30000);    // 10 s in DIMMED, 1 sleep
    update(&oc, OLED_CARE_STATE_SLEEP, 40000);    // 10 s in SLEEP
    update(&oc, OLED_CARE_STATE_ACTIVE, 50000);   // 10 s in SLEEP, 1 wake

    oled_care_stats_t st;
    oled_care_get_stats(&oc, &st);

    CHECK(st.active_s == 10, "active_s = %u, expected 10", (unsigned) st.active_s);
    CHECK(st.dimmed_s == 20, "dimmed_s = %u, expected 20",
          (unsigned) st.dimmed_s);
    CHECK(st.sleep_s == 20, "sleep_s = %u, expected 20", (unsigned) st.sleep_s);
    CHECK(st.sleep_transitions == 1, "one sleep transition");
    CHECK(st.wake_transitions == 1, "one wake transition");

    // A long run must not drift: 3600 ticks of one second each is one hour
    // (within the rounding of the carried millisecond remainder).
    oled_care_t oc2;
    oled_care_init(&oc2, &cfg, 0);

    for (uint32_t i = 1; i <= 3600; i++) {
        update(&oc2, OLED_CARE_STATE_ACTIVE, i * 1000U);
    }

    oled_care_get_stats(&oc2, &st);
    CHECK(st.active_s == 3600, "one hour of ticks is %us, expected 3600",
          (unsigned) st.active_s);
}

static void test_deterministic(void) {
    printf("policy: identical inputs give identical outputs\n");

    oled_care_config_t cfg = balanced();
    oled_care_t a;
    oled_care_t b;
    oled_care_init(&a, &cfg, 0);
    oled_care_init(&b, &cfg, 0);

    for (uint32_t t = 1000; t <= 4000000; t += 1000) {
        // A deliberate mix of states, including the transitions.
        oled_care_state_t state = OLED_CARE_STATE_ACTIVE;
        if (t > 1000000 && t < 2000000) {
            state = OLED_CARE_STATE_DIMMED;
        } else if (t >= 2000000 && t < 2500000) {
            state = OLED_CARE_STATE_SLEEP;
        }

        oled_care_decision_t da = update(&a, state, t);
        oled_care_decision_t db = update(&b, state, t);

        CHECK(da.offset_changed == db.offset_changed &&
                      da.offset.x == db.offset.x &&
                      da.offset.y == db.offset.y &&
                      da.brightness_changed == db.brightness_changed &&
                      da.brightness == db.brightness,
              "divergence at t=%u", t);
    }

    oled_care_stats_t sa;
    oled_care_stats_t sb;
    oled_care_get_stats(&a, &sa);
    oled_care_get_stats(&b, &sb);

    CHECK(memcmp(&sa, &sb, sizeof(sa)) == 0, "statistics must be identical");
}

// -----------------------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------------------

static void test_defaults_are_the_balanced_profile(void) {
    printf("config: defaults are the Balanced profile\n");

    oled_care_config_t cfg = oled_care_default_config();

    CHECK(cfg.enabled, "care is enabled by default");
    CHECK(cfg.shift_interval_s == 300, "shift interval is 300 s, got %u",
          (unsigned) cfg.shift_interval_s);
    CHECK(cfg.dim_percent == 25, "dim percentage is 25, got %u",
          (unsigned) cfg.dim_percent);
}

static void test_sanitize(void) {
    printf("config: sanitize clamps and replaces \"unset\"\n");

    oled_care_config_t cfg = oled_care_default_config();

    cfg.shift_interval_s = 0;
    cfg.dim_percent = 0;
    cfg.active_brightness = 0;
    oled_care_config_sanitize(&cfg);

    CHECK(cfg.shift_interval_s == OLED_CARE_SHIFT_INTERVAL_DEFAULT_S,
          "interval 0 means unset, not \"every tick\"");
    CHECK(cfg.dim_percent == OLED_CARE_DIM_PERCENT_DEFAULT,
          "percentage 0 means unset, not \"no dimming\"");
    CHECK(cfg.active_brightness >= OLED_CARE_BRIGHTNESS_MIN,
          "brightness 0 is not a brightness on this panel");

    cfg.shift_interval_s = 1;
    oled_care_config_sanitize(&cfg);
    CHECK(cfg.shift_interval_s == OLED_CARE_SHIFT_INTERVAL_MIN_S,
          "interval below the floor is raised to %u, got %u",
          (unsigned) OLED_CARE_SHIFT_INTERVAL_MIN_S,
          (unsigned) cfg.shift_interval_s);

    cfg.shift_interval_s = 60000;
    oled_care_config_sanitize(&cfg);
    CHECK(cfg.shift_interval_s == OLED_CARE_SHIFT_INTERVAL_MAX_S,
          "interval above the ceiling is lowered to %u, got %u",
          (unsigned) OLED_CARE_SHIFT_INTERVAL_MAX_S,
          (unsigned) cfg.shift_interval_s);

    cfg.dim_percent = 200;
    oled_care_config_sanitize(&cfg);
    CHECK(cfg.dim_percent == OLED_CARE_DIM_PERCENT_MAX,
          "percentage above 100 is lowered to 100");
}

static void test_null_tolerance(void) {
    printf("api: NULL arguments are tolerated\n");

    // Must not crash and must not write.
    oled_care_init(NULL, NULL, 0);
    oled_care_set_config(NULL, NULL);
    oled_care_update(NULL, OLED_CARE_STATE_ACTIVE, 0, NULL);
    oled_care_get_stats(NULL, NULL);
    oled_care_note_applied_brightness(NULL, 100);

    oled_care_t oc;
    oled_care_init(&oc, NULL, 0);

    oled_care_stats_t st;
    oled_care_get_stats(&oc, &st);
    CHECK(st.offset.x == 0 && st.offset.y == 0, "defaults applied when NULL");
}

int main(void) {
    printf("oled_care host tests\n");

    test_shift_initial_and_interval();
    test_shift_sequence();
    test_all_positions_are_the_documented_set();
    test_shift_is_driven_by_time_alone();
    test_sleep_suspends_shifting();
    test_wake_restarts_the_interval();
    test_runtime_interval_change();
    test_disabled_parks_at_origin();

    test_brightness_profile();
    test_brightness_never_exceeds_configured();
    test_brightness_decisions();
    test_disabled_leaves_the_idle_panel_undimmed();
    test_brightness_change_while_dimmed();

    test_exposure_accounting();
    test_deterministic();

    test_defaults_are_the_balanced_profile();
    test_sanitize();
    test_null_tolerance();

    printf("%d checks, %d failure(s)\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
