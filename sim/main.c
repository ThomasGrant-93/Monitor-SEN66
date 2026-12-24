#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "lvgl.h"
#include <SDL2/SDL.h>

#include "air.h"
#include "diag_report.h"
#include "fw_meta.h"
#include "history.h"
#include "i18n.h"
#include "ui.h"

#define HOR_RES 466
#define VER_RES 466

// The firmware's SAMPLE_STALE_S. Kept as a literal here so the simulator does
// not have to pull in app_main.c, and so the two can be compared by eye.
#define SIM_STALE_AFTER_S 15

#define INITIAL_HISTORY_SECONDS (3LL * 3600LL)
#define HISTORY_SAMPLE_INTERVAL 20
#define SCREENSHOT_INITIAL_DELAY_MS 1500
#define SCREENSHOT_INTERVAL_MS 3000
#define PAGE_CHANGE_INTERVAL_MS 3000
#define UI_TICK_INTERVAL_MS 1000

#define MAX_WARP 1000000
#define MAX_SCREENSHOTS 100000

#define BATTERY_FULL 100
#define BATTERY_SCREENSHOT_LEVEL 82
#define BATTERY_DRAIN_INTERVAL_S 40

enum {
    SC_GOOD = 0,
    SC_NORMAL,
    SC_BAD,

    // Failure fixtures. Each one makes a state reachable in the simulator that
    // would otherwise only be reasoned about: no SEN66, no Wi-Fi (so no MQTT),
    // a reading that is minutes old, and an empty history window.
    SC_NOSENSOR,
    SC_NONET,
    SC_STALE,
    SC_NOHIST,

    // History-window fixtures. The five states of the History page (no data,
    // partial, complete, stale, not available) cannot all be reached by
    // waiting: a complete window needs an hour of samples and a partial one
    // needs an hour minus a bit. These shape the window directly so every
    // state -- and, above all, two series in DIFFERENT states at once -- is
    // one command away.
    SC_HISTPART,   // window filled for its newest part only -> partial
    SC_HISTEMPTY,  // a current reading, but no valid slot in the window
    SC_HISTGAPCO2, // CO2 absent, PM2.5 present: the two columns differ
    SC_HISTGAPPM,  // PM2.5 absent, CO2 present: the mirror image

    // The microphone is absent and the SEN66 is not. The mirror of the
    // nosensor fixture, which is what makes "one source never takes the other
    // down with it" observable in both directions.
    SC_NOMIC,

    // One channel of a working sensor missing. The SEN66 reports every metric,
    // but the Overview's classification must not depend on CO2 specifically:
    // with CO2 gone and the particles or the VOC index still there, the ring
    // has to keep classifying (and show -- only as the CO2 number).
    SC_NOCO2PM,    // CO2 absent, PM2.5 elevated -> the level follows PM2.5
    SC_NOCO2VOC    // CO2 absent, VOC index elevated -> "ventilate" follows VOC
};

// The SEN66 is absent in one fixture; the microphone is a separate subsystem
// and keeps reporting there.
static bool scenario_has_sensor(int scenario) {
    return scenario != SC_NOSENSOR;
}

// The microphone reports again in SC_NOMIC's mirror, and not in SC_NOMIC
// itself. Two fixtures, because one direction of independence is not evidence.
static bool scenario_has_mic(int scenario) {
    return scenario != SC_NOMIC;
}

// Wi-Fi and MQTT are both down in one fixture. Nothing local depends on them.
static bool scenario_has_net(int scenario) {
    return scenario != SC_NONET;
}

// How much of the chart window the preload fills. The chart shows one hour
// (60 points of one minute); filling less than that is what "partial" means.
static int64_t scenario_preload_seconds(int scenario) {
    if (scenario == SC_HISTPART) {
        // A quarter of the window: the newest 15 of the 60 minutes, so the
        // line has a real shape and the statistics have real extremes while
        // the window is visibly not full.
        return 15LL * 60LL;
    }

    return INITIAL_HISTORY_SECONDS;
}

// Whether the preload stores measurements or only advances the timeline.
static bool scenario_pushes_history(int scenario) {
    return scenario != SC_HISTEMPTY;
}

// One table for the names and their ids, so the parser and the log cannot
// drift apart: a scenario that can be selected can also be named in a capture
// directory or a bug report.
static const struct {
    const char *name;
    int id;
} SCENARIOS[] = {
    {"good", SC_GOOD},
    {"normal", SC_NORMAL},
    {"bad", SC_BAD},
    {"nosensor", SC_NOSENSOR},
    {"nonet", SC_NONET},
    {"stale", SC_STALE},
    {"nohist", SC_NOHIST},
    {"histpart", SC_HISTPART},
    {"histempty", SC_HISTEMPTY},
    {"histgapco2", SC_HISTGAPCO2},
    {"histgappm", SC_HISTGAPPM},
    {"nomic", SC_NOMIC},
    {"noco2pm", SC_NOCO2PM},
    {"noco2voc", SC_NOCO2VOC},
};

#define SCENARIO_COUNT (sizeof(SCENARIOS) / sizeof(SCENARIOS[0]))

static const char *scenario_name(int scenario) {
    for (size_t i = 0; i < SCENARIO_COUNT; i++) {
        if (SCENARIOS[i].id == scenario) {
            return SCENARIOS[i].name;
        }
    }

    return "normal";
}

static air_history_t s_hist;

// -----------------------------------------------------------------------------
// Panel command recorders
//
// The desktop has no CO5300, so these stand in for display_set_brightness()
// and display_set_sleep(). With --idle-log they make the power state machine
// observable from outside instead of having to guess it from the pixels.
// --stats goes one step further and totals the drawing work at the end of the
// run: flushes, flushed pixels and time spent inside lv_timer_handler().
// -----------------------------------------------------------------------------

static bool s_idle_log;
static int s_panel_level;
static bool s_panel_asleep;
static uint32_t s_sleep_requests;
static uint32_t s_flush_count;
static uint64_t s_flush_pixels;
static lv_display_flush_cb_t s_real_flush;

// --border-check: after every capture, verify that the outer pixels of the
// frame are still background. The AMOLED pixel shift translates the whole UI
// container, so this is the regression test for "the shift never pushes
// content off the 466x466 panel".
static bool s_border_check;
static bool s_border_failed;

#define BORDER_MARGIN_PX 2

// Draw work totals, reported by --stats.
//
// SDL's performance counter is used instead of clock() so that the numbers do
// not depend on the CPU time of the SDL window itself.
static bool s_stats;
static double s_handler_ms;
static uint32_t s_handler_calls;
static uint64_t s_perf_freq;

// --idle-after N: force the inactivity timeout even in screenshot mode, so the
// dimmed and sleeping states can be captured. -1 keeps the mode's default.
static int64_t s_idle_after = -1;

// --battery-after N: pretend the USB cable is unplugged N seconds in. Nothing
// else in the simulator tells the UI which power source it is on, so without
// this the battery profile (no dimming step, 30 s cap) is never exercised.
static int64_t s_battery_after = -1;

// --brightness-at N: the web panel's brightness slider, N seconds in. This is
// the route that used to leave the panel lit forever, so it has to be
// reachable from the harness.
static int64_t s_brightness_after = -1;

// --shift-interval SEC: override the AMOLED care pixel-shift interval so the
// shifted layouts can be captured in seconds instead of the 5 minutes of the
// Balanced profile. -1 keeps the default.
static int64_t s_shift_interval = -1;

// --pages MASK: the visible-page mask handed to ui_init(), in the CURRENT page
// layout (bit 0 Overview ... bit 5 System). 0 keeps every page, which is what
// a device with no saved mask does.
static uint32_t s_pages_mask;

// --burst N: before the event loop, hand ui_update() N identical samples and
// then N changing ones, timing both and bracketing both with mallinfo2(). This
// is the measurement behind "an update that changes nothing costs nothing and
// allocates nothing"; without it that claim would only be an opinion.
static int s_burst;

static void sim_set_brightness(uint8_t level) {
    s_panel_level = level;
}

static void sim_set_sleep(bool sleep) {
    s_sleep_requests++;
    s_panel_asleep = sleep;
}

// Counts how many times LVGL actually pushes pixels. During sleep this must
// stay put: a refresh of an invisible screen is wasted QSPI traffic.
static void counting_flush_cb(
    lv_display_t *disp,
    const lv_area_t *area,
    uint8_t *px_map) {
    s_flush_count++;

    if (area != NULL) {
        s_flush_pixels += (uint64_t) lv_area_get_width(area) *
                          (uint64_t) lv_area_get_height(area);
    }

    if (s_real_flush != NULL) {
        s_real_flush(disp, area, px_map);
    }
}

// Total widgets in a tree, counted rather than assumed: it is the "object
// count" column of the performance notes and the only way to see that a page
// was built once instead of per update.
static void synth(air_sample_t *sample, int64_t t, int scenario); // defined below

static uint32_t count_objects(const lv_obj_t *obj) {
    if (obj == NULL) {
        return 0;
    }

    uint32_t total = 1;
    const uint32_t children = lv_obj_get_child_count(obj);

    for (uint32_t i = 0; i < children; i++) {
        total += count_objects(lv_obj_get_child(obj, (int32_t) i));
    }

    return total;
}

static uint32_t count_all_objects(void) {
    // One display in this app, so the active screen is the whole tree.
    return count_objects(lv_screen_active());
}

#if defined(__GLIBC__)
#include <malloc.h>

static long heap_in_use(void) {
    struct mallinfo2 info = mallinfo2();
    return (long) info.uordblks;
}
#else
// Without glibc there is no process-wide allocator readout; report zero and
// say so, rather than inventing a number.
static long heap_in_use(void) {
    return 0;
}
#endif

// Time one burst of identical ui_update() calls and one of changing ones, and
// report both with the heap in use before and after.
//
// The two bursts answer two different questions. "identical" is the steady
// state -- a room that is not changing -- and it must cost no rendering at all.
// "changing" is the worst case per tick. Rendering is not inside the timing:
// the invalidations are simply queued, and one lv_timer_handler() call at the
// end of each burst counts the flushes they produced.
static void run_burst_probe(int64_t virtual_time, int scenario) {
    if (s_burst <= 0) {
        return;
    }

    const uint64_t freq = SDL_GetPerformanceFrequency();

    air_sample_t *changing_samples =
            calloc((size_t) s_burst, sizeof(*changing_samples));

    if (changing_samples == NULL) {
        printf("Burst probe: out of memory\n");
        return;
    }

    air_sample_t steady;

    air_sample_clear(&steady);
    synth(&steady, virtual_time, scenario);

    for (int i = 0; i < s_burst; i++) {
        air_sample_clear(&changing_samples[i]);
        synth(&changing_samples[i], virtual_time - s_burst + i, scenario);
    }

    const uint32_t objects_before = count_all_objects();
    const long heap_before = heap_in_use();

    // Bring the display up to date with the steady sample first, outside the
    // measurement: the first frame with real numbers fills the glyph cache and
    // invalidates the whole page, and neither belongs to the burst being timed.
    ui_update(&steady);
    lv_refr_now(NULL);
    ui_update(&steady);
    lv_refr_now(NULL);

    for (int b = 0; b < 3; b++) {
        // The third burst repeats the changing one: the first pass fills the
        // glyph cache with digits it had not drawn yet, and if anything were
        // allocated per update the second pass would grow the heap as much as
        // the first one did.
        const bool changing = (b != 0);
        const char *label = b == 0   ? "identical"
                            : b == 1 ? "changing"
                                     : "changing again";
        const long heap_start = heap_in_use();
        const uint64_t t0 = SDL_GetPerformanceCounter();

        for (int i = 0; i < s_burst; i++) {
            ui_update(changing ? &changing_samples[i] : &steady);
        }

        const uint64_t t1 = SDL_GetPerformanceCounter();

        // The invalidations are rendered deliberately, because a refresh
        // period of 33 ms would otherwise let them sit in the queue and the
        // flush count would say nothing.
        const uint32_t flushes_start = s_flush_count;
        const uint64_t pixels_start = s_flush_pixels;

        lv_refr_now(NULL);

        const double ms = (double) (t1 - t0) * 1000.0 / (double) freq;

        printf(
            "Burst %-12s n=%d  ui_update_total=%.3f ms  per_update=%.4f ms  "
            "heap_delta=%ld B  flushes=%u  pixels=%" PRIu64 "\n",
            label,
            s_burst,
            ms,
            ms / (double) s_burst,
            heap_in_use() - heap_start,
            (unsigned) (s_flush_count - flushes_start),
            s_flush_pixels - pixels_start
        );
        fflush(stdout);
    }

    free(changing_samples);

    printf(
        "Objects: %u after the build, %u after the bursts; "
        "process heap %ld B -> %ld B\n",
        (unsigned) objects_before,
        (unsigned) count_all_objects(),
        heap_before,
        heap_in_use()
    );
    fflush(stdout);
}

// -----------------------------------------------------------------------------
// Command-line parsing
// -----------------------------------------------------------------------------

static void print_usage(const char *program) {
    printf(
        "Usage: %s [OPTIONS]\n"
        "\n"
        "Options:\n"
        "  --help                 Show this help\n"
        "  --lang CODE            UI language: en, ru, de, es\n"
        "  --page N               Open page 0-5\n"
        "  --warp N               Virtual time speed (default: 1)\n"
        "  --scenario NAME        good, normal, bad, nosensor, nonet,\n"
        "                         stale, nohist, histpart, histempty,\n"
        "                         histgapco2, histgappm, nomic, noco2pm\n"
        "                         or noco2voc\n"
        "  --offset SEC           Shift the virtual clock and simulation phase\n"
        "  --idle-log             Log screen power transitions and refresh activity\n"
        "  --idle-after SEC       Force the inactivity timeout even with --shots\n"
        "  --wake-at SEC          Wake the screen SEC seconds after start (once)\n"
        "  --battery-after SEC    Pretend USB was unplugged SEC seconds in\n"
        "  --brightness-at SEC    Send a brightness change SEC seconds in\n"
        "  --shift-interval SEC   Pixel-shift interval (min 5, default 300)\n"
        "  --border-check         Fail if a capture reaches the display edge\n"
        "  --shots DIR N          Save N BMP screenshots to DIR and exit\n"
        "  --stats                Print drawing work totals at the end\n"
        "\n"
        "Examples:\n"
        "  %s\n"
        "  %s --scenario bad\n"
        "  %s --warp 60\n"
        "  %s --page 2 --lang ru\n"
        "  %s --shots screenshots 6\n",
        program,
        program,
        program,
        program,
        program,
        program
    );
}

static bool parse_integer(
    const char *text,
    int64_t min_value,
    int64_t max_value,
    int64_t *out) {
    if (text == NULL || out == NULL || text[0] == '\0') {
        return false;
    }

    errno = 0;

    char *end = NULL;
    const long long value = strtoll(text, &end, 10);

    if (errno != 0 || end == text || *end != '\0') {
        return false;
    }

    if (value < min_value || value > max_value) {
        return false;
    }

    *out = (int64_t) value;
    return true;
}

// One table for the names and their ids, so the parser and the log cannot
// drift apart: a scenario that can be selected can also be named in a capture
// directory or a bug report.
static bool parse_scenario(const char *name, int *scenario) {
    if (name == NULL || scenario == NULL) {
        return false;
    }

    for (size_t i = 0; i < SCENARIO_COUNT; i++) {
        if (strcmp(name, SCENARIOS[i].name) == 0) {
            *scenario = SCENARIOS[i].id;
            return true;
        }
    }

    return false;
}

static bool parse_arguments(
    int argc,
    char **argv,
    const char **shots_dir,
    int *shots_count,
    int *warp,
    int *page,
    int *scenario,
    int64_t *offset,
    bool *idle_log,
    int64_t *wake_at) {
    *shots_dir = NULL;
    *shots_count = 0;
    *warp = 1;
    *page = -1;
    *scenario = SC_NORMAL;
    *offset = 0;
    *idle_log = false;
    *wake_at = -1;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--help") == 0 ||
            strcmp(arg, "-h") == 0) {
            print_usage(argv[0]);
            exit(EXIT_SUCCESS);
        }

        if (strcmp(arg, "--shots") == 0) {
            if (i + 2 >= argc) {
                fprintf(stderr, "--shots requires DIR and COUNT\n");
                return false;
            }

            int64_t count;

            if (!parse_integer(
                argv[i + 2],
                1,
                MAX_SCREENSHOTS,
                &count)) {
                fprintf(stderr, "Invalid screenshot count: %s\n", argv[i + 2]);
                return false;
            }

            *shots_dir = argv[++i];
            *shots_count = (int) count;
            i++;

            if ((*shots_dir)[0] == '\0') {
                fprintf(stderr, "Screenshot directory cannot be empty\n");
                return false;
            }
        } else if (strcmp(arg, "--page") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--page requires a page number\n");
                return false;
            }

            int64_t value;

            if (!parse_integer(
                argv[++i],
                0,
                UI_PAGE_COUNT - 1,
                &value)) {
                fprintf(stderr, "Page must be between 0 and %d\n",
                        UI_PAGE_COUNT - 1);
                return false;
            }

            *page = (int) value;
        } else if (strcmp(arg, "--lang") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--lang requires a language code\n");
                return false;
            }

            const char *code = argv[++i];

            if (strcmp(code, "en") != 0 &&
                strcmp(code, "ru") != 0 &&
                strcmp(code, "de") != 0 &&
                strcmp(code, "es") != 0) {
                fprintf(stderr, "Unsupported language: %s\n", code);
                return false;
            }

            i18n_set_lang(i18n_lang_from_code(code));
        } else if (strcmp(arg, "--warp") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--warp requires a multiplier\n");
                return false;
            }

            int64_t value;

            if (!parse_integer(
                argv[++i],
                1,
                MAX_WARP,
                &value)) {
                fprintf(stderr, "Warp must be between 1 and %d\n",
                        MAX_WARP);
                return false;
            }

            *warp = (int) value;
        } else if (strcmp(arg, "--offset") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--offset requires a number of seconds\n");
                return false;
            }

            if (!parse_integer(
                argv[++i],
                0,
                INT64_MAX - INITIAL_HISTORY_SECONDS,
                offset)) {
                fprintf(stderr, "Invalid clock offset\n");
                return false;
            }
        } else if (strcmp(arg, "--scenario") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "--scenario requires a scenario name\n");
                return false;
            }

            if (!parse_scenario(argv[++i], scenario)) {
                fprintf(stderr, "Unknown scenario. Use");

                for (size_t s = 0; s < SCENARIO_COUNT; s++) {
                    fprintf(stderr, "%s %s", s == 0 ? "" : ",", SCENARIOS[s].name);
                }

                fprintf(stderr, "\n");
                return false;
            }
        } else if (strcmp(arg, "--idle-log") == 0) {
            *idle_log = true;
        } else if (strcmp(arg, "--stats") == 0) {
            /*
             * Pure measurement flags, so they are written straight to their
             * file-scope state instead of widening parse_arguments() further.
             */
            s_stats = true;
        } else if (strcmp(arg, "--burst") == 0) {
            int64_t burst = 0;

            if (i + 1 >= argc ||
                !parse_integer(argv[i + 1], 1, 100000, &burst)) {
                fprintf(stderr, "--burst requires a count\n");
                return false;
            }

            s_burst = (int) burst;
            i++;
        } else if (strcmp(arg, "--pages") == 0) {
            int64_t mask = 0;

            if (i + 1 >= argc ||
                !parse_integer(argv[i + 1], 0, 63, &mask)) {
                fprintf(stderr, "--pages requires a mask from 0 to 63\n");
                return false;
            }

            s_pages_mask = (uint32_t) mask;
            i++;
        } else if (strcmp(arg, "--idle-after") == 0) {
            if (i + 1 >= argc ||
                !parse_integer(argv[i + 1], 0, INT_MAX, &s_idle_after)) {
                fprintf(stderr, "--idle-after requires a number of seconds\n");
                return false;
            }

            i++;
        } else if (strcmp(arg, "--wake-at") == 0) {
            if (i + 1 >= argc ||
                !parse_integer(argv[i + 1], 0, INT_MAX, wake_at)) {
                fprintf(stderr, "--wake-at requires a number of seconds\n");
                return false;
            }

            i++;
        } else if (strcmp(arg, "--battery-after") == 0) {
            if (i + 1 >= argc ||
                !parse_integer(argv[i + 1], 0, INT_MAX, &s_battery_after)) {
                fprintf(stderr, "--battery-after requires a number of seconds\n");
                return false;
            }

            i++;
        } else if (strcmp(arg, "--brightness-at") == 0) {
            if (i + 1 >= argc ||
                !parse_integer(argv[i + 1], 0, INT_MAX, &s_brightness_after)) {
                fprintf(stderr,
                        "--brightness-at requires a number of seconds\n");
                return false;
            }

            i++;
        } else if (strcmp(arg, "--shift-interval") == 0) {
            if (i + 1 >= argc ||
                !parse_integer(argv[i + 1],
                               OLED_CARE_SHIFT_INTERVAL_MIN_S,
                               OLED_CARE_SHIFT_INTERVAL_MAX_S,
                               &s_shift_interval)) {
                fprintf(stderr,
                        "--shift-interval requires %u..%u seconds\n",
                        (unsigned) OLED_CARE_SHIFT_INTERVAL_MIN_S,
                        (unsigned) OLED_CARE_SHIFT_INTERVAL_MAX_S);
                return false;
            }

            i++;
        } else if (strcmp(arg, "--border-check") == 0) {
            s_border_check = true;
        } else {
            fprintf(stderr, "Unknown option: %s\n", arg);
            return false;
        }
    }

    // Screenshot mode uses real-time page switching and capture scheduling.
    if (*shots_dir != NULL && *warp != 1) {
        fprintf(
            stderr,
            "Screenshot mode requires --warp 1; overriding warp=%d\n",
            *warp
        );

        *warp = 1;
    }

    return true;
}

// -----------------------------------------------------------------------------
// Screenshot directory
// -----------------------------------------------------------------------------

static bool ensure_directory(const char *path) {
    struct stat st;

    if (stat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) {
            return true;
        }

        fprintf(stderr, "Not a directory: %s\n", path);
        return false;
    }

    if (errno != ENOENT) {
        perror(path);
        return false;
    }

    if (mkdir(path, 0755) != 0) {
        perror(path);
        return false;
    }

    return true;
}

// -----------------------------------------------------------------------------
// Synthetic data
// -----------------------------------------------------------------------------

// Returns a positive modulo result.
// Useful for cyclic simulation even with unusual timestamps.
static int64_t positive_mod(int64_t value, int64_t divisor) {
    const int64_t result = value % divisor;
    return result < 0 ? result + divisor : result;
}

// Generate a periodic phase in radians.
static float phase(float time, float period) {
    const float two_pi = 6.28318530718f;
    return fmodf(time / period, two_pi);
}

// Generate plausible indoor air quality measurements.
//
// Scenarios:
//   good   - well-ventilated room
//   normal - occupied room with occasional pollution spikes
//   bad    - poor ventilation and stronger pollution
//
// CO2 rises during occupancy and resets after ventilation.
// PM and VOC occasionally increase due to cooking activity.
static void synth(
    air_sample_t *sample,
    int64_t t,
    int scenario) {
    if (sample == NULL) {
        return;
    }

    const float bias =
            scenario == SC_GOOD
                ? 0.45f
                : scenario == SC_BAD
                      ? 2.2f
                      : 1.0f;

    const int64_t cycle = positive_mod(t, 900);

    // Room occupancy and ventilation cycle.
    const float occupancy =
            1.0f - expf(-(float) cycle / 420.0f);

    float co2 =
            430.0f + 900.0f * occupancy * bias;

    co2 += 12.0f * sinf(phase((float) positive_mod(t, 23248), 37.0f));

    // Cooking activity causes temporary PM and VOC spikes.
    const int64_t cook = positive_mod(t, 3600);

    const float cook_delta =
            ((float) cook - 2400.0f) / 180.0f;

    const float spike =
            expf(-(cook_delta * cook_delta));

    float pm25 =
            (3.0f + 22.0f * spike) * bias;

    pm25 += 0.8f * sinf(
        phase((float) positive_mod(t, 1446), 23.0f)
    );

    if (pm25 < 0.0f) {
        pm25 = 0.0f;
    }

    const float voc =
            90.0f +
            120.0f * spike * bias +
            18.0f * sinf(
                phase((float) positive_mod(t, 56549), 900.0f)
            ) * bias;

    const float nox =
            1.0f + 40.0f * spike * bias;

    sample->v[AIR_PM1] = pm25 * 0.72f;
    sample->v[AIR_PM25] = pm25;
    sample->v[AIR_PM4] = pm25 * 1.12f;
    sample->v[AIR_PM10] = pm25 * 1.30f;

    sample->v[AIR_HUM] =
            46.0f +
            9.0f * sinf(
                phase((float) positive_mod(t, 15080), 2400.0f)
            ) +
            6.0f * spike;

    sample->v[AIR_TEMP] =
            22.2f +
            1.6f * sinf(
                phase((float) positive_mod(t, 22620), 3600.0f)
            ) +
            0.8f * spike;

    sample->v[AIR_VOC] = voc;
    sample->v[AIR_NOX] = nox;
    sample->v[AIR_CO2] = co2;

    // Background household noise with cooking activity.
    sample->v[AIR_NOISE] =
            38.0f +
            16.0f * spike * bias +
            4.0f * sinf(
                phase((float) positive_mod(t, 69), 11.0f)
            );

    sample->valid = true;
    sample->age_s = 0;

    if (scenario == SC_STALE) {
        // Real numbers, minutes old: the screen has to say they are not
        // current instead of presenting them as a live measurement.
        sample->age_s = 600;
    }

    /*
     * Which of the two sources reports.
     *
     * They are independent by design, and both directions have a fixture:
     * nosensor takes the air measurements away and leaves the sound level,
     * nomic does the opposite. Each metric that its source does not provide
     * becomes NAN, which is the same thing the device does when a read fails,
     * and the two History columns are then filled independently.
     */
    const bool air_reports = scenario_has_sensor(scenario);
    const bool mic_reports = scenario_has_mic(scenario);

    for (int m = 0; m < AIR_METRIC_COUNT; m++) {
        const air_metric_t metric = (air_metric_t) m;

        if (metric == AIR_NOISE) {
            if (!mic_reports) {
                sample->v[m] = NAN;
            }

            continue;
        }

        if (!air_reports) {
            sample->v[m] = NAN;
            continue;
        }

        // A single failing channel: CO2 alone, or the particulate matter
        // alone. The point is that one series being empty must not empty the
        // other, and that a partly filled window is not "no data".
        if ((scenario == SC_HISTGAPCO2 || scenario == SC_NOCO2PM ||
             scenario == SC_NOCO2VOC) &&
            metric == AIR_CO2) {
            sample->v[m] = NAN;
        }

        if (scenario == SC_HISTGAPPM &&
            (metric == AIR_PM1 || metric == AIR_PM25 ||
             metric == AIR_PM4 || metric == AIR_PM10)) {
            sample->v[m] = NAN;
        }
    }

    // The two "one channel missing" fixtures pin every classified metric, so
    // the level the Overview shows is the one being tested and not a
    // coincidence of the cooking spike's phase.
    //
    // PM2.5 at 30 ug/m3 is POOR; the VOC index at 320 is MODERATE, which is
    // also above the threshold that turns the advice line into "ventilate".
    // The other classified metrics are held clean so the driver cannot be
    // something else.
    if (scenario == SC_NOCO2PM) {
        sample->v[AIR_PM1] = 3.0f;
        sample->v[AIR_PM25] = 30.0f;   // POOR: the worst of the sample
        sample->v[AIR_PM4] = 34.0f;
        sample->v[AIR_PM10] = 39.0f;
        sample->v[AIR_VOC] = 100.0f;   // GOOD
        sample->v[AIR_NOX] = 5.0f;     // GOOD
    } else if (scenario == SC_NOCO2VOC) {
        sample->v[AIR_PM1] = 3.0f;
        sample->v[AIR_PM25] = 4.0f;    // GOOD
        sample->v[AIR_PM4] = 4.5f;
        sample->v[AIR_PM10] = 5.2f;    // GOOD
        sample->v[AIR_VOC] = 320.0f;   // MODERATE: the worst of the sample
        sample->v[AIR_NOX] = 5.0f;     // GOOD
    }

    // The overall classification follows the SEN66, so it is unknown whenever
    // the sensor is not the source of the sample.
    sample->valid = air_reports;
}

// -----------------------------------------------------------------------------
// BMP screenshot writer
// -----------------------------------------------------------------------------

static void write_u16_le(uint8_t *dst, uint16_t value) {
    dst[0] = (uint8_t) (value & 0xFF);
    dst[1] = (uint8_t) (value >> 8);
}

static void write_u32_le(uint8_t *dst, uint32_t value) {
    dst[0] = (uint8_t) (value & 0xFF);
    dst[1] = (uint8_t) (value >> 8);
    dst[2] = (uint8_t) (value >> 16);
    dst[3] = (uint8_t) (value >> 24);
}

// Save an LVGL XRGB8888 draw buffer as a 32-bit top-down BMP.
static bool save_bmp(
    const char *path,
    const lv_draw_buf_t *buf) {
    if (path == NULL ||
        buf == NULL ||
        buf->data == NULL) {
        fprintf(stderr, "Invalid screenshot buffer\n");
        return false;
    }

    const uint32_t width = buf->header.w;
    const uint32_t height = buf->header.h;
    const uint32_t stride = buf->header.stride;

    if (width == 0 || height == 0 || width > UINT32_MAX / 4) {
        fprintf(stderr, "Invalid screenshot dimensions\n");
        return false;
    }

    const uint32_t row_bytes = width * 4;

    if (stride < row_bytes) {
        fprintf(stderr, "Invalid screenshot stride\n");
        return false;
    }

    const uint64_t image_size =
            (uint64_t) row_bytes * height;

    const uint64_t file_size =
            14ULL + 40ULL + image_size;

    if (image_size > UINT32_MAX ||
        file_size > UINT32_MAX) {
        fprintf(stderr, "Screenshot is too large for BMP format\n");
        return false;
    }

    uint8_t header[54] = {0};

    // BMP file header.
    header[0] = 'B';
    header[1] = 'M';

    write_u32_le(header + 2, (uint32_t) file_size);
    write_u32_le(header + 10, 54);

    // BITMAPINFOHEADER.
    write_u32_le(header + 14, 40);
    write_u32_le(header + 18, width);

    // A negative height creates a top-down bitmap.
    write_u32_le(
        header + 22,
        (uint32_t) (-(int32_t) height)
    );

    write_u16_le(header + 26, 1);
    write_u16_le(header + 28, 32);

    write_u32_le(header + 34, (uint32_t) image_size);

    FILE *file = fopen(path, "wb");

    if (file == NULL) {
        perror(path);
        return false;
    }

    bool success = true;

    if (fwrite(header, 1, sizeof(header), file) != sizeof(header)) {
        success = false;
    }

    for (uint32_t y = 0; success && y < height; y++) {
        const uint8_t *row =
                buf->data + (size_t) y * stride;

        if (fwrite(row, 1, row_bytes, file) != row_bytes) {
            success = false;
        }
    }

    if (fclose(file) != 0) {
        success = false;
    }

    if (!success) {
        fprintf(stderr, "Failed to write screenshot: %s\n", path);
        return false;
    }

    printf("Screenshot: %s\n", path);

    return true;
}

// True when every pixel within `margin` of the frame edge is background. On
// this UI the background is black and the nearest content is 18 px from the
// edge (the 430 px charts), so a 2 px margin is a safe, strict check that the
// pixel shift has not pushed anything out of the panel.
static bool border_is_black(const lv_draw_buf_t *buf, int margin) {
    if (buf == NULL || buf->data == NULL || margin <= 0) {
        return true;
    }

    // The 4-bytes-per-pixel walk below assumes the snapshot format; anything
    // else would read the wrong bytes, so skip the check rather than lie.
    if (buf->header.cf != LV_COLOR_FORMAT_XRGB8888) {
        return true;
    }

    const uint32_t width = buf->header.w;
    const uint32_t height = buf->header.h;
    const uint32_t stride = buf->header.stride;
    const uint32_t m = (uint32_t) margin;

    if (width <= 2U * m || height <= 2U * m) {
        return true;
    }

    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *row = buf->data + (size_t) y * stride;

        const bool edge_row = (y < m || y >= height - m);

        for (uint32_t x = 0; x < width; x++) {
            const bool edge_col = (x < m || x >= width - m);

            if (!edge_row && !edge_col) {
                // Interior row: jump to the right edge.
                x = width - m - 1U;
                continue;
            }

            const uint8_t *px = row + (size_t) x * 4U;

            // XRGB8888: the fourth byte is the unused channel (0xFF here), so
            // only the three colour bytes say whether the pixel is background.
            if ((px[0] | px[1] | px[2]) != 0U) {
                fprintf(stderr,
                        "Border check FAILED at (%u,%u): the pixel shift "
                        "reaches the display edge\n",
                        (unsigned) x, (unsigned) y);
                return false;
            }
        }
    }

    return true;
}

// Capture the active LVGL screen and save it as a BMP.
static bool take_shot(const char *dir, int index) {
    lv_draw_buf_t *snapshot = lv_snapshot_take(
        lv_screen_active(),
        LV_COLOR_FORMAT_XRGB8888
    );

    if (snapshot == NULL) {
        fprintf(stderr, "Snapshot failed\n");
        return false;
    }

    if (s_border_check && !border_is_black(snapshot, BORDER_MARGIN_PX)) {
        s_border_failed = true;
    }

    char path[512];

    const int written = snprintf(
        path,
        sizeof(path),
        "%s/sen66_%d.bmp",
        dir,
        index
    );

    if (written < 0 || (size_t) written >= sizeof(path)) {
        fprintf(stderr, "Screenshot path is too long\n");
        lv_draw_buf_destroy(snapshot);
        return false;
    }

    const bool success = save_bmp(path, snapshot);

    lv_draw_buf_destroy(snapshot);

    return success;
}

// -----------------------------------------------------------------------------
// Simulation clock
// -----------------------------------------------------------------------------

// Convert elapsed real time into virtual elapsed seconds.
//
// The calculation avoids multiplying the full millisecond counter by warp,
// reducing the risk of integer overflow.
static bool virtual_elapsed_seconds(
    uint64_t elapsed_ms,
    uint32_t warp,
    uint64_t *out_seconds) {
    if (out_seconds == NULL || warp == 0) {
        return false;
    }

    const uint64_t whole_seconds = elapsed_ms / 1000;
    const uint64_t remaining_ms = elapsed_ms % 1000;

    if (whole_seconds > UINT64_MAX / warp) {
        return false;
    }

    const uint64_t whole_scaled =
            whole_seconds * warp;

    const uint64_t fraction_scaled =
            (remaining_ms * warp) / 1000;

    if (whole_scaled > UINT64_MAX - fraction_scaled) {
        return false;
    }

    *out_seconds = whole_scaled + fraction_scaled;

    return true;
}

static void format_clock(int64_t virtual_time, char out[6]) {
    const int64_t seconds_per_day = 24LL * 3600LL;

    const int64_t day_time =
            positive_mod(virtual_time, seconds_per_day);

    const unsigned hour = (unsigned) (day_time / 3600);
    const unsigned minute = (unsigned) ((day_time / 60) % 60);

    snprintf(
        out,
        6,
        "%02u:%02u",
        hour,
        minute
    );
}

// -----------------------------------------------------------------------------
// History preload
// -----------------------------------------------------------------------------

static void preload_history(
    int64_t virtual_time,
    int scenario) {
    air_history_init(&s_hist, 60);

    // A window that starts empty is its own fixture: the page has to cope with
    // a history that fills up from nothing.
    if (scenario == SC_NOHIST) {
        return;
    }

    // Preload up to three hours of synthetic measurements, or less when the
    // fixture is about a partly filled window. This gives the charts useful
    // data immediately after startup.
    const int64_t start =
            virtual_time - scenario_preload_seconds(scenario);

    air_sample_t sample;

    air_sample_clear(&sample);

    for (int64_t t = start;
         t < virtual_time;
         t += HISTORY_SAMPLE_INTERVAL) {
        if (!scenario_pushes_history(scenario)) {
            // Advance the timeline without storing anything: the window spans
            // the whole chart and has no measurement in it. See SC_HISTEMPTY.
            air_history_push(&s_hist, NULL, (time_t) t);
            continue;
        }

        synth(&sample, t, scenario);

        air_history_push(
            &s_hist,
            &sample,
            (time_t) t
        );
    }
}

// -----------------------------------------------------------------------------
// Synthetic diagnostics
// -----------------------------------------------------------------------------

// The simulator does not compile diag.c, which needs ESP-IDF, so without a
// snapshot the System page would always read "n/a". This fills the same struct
// that diag_collect() fills on the device, so the page and every state the
// marks can take are reachable here exactly as they would be on the panel.
static void make_diag(diag_snapshot_t *snap, int scenario) {
    memset(snap, 0, sizeof(*snap));

    snprintf(snap->version, sizeof(snap->version), "%s", FW_VERSION);
    snprintf(snap->product, sizeof(snap->product), "AirRing");
    snprintf(snap->running_slot, sizeof(snap->running_slot), "ota_0");
    snprintf(snap->ota_state, sizeof(snap->ota_state), "idle");

    for (int i = 0; i < DIAG_SUB_COUNT; i++) {
        snap->subsys[i].avail = DIAG_AVAIL_OK;
    }

    switch (scenario) {
        case SC_NOSENSOR:
            snap->subsys[DIAG_SUB_SEN66].avail = DIAG_AVAIL_UNAVAILABLE;
            break;

        case SC_NONET:
            snap->subsys[DIAG_SUB_WIFI].avail = DIAG_AVAIL_DISABLED;
            snap->subsys[DIAG_SUB_MQTT].avail = DIAG_AVAIL_DISABLED;
            break;

        case SC_NOMIC:
            // The mirror of SC_NOSENSOR: the sound level is the only thing
            // missing, and the air measurements keep reporting.
            snap->subsys[DIAG_SUB_AUDIO].avail = DIAG_AVAIL_UNAVAILABLE;
            break;

        case SC_BAD:
            // A partially working subsystem and an update in flight, so the
            // hollow mark and the percentage are reachable too.
            snap->subsys[DIAG_SUB_AUDIO].avail = DIAG_AVAIL_DEGRADED;
            snap->subsys[DIAG_SUB_MQTT].avail = DIAG_AVAIL_DEGRADED;
            snap->ota_busy = true;
            snap->ota_percent = 42;
            break;

        default:
            break;
    }

    snap->have_heap = true;
    snap->heap_free = 42800;
    snap->have_psram_heap = true;
    snap->psram_free = 3U * 1024U * 1024U;
}

// -----------------------------------------------------------------------------
// Main
// -----------------------------------------------------------------------------

int main(int argc, char **argv) {
    const char *shots_dir;
    int shots_count;
    int warp;
    int page;
    int scenario;
    int64_t offset;
    bool idle_log;
    int64_t wake_at;

    // English is the default language. --lang can override it.
    i18n_set_lang(LANG_EN);

    if (!parse_arguments(
        argc,
        argv,
        &shots_dir,
        &shots_count,
        &warp,
        &page,
        &scenario,
        &offset,
        &idle_log,
        &wake_at)) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    s_idle_log = idle_log;

    if (shots_dir != NULL && !ensure_directory(shots_dir)) {
        return EXIT_FAILURE;
    }

    const int64_t virtual_start =
            INITIAL_HISTORY_SECONDS + offset;

    // Ensure the initial virtual time is representable by time_t.
    if ((int64_t) (time_t) virtual_start != virtual_start) {
        fprintf(stderr, "Virtual clock offset is out of range\n");
        return EXIT_FAILURE;
    }

    // -------------------------------------------------------------------------
    // Initialize LVGL and SDL
    // -------------------------------------------------------------------------

    lv_init();

    lv_tick_set_cb(SDL_GetTicks);

    lv_display_t *display = lv_sdl_window_create(
        HOR_RES,
        VER_RES
    );

    if (display == NULL) {
        fprintf(stderr, "Failed to create SDL display\n");
        return EXIT_FAILURE;
    }

    lv_sdl_window_set_title(
        display,
        "Monitor SEN66 - Simulator"
    );

    // Count real flushes without changing what the SDL driver does.
    s_real_flush = lv_display_get_flush_cb(display);
    lv_display_set_flush_cb(display, counting_flush_cb);

    lv_sdl_mouse_create();

    // -------------------------------------------------------------------------
    // Initialize synthetic history
    // -------------------------------------------------------------------------

    preload_history(
        virtual_start,
        scenario
    );

    // -------------------------------------------------------------------------
    // Initialize UI
    // -------------------------------------------------------------------------

    const ui_config_t cfg = {
        .pages_mask = s_pages_mask != 0
                          ? s_pages_mask
                          : (1U << UI_PAGE_COUNT) - 1U,
        .chart_span_min = 60,
        .brightness = 200,

        // The same stale window the firmware uses: a sample older than this is
        // shown as not current instead of as a live reading.
        .stale_after_s = SIM_STALE_AFTER_S,

        // The Balanced AMOLED care profile, with the shift interval overridable
        // so the shifted layouts can be reached in a few seconds.
        .dim_brightness_percent = OLED_CARE_DIM_PERCENT_DEFAULT,
        .care_enabled = true,
        .care_shift_interval_s = s_shift_interval >= 0
                                     ? (uint16_t) s_shift_interval
                                     : OLED_CARE_SHIFT_INTERVAL_DEFAULT_S,

        // Screenshot mode must not switch to the idle overlay unless
        // --idle-after asks for it, so the dimmed view can be captured too.
        .screen_timeout_s = shots_dir != NULL
                                ? (s_idle_after >= 0 ? (uint16_t) s_idle_after : 0)
                                : (s_idle_after >= 0 ? (uint16_t) s_idle_after : 20),
    };

    ui_init(
        &s_hist,
        &cfg,
        sim_set_brightness,
        sim_set_sleep
    );

    // Feed the System page the same snapshot struct that diag_collect() fills on
    // the device. It arrives after ui_init() here too, in the same order as on
    // the panel.
    diag_snapshot_t snap;

    make_diag(&snap, scenario);
    ui_set_system(&snap);

    // A fixed page is used when --page was supplied.
    // Otherwise screenshot mode starts at the summary page and rotates.
    if (page >= 0) {
        ui_goto_page(page);
    } else if (shots_dir != NULL) {
        ui_goto_page(0);
    }

    printf(
        "SEN66 simulator started: scenario=%s, warp=%d, offset=%" PRId64 "\n",
        scenario_name(scenario),
        warp,
        offset
    );

    printf(
        "AMOLED care: %s, pixel shift every %us, dim to %u%% of brightness\n",
        cfg.care_enabled ? "on" : "off",
        (unsigned) cfg.care_shift_interval_s,
        (unsigned) cfg.dim_brightness_percent
    );

    // -------------------------------------------------------------------------
    // Runtime state
    // -------------------------------------------------------------------------

    const uint64_t start_ms = SDL_GetTicks64();

    if (s_stats) {
        s_perf_freq = SDL_GetPerformanceFrequency();
    }

    uint64_t next_ui_tick_ms =
            start_ms + UI_TICK_INTERVAL_MS;

    uint64_t next_shot_ms =
            start_ms + SCREENSHOT_INITIAL_DELAY_MS;

    uint64_t next_page_ms =
            start_ms + PAGE_CHANGE_INTERVAL_MS;

    int shot_index = 0;
    int exit_code = EXIT_SUCCESS;

    int64_t last_virtual_second = -1;

    bool wake_done = false;
    bool battery_done = false;
    bool brightness_done = false;
    uint64_t next_log_ms = 0;
    uint32_t last_logged_shifts = 0;

    air_sample_t sample;
    air_sample_clear(&sample);

    // --burst: the update-cost probe, before anything is rendered.
    run_burst_probe(virtual_start, scenario);

    // -------------------------------------------------------------------------
    // Main event loop
    // -------------------------------------------------------------------------

    for (;;) {
        const uint64_t handler_start = s_perf_freq != 0
                                           ? SDL_GetPerformanceCounter()
                                           : 0;

        uint32_t sleep_ms = lv_timer_handler();

        if (s_perf_freq != 0) {
            const uint64_t handler_end = SDL_GetPerformanceCounter();

            s_handler_ms +=
                    (double) (handler_end - handler_start) * 1000.0 /
                    (double) s_perf_freq;
            s_handler_calls++;
        }

        if (sleep_ms == LV_NO_TIMER_READY || sleep_ms > 20) {
            sleep_ms = 20;
        }

        if (sleep_ms == 0) {
            sleep_ms = 1;
        }

        SDL_Delay(sleep_ms);

        const uint64_t now_ms = SDL_GetTicks64();
        const uint64_t elapsed_ms = now_ms - start_ms;

        // ---------------------------------------------------------------------
        // Advance virtual clock
        // ---------------------------------------------------------------------

        uint64_t elapsed_virtual_s;

        if (!virtual_elapsed_seconds(
            elapsed_ms,
            (uint32_t) warp,
            &elapsed_virtual_s)) {
            fprintf(stderr, "Virtual clock overflow\n");
            exit_code = EXIT_FAILURE;
            break;
        }

        if (elapsed_virtual_s >
            (uint64_t) (INT64_MAX - virtual_start)) {
            fprintf(stderr, "Virtual clock exceeded its supported range\n");
            exit_code = EXIT_FAILURE;
            break;
        }

        const int64_t virtual_now =
                virtual_start + (int64_t) elapsed_virtual_s;

        // ---------------------------------------------------------------------
        // Update measurements
        // ---------------------------------------------------------------------

        if (virtual_now != last_virtual_second) {
            last_virtual_second = virtual_now;

            synth(
                &sample,
                virtual_now,
                scenario
            );

            // The history stores a measurement only when the fixture says the
            // window has one. SC_HISTEMPTY advances the clock with an empty
            // slot while the live reading stays valid, which is the only way
            // to reach "a current number over a window with no data".
            air_history_push(
                &s_hist,
                scenario_pushes_history(scenario) ? &sample : NULL,
                (time_t) virtual_now
            );

            ui_update(&sample);

            char hhmm[6];
            format_clock(virtual_now, hhmm);

            // Simulated battery:
            // Interactive mode gradually drains the battery.
            // Screenshot mode uses a stable level.
            int battery;

            if (shots_dir != NULL) {
                battery = BATTERY_SCREENSHOT_LEVEL;
            } else {
                const uint64_t elapsed_since_start =
                        (uint64_t) (virtual_now - virtual_start);

                const uint64_t drained =
                        elapsed_since_start / BATTERY_DRAIN_INTERVAL_S;

                battery = drained >= BATTERY_FULL
                              ? 0
                              : BATTERY_FULL - (int) drained;
            }

            ui_set_ip("192.168.1.42");

            ui_set_status(
                hhmm,
                scenario_has_net(scenario),
                scenario_has_net(scenario),
                "",
                battery,
                false
            );
        }

        // ---------------------------------------------------------------------
        // Update inactivity and power management using real time.
        // ---------------------------------------------------------------------

        while (now_ms >= next_ui_tick_ms) {
            ui_tick_1s();
            next_ui_tick_ms += UI_TICK_INTERVAL_MS;
        }

        // ---------------------------------------------------------------------
        // Forced wake
        //
        // The desktop cannot be touched, so --wake-at drives ui_wake() the same
        // way the touch callback does. It checks that the skeleton of the wake
        // path works: brightness restored, drawing enabled again, refreshes
        // resumed.
        // ---------------------------------------------------------------------

        if (!wake_done && wake_at > 0 &&
            elapsed_ms >= (uint64_t) wake_at * 1000U) {
            wake_done = true;
            ui_wake();
        }

        // ---------------------------------------------------------------------
        // Simulated power source
        //
        // --battery-after unplugs the cable once. Switching to battery must not
        // wake the screen: the idle timer keeps running and the shorter battery
        // profile takes over.
        // ---------------------------------------------------------------------

        if (!battery_done && s_battery_after >= 0 &&
            elapsed_ms >= (uint64_t) s_battery_after * 1000U) {
            battery_done = true;
            ui_set_on_battery(true);
        }

        // The web panel's brightness slider, exactly as webcfg.c drives it:
        // request from the "server" side, applied by the UI tick.
        if (!brightness_done && s_brightness_after >= 0 &&
            elapsed_ms >= (uint64_t) s_brightness_after * 1000U) {
            brightness_done = true;
            ui_request_brightness(120);
        }

        // ---------------------------------------------------------------------
        // Screen power log
        //
        // Printed from the first dim onwards, throttled to 4 Hz. "flushes" is
        // cumulative: while asleep it must not move, which is the proof that
        // the invisible screen is not being redrawn.
        // ---------------------------------------------------------------------

        if (s_idle_log && now_ms >= next_log_ms) {
            ui_power_debug_t power;

            ui_power_debug(&power);

            oled_care_stats_t care;
            ui_care_debug(&care);

            // A pixel shift is an event: it is worth a line even in ACTIVE,
            // where the periodic log is off.
            const bool shifted = (care.shifts != last_logged_shifts);

            if (power.state != UI_PWR_ACTIVE ||
                s_sleep_requests > 0 ||
                shifted) {
                next_log_ms = now_ms + 250;
                last_logged_shifts = care.shifts;

                printf(
                    "[idle] t=%" PRId64 "s state=%u idle=%us timeout=%us "
                    "reason=%u wake=%u batt=%d level=%d sleep_req=%u "
                    "panel_sleep=%d shift=%+d,%+d shifts=%u flushes=%u\n",
                    virtual_now - virtual_start,
                    (unsigned) power.state,
                    (unsigned) power.idle_s,
                    (unsigned) power.timeout_s,
                    (unsigned) power.reason,
                    (unsigned) power.wake,
                    power.on_battery ? 1 : 0,
                    s_panel_level,
                    (unsigned) s_sleep_requests,
                    s_panel_asleep ? 1 : 0,
                    (int) care.offset.x,
                    (int) care.offset.y,
                    (unsigned) care.shifts,
                    (unsigned) s_flush_count
                );

                fflush(stdout);
            }
        }

        // ---------------------------------------------------------------------
        // Screenshot page rotation
        // ---------------------------------------------------------------------

        if (shots_dir != NULL &&
            page < 0 &&
            shot_index < shots_count) {
            while (now_ms >= next_page_ms) {
                ui_goto_page(
                    shot_index % UI_PAGE_COUNT
                );

                next_page_ms += PAGE_CHANGE_INTERVAL_MS;
            }
        }

        // ---------------------------------------------------------------------
        // Screenshot capture
        // ---------------------------------------------------------------------

        if (shots_dir != NULL &&
            now_ms >= next_shot_ms) {
            if (!take_shot(shots_dir, shot_index)) {
                exit_code = EXIT_FAILURE;
                break;
            }

            if (s_border_failed) {
                exit_code = EXIT_FAILURE;
                break;
            }

            shot_index++;

            if (shot_index >= shots_count) {
                printf(
                    "Captured %d screenshot(s)\n",
                    shot_index
                );

                break;
            }

            next_shot_ms += SCREENSHOT_INTERVAL_MS;
        }
    }

    if (s_stats) {
        printf(
            "Draw work: calls=%u flushes=%u pixels=%" PRIu64 " "
            "handler_total=%.1f ms handler_per_call=%.3f ms "
            "virtual_seconds=%" PRId64 "\n",
            (unsigned) s_handler_calls,
            (unsigned) s_flush_count,
            s_flush_pixels,
            s_handler_ms,
            s_handler_calls != 0 ? s_handler_ms / (double) s_handler_calls : 0.0,
            (int64_t) (last_virtual_second - virtual_start)
        );
    }

    return exit_code;
}
