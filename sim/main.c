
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
#include "history.h"
#include "i18n.h"
#include "ui.h"

#define HOR_RES 466
#define VER_RES 466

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
    SC_BAD
};

static air_history_t s_hist;

// -----------------------------------------------------------------------------
// Command-line parsing
// -----------------------------------------------------------------------------

static void print_usage(const char *program)
{
    printf(
        "Usage: %s [OPTIONS]\n"
        "\n"
        "Options:\n"
        "  --help                 Show this help\n"
        "  --lang CODE            UI language: en, ru, de, es\n"
        "  --page N               Open page 0-5\n"
        "  --warp N               Virtual time speed (default: 1)\n"
        "  --scenario NAME        good, normal or bad\n"
        "  --offset SEC           Shift the virtual clock and simulation phase\n"
        "  --shots DIR N          Save N BMP screenshots to DIR and exit\n"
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
    int64_t *out)
{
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

    *out = (int64_t)value;
    return true;
}

static bool parse_scenario(const char *name, int *scenario)
{
    if (name == NULL || scenario == NULL) {
        return false;
    }

    if (strcmp(name, "good") == 0) {
        *scenario = SC_GOOD;
        return true;
    }

    if (strcmp(name, "normal") == 0) {
        *scenario = SC_NORMAL;
        return true;
    }

    if (strcmp(name, "bad") == 0) {
        *scenario = SC_BAD;
        return true;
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
    int64_t *offset)
{
    *shots_dir = NULL;
    *shots_count = 0;
    *warp = 1;
    *page = -1;
    *scenario = SC_NORMAL;
    *offset = 0;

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
            *shots_count = (int)count;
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

            *page = (int)value;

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

            *warp = (int)value;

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
                fprintf(stderr,
                        "Unknown scenario. Use good, normal or bad\n");
                return false;
            }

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

static bool ensure_directory(const char *path)
{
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
static int64_t positive_mod(int64_t value, int64_t divisor)
{
    const int64_t result = value % divisor;
    return result < 0 ? result + divisor : result;
}

// Generate a periodic phase in radians.
static float phase(float time, float period)
{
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
    int scenario)
{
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
        1.0f - expf(-(float)cycle / 420.0f);

    float co2 =
        430.0f + 900.0f * occupancy * bias;

    co2 += 12.0f * sinf(phase((float)positive_mod(t, 23248), 37.0f));

    // Cooking activity causes temporary PM and VOC spikes.
    const int64_t cook = positive_mod(t, 3600);

    const float cook_delta =
        ((float)cook - 2400.0f) / 180.0f;

    const float spike =
        expf(-(cook_delta * cook_delta));

    float pm25 =
        (3.0f + 22.0f * spike) * bias;

    pm25 += 0.8f * sinf(
        phase((float)positive_mod(t, 1446), 23.0f)
    );

    if (pm25 < 0.0f) {
        pm25 = 0.0f;
    }

    const float voc =
        90.0f +
        120.0f * spike * bias +
        18.0f * sinf(
            phase((float)positive_mod(t, 56549), 900.0f)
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
            phase((float)positive_mod(t, 15080), 2400.0f)
        ) +
        6.0f * spike;

    sample->v[AIR_TEMP] =
        22.2f +
        1.6f * sinf(
            phase((float)positive_mod(t, 22620), 3600.0f)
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
            phase((float)positive_mod(t, 69), 11.0f)
        );

    sample->valid = true;
    sample->age_s = 0;
}

// -----------------------------------------------------------------------------
// BMP screenshot writer
// -----------------------------------------------------------------------------

static void write_u16_le(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)(value & 0xFF);
    dst[1] = (uint8_t)(value >> 8);
}

static void write_u32_le(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value & 0xFF);
    dst[1] = (uint8_t)(value >> 8);
    dst[2] = (uint8_t)(value >> 16);
    dst[3] = (uint8_t)(value >> 24);
}

// Save an LVGL XRGB8888 draw buffer as a 32-bit top-down BMP.
static bool save_bmp(
    const char *path,
    const lv_draw_buf_t *buf)
{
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
        (uint64_t)row_bytes * height;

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

    write_u32_le(header + 2, (uint32_t)file_size);
    write_u32_le(header + 10, 54);

    // BITMAPINFOHEADER.
    write_u32_le(header + 14, 40);
    write_u32_le(header + 18, width);

    // A negative height creates a top-down bitmap.
    write_u32_le(
        header + 22,
        (uint32_t)(-(int32_t)height)
    );

    write_u16_le(header + 26, 1);
    write_u16_le(header + 28, 32);

    write_u32_le(header + 34, (uint32_t)image_size);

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
            buf->data + (size_t)y * stride;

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

// Capture the active LVGL screen and save it as a BMP.
static bool take_shot(const char *dir, int index)
{
    lv_draw_buf_t *snapshot = lv_snapshot_take(
        lv_screen_active(),
        LV_COLOR_FORMAT_XRGB8888
    );

    if (snapshot == NULL) {
        fprintf(stderr, "Snapshot failed\n");
        return false;
    }

    char path[512];

    const int written = snprintf(
        path,
        sizeof(path),
        "%s/sen66_%d.bmp",
        dir,
        index
    );

    if (written < 0 || (size_t)written >= sizeof(path)) {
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
    uint64_t *out_seconds)
{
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

static void format_clock(int64_t virtual_time, char out[6])
{
    const int64_t seconds_per_day = 24LL * 3600LL;

    const int64_t day_time =
        positive_mod(virtual_time, seconds_per_day);

    const unsigned hour = (unsigned)(day_time / 3600);
    const unsigned minute = (unsigned)((day_time / 60) % 60);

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
    int scenario)
{
    air_history_init(&s_hist, 60);

    // Preload exactly three hours of synthetic measurements.
    // This gives the charts useful data immediately after startup.
    const int64_t start =
        virtual_time - INITIAL_HISTORY_SECONDS;

    air_sample_t sample;

    air_sample_clear(&sample);

    for (int64_t t = start;
         t < virtual_time;
         t += HISTORY_SAMPLE_INTERVAL) {

        synth(&sample, t, scenario);

        air_history_push(
            &s_hist,
            &sample,
            (time_t)t
        );
    }
}

// -----------------------------------------------------------------------------
// Main
// -----------------------------------------------------------------------------

int main(int argc, char **argv)
{
    const char *shots_dir;
    int shots_count;
    int warp;
    int page;
    int scenario;
    int64_t offset;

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
            &offset)) {

        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (shots_dir != NULL && !ensure_directory(shots_dir)) {
        return EXIT_FAILURE;
    }

    const int64_t virtual_start =
        INITIAL_HISTORY_SECONDS + offset;

    // Ensure the initial virtual time is representable by time_t.
    if ((int64_t)(time_t)virtual_start != virtual_start) {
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
        .pages_mask = (1U << UI_PAGE_COUNT) - 1U,
        .chart_span_min = 60,
        .brightness = 200,
        .night_brightness = 20,

        // Screenshot mode must not switch to the idle overlay.
        .screen_timeout_s = shots_dir != NULL ? 0 : 20,
    };

    ui_init(
        &s_hist,
        &cfg,
        NULL
    );

    // A fixed page is used when --page was supplied.
    // Otherwise screenshot mode starts at the summary page and rotates.
    if (page >= 0) {
        ui_goto_page(page);
    } else if (shots_dir != NULL) {
        ui_goto_page(0);
    }

    printf(
        "SEN66 simulator started: scenario=%s, warp=%d, offset=%" PRId64 "\n",
        scenario == SC_GOOD ? "good" :
        scenario == SC_BAD ? "bad" : "normal",
        warp,
        offset
    );

    // -------------------------------------------------------------------------
    // Runtime state
    // -------------------------------------------------------------------------

    const uint64_t start_ms = SDL_GetTicks64();

    uint64_t next_ui_tick_ms =
        start_ms + UI_TICK_INTERVAL_MS;

    uint64_t next_shot_ms =
        start_ms + SCREENSHOT_INITIAL_DELAY_MS;

    uint64_t next_page_ms =
        start_ms + PAGE_CHANGE_INTERVAL_MS;

    int shot_index = 0;
    int exit_code = EXIT_SUCCESS;

    int64_t last_virtual_second = -1;

    air_sample_t sample;
    air_sample_clear(&sample);

    // -------------------------------------------------------------------------
    // Main event loop
    // -------------------------------------------------------------------------

    for (;;) {
        uint32_t sleep_ms = lv_timer_handler();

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
                (uint32_t)warp,
                &elapsed_virtual_s)) {

            fprintf(stderr, "Virtual clock overflow\n");
            exit_code = EXIT_FAILURE;
            break;
        }

        if (elapsed_virtual_s >
            (uint64_t)(INT64_MAX - virtual_start)) {

            fprintf(stderr, "Virtual clock exceeded its supported range\n");
            exit_code = EXIT_FAILURE;
            break;
        }

        const int64_t virtual_now =
            virtual_start + (int64_t)elapsed_virtual_s;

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

            air_history_push(
                &s_hist,
                &sample,
                (time_t)virtual_now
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
                    (uint64_t)(virtual_now - virtual_start);

                const uint64_t drained =
                    elapsed_since_start / BATTERY_DRAIN_INTERVAL_S;

                battery = drained >= BATTERY_FULL
                    ? 0
                    : BATTERY_FULL - (int)drained;
            }

            ui_set_ip("192.168.1.42");

            ui_set_status(
                hhmm,
                true,
                true,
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

    return exit_code;
}
