#include "mic.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "board.h"
#include "sound.h"

#include "driver/i2s_std.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// -----------------------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------------------

#define ES7210_ADDR                 0x40

#define SAMPLE_RATE                 16000
#define WINDOW_MS                   125

#define READ_BUFFER_FRAMES          256
#define I2S_CHANNELS                2

#define I2S_FRAME_BYTES             (I2S_CHANNELS * sizeof(int16_t))
#define READ_BUFFER_BYTES           (READ_BUFFER_FRAMES * I2S_FRAME_BYTES)

#define MIC_TASK_STACK_SIZE         3072
#define MIC_TASK_PRIORITY           4
#define MIC_TASK_CORE               0

#define I2C_TIMEOUT_MS              100
#define I2S_READ_TIMEOUT_MS         500

// Report a measurement as unavailable when no complete window has arrived for
// this long. The task produces one window every WINDOW_MS, so this tolerates
// several dropped reads but never presents a frozen level as a live reading
// when the I2S RX path dies at runtime.
#define MEASUREMENT_STALE_US        (2000000LL)

#define MIC_FLOOR_DBFS              (-96.0f)

#define ES7210_GAIN_30DB            0x0A
#define ES7210_MIC_ENABLE           0x10
#define ES7210_GAIN_MIC_ENABLED     (ES7210_GAIN_30DB | ES7210_MIC_ENABLE)

// ES7210 register addresses.
#define REG_RESET                   0x00
#define REG_CLOCK_OFF               0x01
#define REG_MAIN_CLOCK              0x02
#define REG_LRCK_DIV_H              0x04
#define REG_LRCK_DIV_L              0x05
#define REG_POWER_DOWN              0x06
#define REG_OSR                     0x07
#define REG_MODE                    0x08
#define REG_TIME_CONTROL0           0x09
#define REG_TIME_CONTROL1           0x0A

#define REG_INTERFACE1              0x11
#define REG_INTERFACE2              0x12

#define REG_ADC12_HPF2              0x23
#define REG_ADC12_HPF1              0x22
#define REG_ADC34_HPF2              0x20
#define REG_ADC34_HPF1              0x21

#define REG_ANALOG                  0x40
#define REG_MIC12_BIAS              0x41
#define REG_MIC34_BIAS              0x42

#define REG_MIC1_GAIN               0x43
#define REG_MIC2_GAIN               0x44
#define REG_MIC3_GAIN               0x45
#define REG_MIC4_GAIN               0x46

#define REG_MIC1_POWER              0x47
#define REG_MIC2_POWER              0x48
#define REG_MIC3_POWER              0x49
#define REG_MIC4_POWER              0x4A

#define REG_MIC12_POWER             0x4B
#define REG_MIC34_POWER             0x4C

/*
 * Input selection for the existing two-slot standard I2S configuration:
 *
 *   Left  -> MIC1, physical microphone
 *   Right -> MIC3, playback reference
 *
 * MIC2 is the second physical microphone, but it is not used by this
 * two-slot configuration. Capturing MIC2 requires the four-slot TDM
 * configuration used by the official Waveshare voice profile.
 */
#define ES7210_ENABLE_MIC1          1
#define ES7210_ENABLE_MIC3          1

// -----------------------------------------------------------------------------
// Module state
// -----------------------------------------------------------------------------

static const char *TAG = "mic";

static i2c_master_dev_handle_t s_dev;
static i2s_chan_handle_t s_rx;

static TaskHandle_t s_task;

static bool s_ready;
static bool s_rx_enabled;
static bool s_codec_touched;

static char s_status_text[64] = "not initialized";

static portMUX_TYPE s_data_mux = portMUX_INITIALIZER_UNLOCKED;

static float s_level_dbfs = NAN;
static float s_peak_dbfs = NAN;

// Timestamp of the last complete measurement window, in microseconds.
// Zero means that no window has ever been produced.
static int64_t s_level_time_us;

static uint32_t s_reads;
static uint32_t s_fails;

// -----------------------------------------------------------------------------
// Status and measurements synchronization
// -----------------------------------------------------------------------------

static void set_status(const char *status) {
    if (status == NULL) {
        return;
    }

    portENTER_CRITICAL(&s_data_mux);

    snprintf(
        s_status_text,
        sizeof(s_status_text),
        "%s",
        status
    );

    portEXIT_CRITICAL(&s_data_mux);
}

static void set_measurement(float level, float peak) {
    portENTER_CRITICAL(&s_data_mux);

    s_level_dbfs = level;
    s_peak_dbfs = peak;

    if (!isnan(level)) {
        s_level_time_us = esp_timer_get_time();
    }

    portEXIT_CRITICAL(&s_data_mux);
}

// Return a measurement, or NAN when the last window is too old to be trusted.
// Must be called while holding s_data_mux.
static float measurement_value(float value) {
    if (isnan(value)) {
        return NAN;
    }

    if (s_level_time_us == 0 ||
        esp_timer_get_time() - s_level_time_us > MEASUREMENT_STALE_US) {
        return NAN;
    }

    return value;
}

static void count_read(void) {
    portENTER_CRITICAL(&s_data_mux);
    s_reads++;
    portEXIT_CRITICAL(&s_data_mux);
}

static uint32_t count_failure(void) {
    portENTER_CRITICAL(&s_data_mux);

    s_fails++;
    const uint32_t result = s_fails;

    portEXIT_CRITICAL(&s_data_mux);

    return result;
}

// -----------------------------------------------------------------------------
// I2C register access
// -----------------------------------------------------------------------------

static esp_err_t reg_write(uint8_t reg, uint8_t value) {
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t data[2] = {
        reg,
        value,
    };

    return i2c_master_transmit(
        s_dev,
        data,
        sizeof(data),
        I2C_TIMEOUT_MS
    );
}

// -----------------------------------------------------------------------------
// Codec input selection
// -----------------------------------------------------------------------------

static esp_err_t codec_select_inputs(uint8_t *out_clock_off) {
    if (out_clock_off == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /*
     * Start with all microphone clocks disabled.
     */
    uint8_t clock_off = 0x3F;

    /*
     * Configure the gain registers to 30 dB.
     *
     * Bit 4 selects/enables an individual microphone channel.
     * Clear it first for every channel.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC1_GAIN, ES7210_GAIN_30DB),
        TAG,
        "MIC1 gain"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC2_GAIN, ES7210_GAIN_30DB),
        TAG,
        "MIC2 gain"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC3_GAIN, ES7210_GAIN_30DB),
        TAG,
        "MIC3 gain"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC4_GAIN, ES7210_GAIN_30DB),
        TAG,
        "MIC4 gain"
    );

    /*
     * Disable both ADC groups before selecting the required channels.
     *
     * 0x4B controls MIC1/MIC2.
     * 0x4C controls MIC3/MIC4.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC12_POWER, 0xFF),
        TAG,
        "MIC12 power down"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC34_POWER, 0xFF),
        TAG,
        "MIC34 power down"
    );

#if ES7210_ENABLE_MIC1
    /*
     * MIC1 belongs to the MIC1/MIC2 group.
     *
     * The official ES7210 driver clears clock mask 0x0B for this group.
     */
    clock_off &= (uint8_t) ~0x0B;

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC12_POWER, 0x00),
        TAG,
        "MIC12 power"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(
            REG_MIC1_GAIN,
            ES7210_GAIN_MIC_ENABLED
        ),
        TAG,
        "MIC1 enable"
    );
#endif

#if ES7210_ENABLE_MIC3
    /*
     * MIC3 belongs to the MIC3/MIC4 group.
     *
     * The official ES7210 driver clears clock mask 0x15 for this group.
     */
    clock_off &= (uint8_t) ~0x15;

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC34_POWER, 0x00),
        TAG,
        "MIC34 power"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(
            REG_MIC3_GAIN,
            ES7210_GAIN_MIC_ENABLED
        ),
        TAG,
        "MIC3 enable"
    );
#endif

    /*
     * For MIC1 + MIC3:
     *
     *   0x3F & ~0x0B & ~0x15 = 0x20
     *
     * Save the resulting clock configuration for codec start.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_CLOCK_OFF, clock_off),
        TAG,
        "microphone clocks"
    );

    *out_clock_off = clock_off;

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// ES7210 configuration
// -----------------------------------------------------------------------------

static esp_err_t codec_configure(uint8_t *out_clock_off) {
    if (out_clock_off == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_LOGI(TAG, "Resetting ES7210");

    /*
     * Hardware/software reset.
     *
     * The official driver uses 0xFF followed by 0x41.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_RESET, 0xFF),
        TAG,
        "reset"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_RESET, 0x41),
        TAG,
        "reset release"
    );

    vTaskDelay(pdMS_TO_TICKS(10));

    /*
     * Initially disable all ADC clocks.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_CLOCK_OFF, 0x3F),
        TAG,
        "clock off"
    );

    /*
     * Power-up timing.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_TIME_CONTROL0, 0x30),
        TAG,
        "time control 0"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_TIME_CONTROL1, 0x30),
        TAG,
        "time control 1"
    );

    /*
     * Enable slave mode.
     *
     * ESP32-S3 generates MCLK, BCLK and WS.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_MODE, 0x00),
        TAG,
        "slave mode"
    );

    /*
     * Analog power configuration for VDDA = 3.3 V.
     *
     * 0x43 is the value used by the official Espressif driver.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_ANALOG, 0x43),
        TAG,
        "analog power"
    );

    /*
     * Microphone bias: 2.87 V.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC12_BIAS, 0x70),
        TAG,
        "MIC12 bias"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC34_BIAS, 0x70),
        TAG,
        "MIC34 bias"
    );

    /*
     * Clock configuration for:
     *
     *   MCLK = 4.096 MHz
     *   LRCK = 16 kHz
     *   MCLK/LRCK = 256
     *
     * MAINCLK = 0xC1
     * OSR     = 0x20
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_OSR, 0x20),
        TAG,
        "OSR"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MAIN_CLOCK, 0xC1),
        TAG,
        "main clock"
    );

    /*
     * Preserve the divider values used by the existing 16 kHz setup.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_LRCK_DIV_H, 0x01),
        TAG,
        "LRCK divider high"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_LRCK_DIV_L, 0x00),
        TAG,
        "LRCK divider low"
    );

    /*
     * High-pass filter configuration.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_ADC12_HPF2, 0x2A),
        TAG,
        "ADC12 HPF2"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_ADC12_HPF1, 0x0A),
        TAG,
        "ADC12 HPF1"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_ADC34_HPF2, 0x0A),
        TAG,
        "ADC34 HPF2"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_ADC34_HPF1, 0x2A),
        TAG,
        "ADC34 HPF1"
    );

    /*
     * I2S standard format, 16-bit samples.
     *
     * Register 0x12 remains 0x00: this is the two-slot standard I2S
     * configuration used by sound.c, not the four-slot TDM profile.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_INTERFACE1, 0x60),
        TAG,
        "I2S interface"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_INTERFACE2, 0x00),
        TAG,
        "I2S interface mode"
    );

    /*
     * Select MIC1 and MIC3 and save their clock-off configuration.
     */
    ESP_RETURN_ON_ERROR(
        codec_select_inputs(out_clock_off),
        TAG,
        "microphone selection"
    );

    ESP_LOGI(
        TAG,
        "ES7210 configured: 16-bit I2S, 16 kHz, clock_off=0x%02X",
        *out_clock_off
    );

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Codec start / stop
// -----------------------------------------------------------------------------

static esp_err_t codec_start(uint8_t clock_off) {
    /*
     * Restore the clock configuration for selected microphones.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_CLOCK_OFF, clock_off),
        TAG,
        "clock configuration"
    );

    /*
     * Enable ADC power.
     *
     * 0x04 disables the DLL, so it must not be used here.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_POWER_DOWN, 0x00),
        TAG,
        "power up"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_ANALOG, 0x43),
        TAG,
        "analog enable"
    );

    /*
     * Enable microphone power blocks.
     * Channel selection is applied again below.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC1_POWER, 0x08),
        TAG,
        "MIC1 power"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC2_POWER, 0x08),
        TAG,
        "MIC2 power"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC3_POWER, 0x08),
        TAG,
        "MIC3 power"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_MIC4_POWER, 0x08),
        TAG,
        "MIC4 power"
    );

    /*
     * Re-apply the selected ADC groups after powering the microphone
     * input blocks.
     */
    uint8_t ignored_clock_off = 0;

    ESP_RETURN_ON_ERROR(
        codec_select_inputs(&ignored_clock_off),
        TAG,
        "restore microphone selection"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_ANALOG, 0x43),
        TAG,
        "analog start"
    );

    /*
     * Start the converter using the official ES7210 sequence.
     */
    ESP_RETURN_ON_ERROR(
        reg_write(REG_RESET, 0x71),
        TAG,
        "ADC start"
    );

    ESP_RETURN_ON_ERROR(
        reg_write(REG_RESET, 0x41),
        TAG,
        "ADC start release"
    );

    return ESP_OK;
}

static void codec_power_down(void) {
    if (s_dev == NULL) {
        return;
    }

    /*
     * Best-effort shutdown. Do not replace the original error with a
     * cleanup error.
     */
    (void) reg_write(REG_MIC1_POWER, 0xFF);
    (void) reg_write(REG_MIC2_POWER, 0xFF);
    (void) reg_write(REG_MIC3_POWER, 0xFF);
    (void) reg_write(REG_MIC4_POWER, 0xFF);

    (void) reg_write(REG_MIC12_POWER, 0xFF);
    (void) reg_write(REG_MIC34_POWER, 0xFF);

    (void) reg_write(REG_ANALOG, 0xC0);
    (void) reg_write(REG_CLOCK_OFF, 0x7F);
    (void) reg_write(REG_POWER_DOWN, 0x07);
}

// -----------------------------------------------------------------------------
// Initialization rollback
// -----------------------------------------------------------------------------

static void cleanup_init(void) {
    /*
     * Stop the codec before disabling the RX channel.
     * The TX channel belongs to sound.c and remains enabled.
     */
    if (s_codec_touched) {
        codec_power_down();
        s_codec_touched = false;
    }

    if (s_rx_enabled && s_rx != NULL) {
        const esp_err_t err = i2s_channel_disable(s_rx);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Cannot disable I2S RX: %s",
                     esp_err_to_name(err));
        }

        s_rx_enabled = false;
    }

    /*
     * The I2S channel itself is owned by sound.c.
     * Do not delete it here.
     */
    s_rx = NULL;

    if (s_dev != NULL) {
        const esp_err_t err = i2c_master_bus_rm_device(s_dev);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Cannot remove ES7210 I2C device: %s",
                     esp_err_to_name(err));
        }

        s_dev = NULL;
    }

    s_ready = false;
    s_task = NULL;

    set_measurement(NAN, NAN);
}

// -----------------------------------------------------------------------------
// Measurement task
// -----------------------------------------------------------------------------

static void mic_task(void *arg) {
    (void) arg;

    /*
     * 256 stereo frames:
     *
     *   256 * 2 channels * 2 bytes = 1024 bytes
     *
     * Static allocation avoids consuming task stack.
     */
    static int16_t buffer[READ_BUFFER_FRAMES * I2S_CHANNELS];

    const int frames_per_window =
            SAMPLE_RATE * WINDOW_MS / 1000;

    int64_t sum_squares = 0;
    int window_samples = 0;
    int32_t peak = 0;

    ESP_LOGI(
        TAG,
        "Measurement task started: %d Hz, %d ms windows",
        SAMPLE_RATE,
        WINDOW_MS
    );

    for (;;) {
        size_t bytes_read = 0;

        const esp_err_t err = i2s_channel_read(
            s_rx,
            buffer,
            sizeof(buffer),
            &bytes_read,
            pdMS_TO_TICKS(I2S_READ_TIMEOUT_MS)
        );

        if (err != ESP_OK) {
            const uint32_t failures = count_failure();

            if ((failures & 0x3FU) == 1U) {
                ESP_LOGW(
                    TAG,
                    "I2S read failed (%lu): %s",
                    (unsigned long)failures,
                    esp_err_to_name(err)
                );
            }

            /*
             * A timeout already consumed the configured blocking period.
             * For other errors, yield explicitly to avoid a tight loop.
             */
            if (err != ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }

            continue;
        }

        count_read();

        if (bytes_read == 0) {
            continue;
        }

        if (bytes_read > sizeof(buffer)) {
            ESP_LOGW(TAG, "I2S returned an invalid byte count");
            count_failure();
            continue;
        }

        /*
         * A complete frame consists of two signed 16-bit samples.
         * Ignore an incomplete trailing frame defensively.
         */
        if ((bytes_read % I2S_FRAME_BYTES) != 0) {
            ESP_LOGW(TAG, "I2S returned an incomplete stereo frame");
            count_failure();
        }

        const size_t frames = bytes_read / I2S_FRAME_BYTES;

        for (size_t i = 0; i < frames; i++) {
            /*
             * Interleaved standard stereo I2S:
             *
             *   buffer[i * 2]     = left  (MIC1)
             *   buffer[i * 2 + 1] = right (MIC3 playback reference)
             *
             * The right channel is intentionally ignored.
             */
            const int32_t sample = buffer[i * I2S_CHANNELS];

            sum_squares += (int64_t) sample * sample;

            const int32_t absolute =
                    sample < 0 ? -sample : sample;

            if (absolute > peak) {
                peak = absolute;
            }

            window_samples++;

            if (window_samples >= frames_per_window) {
                const double rms = sqrt(
                    (double) sum_squares / (double) window_samples
                );

                float level_dbfs = MIC_FLOOR_DBFS;
                float peak_dbfs = MIC_FLOOR_DBFS;

                if (rms > 0.5) {
                    level_dbfs =
                            20.0f * log10f((float) (rms / 32768.0));
                }

                if (peak > 0) {
                    peak_dbfs =
                            20.0f * log10f((float) peak / 32768.0f);
                }

                set_measurement(level_dbfs, peak_dbfs);

                sum_squares = 0;
                window_samples = 0;
                peak = 0;
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Public API
// -----------------------------------------------------------------------------

esp_err_t mic_init(i2c_master_bus_handle_t bus) {
    if (bus == NULL) {
        set_status("invalid I2C bus");
        return ESP_ERR_INVALID_ARG;
    }

    if (s_ready) {
        return ESP_OK;
    }

    if (s_dev != NULL || s_rx_enabled || s_task != NULL) {
        set_status("previous initialization incomplete");
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * The shared I2S clock core must be running: the ES7210 is configured as
     * an I2S slave and relies on the MCLK/BCLK/WS generated by the TX channel
     * owned by sound.c.
     *
     * This deliberately does NOT require the ES8311 output stage. The speech
     * codec has nothing to do with MCLK generation, so an ES8311 failure must
     * not take the microphone down with it.
     */
    if (!sound_clocks_ready()) {
        set_status("shared I2S clocks are not running");
        return ESP_ERR_INVALID_STATE;
    }

    s_rx = sound_i2s_rx();

    if (s_rx == NULL) {
        set_status("no I2S RX channel");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Checking ES7210 at I2C address 0x%02X", ES7210_ADDR);

    /*
     * The ES7210 does not provide a documented chip ID register.
     * Use I2C address probing instead of reading an invented ID.
     */
    esp_err_t err = i2c_master_probe(
        bus,
        ES7210_ADDR,
        I2C_TIMEOUT_MS
    );

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ES7210 did not respond at 0x%02X",
                 ES7210_ADDR);

        set_status("ES7210 not responding");
        s_rx = NULL;

        return ESP_ERR_NOT_FOUND;
    }

    const i2c_device_config_t device_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ES7210_ADDR,
        .scl_speed_hz = 400000,
    };

    err = i2c_master_bus_add_device(
        bus,
        &device_cfg,
        &s_dev
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot add ES7210 I2C device: %s",
                 esp_err_to_name(err));

        set_status("cannot add ES7210 I2C device");
        s_rx = NULL;

        return err;
    }

    ESP_LOGI(TAG, "ES7210 detected");

    /*
     * From this point we may need to power down the codec on failure.
     */
    s_codec_touched = true;

    /*
     * Enable the RX channel only after sound_init() has enabled TX.
     * TX keeps generating shared MCLK/BCLK/WS.
     */
    err = i2s_channel_enable(s_rx);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot enable I2S RX: %s",
                 esp_err_to_name(err));

        set_status("cannot enable I2S RX");
        goto fail;
    }

    s_rx_enabled = true;

    /*
     * Allow shared I2S clocks to stabilize before configuring ES7210.
     */
    vTaskDelay(pdMS_TO_TICKS(20));

    uint8_t clock_off = 0;

    err = codec_configure(&clock_off);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 configuration failed: %s",
                 esp_err_to_name(err));

        set_status("ES7210 configuration failed");
        goto fail;
    }

    err = codec_start(clock_off);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ES7210 start failed: %s",
                 esp_err_to_name(err));

        set_status("ES7210 start failed");
        goto fail;
    }

    vTaskDelay(pdMS_TO_TICKS(20));

    /*
     * Start the measurement task.
     *
     * Check the return value: reporting mic_available() without a
     * running measurement task would be misleading.
     */
    const BaseType_t task_result = xTaskCreatePinnedToCore(
        mic_task,
        "mic",
        MIC_TASK_STACK_SIZE,
        NULL,
        MIC_TASK_PRIORITY,
        &s_task,
        MIC_TASK_CORE
    );

    if (task_result != pdPASS) {
        ESP_LOGE(TAG, "Cannot create microphone measurement task");

        s_task = NULL;
        set_status("cannot create measurement task");

        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    portENTER_CRITICAL(&s_data_mux);

    s_level_dbfs = NAN;
    s_peak_dbfs = NAN;
    s_level_time_us = 0;
    s_reads = 0;
    s_fails = 0;

    snprintf(
        s_status_text,
        sizeof(s_status_text),
        "ok"
    );

    s_ready = true;

    portEXIT_CRITICAL(&s_data_mux);

    ESP_LOGI(
        TAG,
        "Microphone initialized: %d Hz, %d ms window, "
        "MIC1 left channel, 30 dB gain",
        SAMPLE_RATE,
        WINDOW_MS
    );

    return ESP_OK;

fail:
    cleanup_init();
    return err;
}

bool mic_available(void) {
    portENTER_CRITICAL(&s_data_mux);
    const bool ready = s_ready;
    portEXIT_CRITICAL(&s_data_mux);

    return ready;
}

float mic_level_dbfs(void) {
    portENTER_CRITICAL(&s_data_mux);
    const float value = measurement_value(s_level_dbfs);
    portEXIT_CRITICAL(&s_data_mux);

    return value;
}

float mic_peak_dbfs(void) {
    portENTER_CRITICAL(&s_data_mux);
    const float value = measurement_value(s_peak_dbfs);
    portEXIT_CRITICAL(&s_data_mux);

    return value;
}

void mic_status_text(char *buf, size_t len) {
    if (buf == NULL || len == 0U) {
        return;
    }

    portENTER_CRITICAL(&s_data_mux);

    const bool ready = s_ready;
    const uint32_t reads = s_reads;
    const uint32_t fails = s_fails;
    const bool stale = ready && isnan(measurement_value(s_level_dbfs));

    // Formatted inside the section, into the caller's buffer: the whole
    // sentence is produced atomically, so a second reader cannot observe a
    // half-written one. The formats are integer-only, so this does not
    // allocate while interrupts are off.
    if (!ready) {
        snprintf(
            buf,
            len,
            "%s",
            s_status_text
        );
    } else if (stale) {
        snprintf(
            buf,
            len,
            "no live measurements (%lu reads, %lu errors)",
            (unsigned long) reads,
            (unsigned long) fails
        );
    } else {
        snprintf(
            buf,
            len,
            "ok (%lu reads, %lu errors)",
            (unsigned long) reads,
            (unsigned long) fails
        );
    }

    portEXIT_CRITICAL(&s_data_mux);
}
