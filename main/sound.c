#include "sound.h"
#include "board.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// -----------------------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------------------

static const char *TAG = "sound";

#define ES8311_ADDR                 0x18

#define SAMPLE_RATE                 16000
#define MCLK_MULT                   256

#define SOUND_QUEUE_LENGTH          4
#define SOUND_TASK_STACK_SIZE       3072
#define SOUND_TASK_PRIORITY         4
#define SOUND_TASK_CORE             0

#define SOUND_WRITE_TIMEOUT_MS      200
#define SOUND_PA_STARTUP_MS         5

#define I2S_BUFFER_SAMPLES          512
#define I2S_SILENCE_SAMPLES         256

// ES8311 registers.
#define REG_RESET                   0x00
#define REG_CLK_MANAGER             0x01
#define REG_CLK_MANAGER2            0x02
#define REG_ADC_OSR                 0x03
#define REG_DAC_OSR                 0x04
#define REG_CLK_DIV                 0x05
#define REG_BCLK_DIV                0x06
#define REG_LRCK_H                  0x07
#define REG_LRCK_L                  0x08

#define REG_SDP_IN                  0x09
#define REG_SDP_OUT                 0x0A

#define REG_POWER_ANALOG            0x0D
#define REG_POWER_DIGITAL           0x0E

#define REG_DAC_POWER               0x12
#define REG_DAC_OUTPUT              0x13

#define REG_DAC_CTRL                0x31
#define REG_DAC_VOLUME              0x32

#define REG_CHIP_ID                 0xFD

// DAC control register.
#define DAC_MUTE_MASK               (1U << 6)

// 0xBF represents 0 dB.
// Values above 0xBF provide positive gain and are deliberately not used.
#define DAC_VOLUME_MAX_CODE         0xBF

// ES8311 register 0x32: 0x00 = -95.5 dB, 0xBF = 0 dB.
#define DAC_VOLUME_ZERO_DB          191

// -----------------------------------------------------------------------------
// Internal state
// -----------------------------------------------------------------------------

static i2s_chan_handle_t s_tx;
static i2s_chan_handle_t s_rx;

static i2c_master_dev_handle_t s_codec;

static QueueHandle_t s_queue;
static SemaphoreHandle_t s_mutex;

// Audio *output* readiness: the ES8311 is configured and the notification
// task is running. This is what sound_available() and sound_play() depend on.
static volatile bool s_ready;

// Shared I2S clock core readiness: the TX channel is enabled and therefore
// generating MCLK/BCLK/WS. The ES7210 microphone needs only this, not the
// ES8311, so it stays true even when the output codec fails.
static volatile bool s_clocks_ready;

static bool s_tx_enabled;
static bool s_pa_configured;

static uint8_t s_volume = 60;

// -----------------------------------------------------------------------------
// I2C synchronization
// -----------------------------------------------------------------------------

// The mutex protects ES8311 register access and initialization.
// Create it before starting application tasks.
static esp_err_t ensure_mutex(void) {
    if (s_mutex != NULL) {
        return ESP_OK;
    }

    s_mutex = xSemaphoreCreateMutex();

    if (s_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create codec mutex");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

#define SOUND_LOCK() \
    do { \
        if (s_mutex != NULL) { \
            xSemaphoreTake(s_mutex, portMAX_DELAY); \
        } \
    } while (0)

#define SOUND_UNLOCK() \
    do { \
        if (s_mutex != NULL) { \
            xSemaphoreGive(s_mutex); \
        } \
    } while (0)

// -----------------------------------------------------------------------------
// Codec register access
// -----------------------------------------------------------------------------
//
// All _locked functions must be called while holding s_mutex.
// -----------------------------------------------------------------------------

static esp_err_t codec_write_locked(uint8_t reg, uint8_t value) {
    if (s_codec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t data[2] = {
        reg,
        value
    };

    return i2c_master_transmit(
        s_codec,
        data,
        sizeof(data),
        100
    );
}

static esp_err_t codec_read_locked(uint8_t reg, uint8_t *value) {
    if (s_codec == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (value == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return i2c_master_transmit_receive(
        s_codec,
        &reg,
        1,
        value,
        1,
        100
    );
}

// Read-modify-write while preserving unrelated register bits.
static esp_err_t codec_update_bits_locked(
    uint8_t reg,
    uint8_t mask,
    uint8_t value) {
    uint8_t current;

    ESP_RETURN_ON_ERROR(
        codec_read_locked(reg, &current),
        TAG,
        "register read 0x%02X failed",
        reg
    );

    const uint8_t updated = (uint8_t) (
        (current & (uint8_t) ~mask) |
        (value & mask)
    );

    if (updated == current) {
        return ESP_OK;
    }

    return codec_write_locked(reg, updated);
}

// -----------------------------------------------------------------------------
// Volume control
// -----------------------------------------------------------------------------

// Convert a volume percentage to an ES8311 DAC register value.
//
// The mapping is based on amplitude:
//
//   100% -> 0 dB
//    50% -> approximately -6 dB
//    10% -> -20 dB
//     1% -> -40 dB
//
// The ES8311 has 0.5 dB steps.
// Positive digital gain is intentionally avoided.
static uint8_t volume_to_register(uint8_t percent) {
    if (percent == 0) {
        return 0;
    }

    const float amplitude = (float) percent / 100.0f;
    const float gain_db = 20.0f * log10f(amplitude);

    int code = (int) lrintf(
        (float) DAC_VOLUME_ZERO_DB + gain_db * 2.0f
    );

    if (code < 0) {
        code = 0;
    }

    if (code > DAC_VOLUME_MAX_CODE) {
        code = DAC_VOLUME_MAX_CODE;
    }

    return (uint8_t) code;
}

static esp_err_t codec_set_volume_locked(uint8_t percent) {
    const uint8_t volume_reg = volume_to_register(percent);

    if (percent == 0) {
        // Reduce the digital volume and enable hardware mute.
        ESP_RETURN_ON_ERROR(
            codec_write_locked(REG_DAC_VOLUME, volume_reg),
            TAG,
            "failed to set DAC volume"
        );

        return codec_update_bits_locked(
            REG_DAC_CTRL,
            DAC_MUTE_MASK,
            DAC_MUTE_MASK
        );
    }

    // Program the volume before removing mute to avoid a sudden output step.
    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_DAC_VOLUME, volume_reg),
        TAG,
        "failed to set DAC volume"
    );

    return codec_update_bits_locked(
        REG_DAC_CTRL,
        DAC_MUTE_MASK,
        0
    );
}

// -----------------------------------------------------------------------------
// ES8311 initialization
// -----------------------------------------------------------------------------

// Configure the ES8311 for 16 kHz, 16-bit I2S operation.
//
// Clock configuration is based on the board's working configuration:
// MCLK = 4.096 MHz, BCLK divider = 4, LRCK = 0x00FF.
static esp_err_t codec_init_locked(void) {
    uint8_t value;

    // Reset.
    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_RESET, 0x1F),
        TAG,
        "codec reset"
    );

    vTaskDelay(pdMS_TO_TICKS(20));

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_RESET, 0x00),
        TAG,
        "codec reset release"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_RESET, 0x80),
        TAG,
        "codec power on"
    );

    // Enable codec clocks.
    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_CLK_MANAGER, 0x3F),
        TAG,
        "clock manager"
    );

    // Preserve unrelated clock settings.
    ESP_RETURN_ON_ERROR(
        codec_read_locked(REG_CLK_MANAGER2, &value),
        TAG,
        "clock manager 2 read"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(
            REG_CLK_MANAGER2,
            value & 0x07
        ),
        TAG,
        "clock manager 2 write"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_ADC_OSR, 0x10),
        TAG,
        "ADC oversampling"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_DAC_OSR, 0x10),
        TAG,
        "DAC oversampling"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_CLK_DIV, 0x00),
        TAG,
        "clock divider"
    );

    ESP_RETURN_ON_ERROR(
        codec_read_locked(REG_BCLK_DIV, &value),
        TAG,
        "BCLK divider read"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(
            REG_BCLK_DIV,
            (uint8_t)((value & 0xE0) | 0x03)
        ),
        TAG,
        "BCLK divider write"
    );

    ESP_RETURN_ON_ERROR(
        codec_read_locked(REG_LRCK_H, &value),
        TAG,
        "LRCK high read"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(
            REG_LRCK_H,
            (uint8_t)(value & 0xC0)
        ),
        TAG,
        "LRCK high write"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_LRCK_L, 0xFF),
        TAG,
        "LRCK low"
    );

    // Configure codec as I2S slave, 16-bit samples.
    ESP_RETURN_ON_ERROR(
        codec_read_locked(REG_RESET, &value),
        TAG,
        "SDP mode read"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(
            REG_RESET,
            (uint8_t)(value & 0xBF)
        ),
        TAG,
        "SDP mode write"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_SDP_IN, 3 << 2),
        TAG,
        "SDP input"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_SDP_OUT, 3 << 2),
        TAG,
        "SDP output"
    );

    // Enable analog and digital codec blocks.
    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_POWER_ANALOG, 0x01),
        TAG,
        "analog power"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_POWER_DIGITAL, 0x02),
        TAG,
        "digital power"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_DAC_POWER, 0x00),
        TAG,
        "DAC power"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(REG_DAC_OUTPUT, 0x10),
        TAG,
        "DAC output"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(0x1C, 0x6A),
        TAG,
        "codec analog configuration"
    );

    ESP_RETURN_ON_ERROR(
        codec_write_locked(0x37, 0x08),
        TAG,
        "codec DAC configuration"
    );

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// I2S resource cleanup
// -----------------------------------------------------------------------------

// Release resources allocated during a failed initialization.
//
// The TX channel may have been enabled. Disable it before deleting the
// channel handles. The RX channel is not enabled by this module.
static void cleanup_i2s(void) {
    s_clocks_ready = false;

    if (s_tx_enabled && s_tx != NULL) {
        const esp_err_t err = i2s_channel_disable(s_tx);

        if (err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Failed to disable I2S TX: %s",
                esp_err_to_name(err)
            );
        }

        s_tx_enabled = false;
    }

    if (s_rx != NULL) {
        const esp_err_t err = i2s_del_channel(s_rx);

        if (err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Failed to delete I2S RX: %s",
                esp_err_to_name(err)
            );
        }

        s_rx = NULL;
    }

    if (s_tx != NULL) {
        const esp_err_t err = i2s_del_channel(s_tx);

        if (err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Failed to delete I2S TX: %s",
                esp_err_to_name(err)
            );
        }

        s_tx = NULL;
    }
}

// Release the audio *output* stage: the ES8311 codec, the notification queue
// and the speaker amplifier GPIO.
//
// The shared I2S clock core is deliberately left untouched. The microphone
// depends on it and it must survive an ES8311 failure.
static void cleanup_output(void) {
    s_ready = false;

    // Never leave the external amplifier enabled after failed initialization.
    if (s_pa_configured) {
        gpio_set_level(BOARD_I2S_PIN_PA_EN, 0);
    }

    if (s_queue != NULL) {
        vQueueDelete(s_queue);
        s_queue = NULL;
    }

    if (s_codec != NULL) {
        const esp_err_t err = i2c_master_bus_rm_device(s_codec);

        if (err == ESP_OK) {
            s_codec = NULL;
        } else {
            ESP_LOGW(
                TAG,
                "Failed to remove codec I2C device: %s",
                esp_err_to_name(err)
            );
        }
    }

    if (s_pa_configured) {
        gpio_reset_pin(BOARD_I2S_PIN_PA_EN);
        s_pa_configured = false;
    }
}

// Release every resource owned by this module, including the shared I2S
// clock core. Only used when the clock core itself could not be brought up.
static void cleanup_init(void) {
    cleanup_output();

    cleanup_i2s();
}

// -----------------------------------------------------------------------------
// I2S audio output
// -----------------------------------------------------------------------------

typedef struct {
    uint16_t hz;
    uint16_t ms;
    uint16_t gap_ms;
} tone_t;

// Write a complete buffer, handling partial transfers.
// ESP-IDF reports the number of bytes actually written through bytes_written.
static esp_err_t write_samples(
    const int16_t *samples,
    size_t sample_count) {
    if (s_tx == NULL || samples == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    size_t total_bytes = sample_count * sizeof(int16_t);
    size_t offset = 0;

    const uint8_t *data = (const uint8_t *) samples;

    while (offset < total_bytes) {
        size_t written = 0;

        esp_err_t err = i2s_channel_write(
            s_tx,
            data + offset,
            total_bytes - offset,
            &written,
            SOUND_WRITE_TIMEOUT_MS
        );

        if (err != ESP_OK) {
            return err;
        }

        if (written == 0 ||
            written > total_bytes - offset ||
            (written % sizeof(int16_t)) != 0) {
            return ESP_FAIL;
        }

        offset += written;
    }

    return ESP_OK;
}

// Generate a square-wave tone and optional silence following it.
static esp_err_t play_tone(const tone_t *tone) {
    if (tone == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (tone->hz > 0) {
        if (tone->hz >= SAMPLE_RATE / 2) {
            return ESP_ERR_INVALID_ARG;
        }

        const uint32_t sample_count =
                (uint32_t) SAMPLE_RATE * tone->ms / 1000U;

        const uint32_t period =
                SAMPLE_RATE / tone->hz;

        if (period < 2) {
            return ESP_ERR_INVALID_ARG;
        }

        static int16_t buffer[I2S_BUFFER_SAMPLES];

        uint32_t done = 0;

        while (done < sample_count) {
            const uint32_t remaining = sample_count - done;

            const size_t count =
                    remaining > I2S_BUFFER_SAMPLES
                        ? I2S_BUFFER_SAMPLES
                        : (size_t) remaining;

            for (size_t i = 0; i < count; i++) {
                const uint32_t position =
                        (done + (uint32_t) i) % period;

                buffer[i] = position < period / 2
                                ? 6000
                                : -6000;
            }

            esp_err_t err = write_samples(buffer, count);

            if (err != ESP_OK) {
                return err;
            }

            done += (uint32_t) count;
        }
    }

    if (tone->gap_ms > 0) {
        static const int16_t silence[I2S_SILENCE_SAMPLES] = {0};

        uint32_t remaining =
                (uint32_t) SAMPLE_RATE * tone->gap_ms / 1000U;

        while (remaining > 0) {
            const size_t count =
                    remaining > I2S_SILENCE_SAMPLES
                        ? I2S_SILENCE_SAMPLES
                        : (size_t) remaining;

            esp_err_t err = write_samples(silence, count);

            if (err != ESP_OK) {
                return err;
            }

            remaining -= (uint32_t) count;
        }
    }

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Sound effects
// -----------------------------------------------------------------------------

static const tone_t ALERT_SEQUENCE[] = {
    {880, 180, 90},
    {880, 180, 0},
};

static const tone_t CLEAR_SEQUENCE[] = {
    {880, 120, 20},
    {660, 160, 0},
};

static const tone_t TEST_SEQUENCE[] = {
    {660, 120, 40},
    {880, 120, 40},
    {1100, 160, 0},
};

static esp_err_t play_sequence(
    const tone_t *sequence,
    size_t count) {
    for (size_t i = 0; i < count; i++) {
        esp_err_t err = play_tone(&sequence[i]);

        if (err != ESP_OK) {
            return err;
        }
    }

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Notification task
// -----------------------------------------------------------------------------

static void sound_task(void *arg) {
    (void) arg;

    sound_effect_t effect;

    for (;;) {
        if (xQueueReceive(
                s_queue,
                &effect,
                portMAX_DELAY) != pdTRUE) {
            continue;
        }

        const tone_t *sequence = NULL;
        size_t sequence_count = 0;

        switch (effect) {
            case SOUND_ALERT:
                sequence = ALERT_SEQUENCE;
                sequence_count =
                        sizeof(ALERT_SEQUENCE) / sizeof(ALERT_SEQUENCE[0]);
                break;

            case SOUND_CLEAR:
                sequence = CLEAR_SEQUENCE;
                sequence_count =
                        sizeof(CLEAR_SEQUENCE) / sizeof(CLEAR_SEQUENCE[0]);
                break;

            case SOUND_TEST:
                sequence = TEST_SEQUENCE;
                sequence_count =
                        sizeof(TEST_SEQUENCE) / sizeof(TEST_SEQUENCE[0]);
                break;

            default:
                ESP_LOGW(TAG, "Ignoring invalid sound effect: %d", effect);
                continue;
        }

        // Enable the external amplifier only while playing notifications.
        esp_err_t err = gpio_set_level(
            BOARD_I2S_PIN_PA_EN,
            1
        );

        if (err != ESP_OK) {
            ESP_LOGE(
                TAG,
                "Failed to enable speaker amplifier: %s",
                esp_err_to_name(err)
            );
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(SOUND_PA_STARTUP_MS));

        err = play_sequence(
            sequence,
            sequence_count
        );

        // Always disable the amplifier after playback, including errors.
        const esp_err_t pa_err = gpio_set_level(
            BOARD_I2S_PIN_PA_EN,
            0
        );

        if (err != ESP_OK) {
            ESP_LOGW(
                TAG,
                "Sound playback failed: %s",
                esp_err_to_name(err)
            );
        }

        if (pa_err != ESP_OK) {
            ESP_LOGE(
                TAG,
                "Failed to disable speaker amplifier: %s",
                esp_err_to_name(pa_err)
            );
        }
    }
}

// -----------------------------------------------------------------------------
// Shared I2S clock core
// -----------------------------------------------------------------------------
//
// The TX channel is the clock master of the full-duplex pair: it generates
// MCLK, BCLK and WS for both directions. The ES8311 needs them to emit sound,
// and the ES7210 microphone needs them to capture. They are therefore created
// and enabled independently of the output codec.
// -----------------------------------------------------------------------------

// Create the full-duplex I2S channels and configure them.
//
// No clocks are generated yet: the channels are only enabled later, so the
// success path keeps the original ordering in which the ES8311 is configured
// before MCLK starts.
static esp_err_t clock_core_create(void) {
    i2s_chan_config_t chan_cfg =
            I2S_CHANNEL_DEFAULT_CONFIG(
                I2S_NUM_0,
                I2S_ROLE_MASTER
            );

    // Keep clocks active when no audio samples are queued.
    chan_cfg.auto_clear = true;

    esp_err_t err = i2s_new_channel(
        &chan_cfg,
        &s_tx,
        &s_rx
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to create I2S channels: %s",
            esp_err_to_name(err)
        );
        return err;
    }

    i2s_std_config_t tx_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),

        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT,
            I2S_SLOT_MODE_MONO
        ),

        .gpio_cfg = {
            .mclk = BOARD_I2S_PIN_MCLK,
            .bclk = BOARD_I2S_PIN_BCLK,
            .ws = BOARD_I2S_PIN_LRCLK,
            .dout = BOARD_I2S_PIN_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };

    tx_cfg.clk_cfg.mclk_multiple = MCLK_MULT;

    err = i2s_channel_init_std_mode(
        s_tx,
        &tx_cfg
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to initialize I2S TX: %s",
            esp_err_to_name(err)
        );
        cleanup_i2s();
        return err;
    }

    // The ES7210 microphone captures on the same physical buses and shares the
    // clocks generated by the TX channel.
    i2s_std_config_t rx_cfg = tx_cfg;

    rx_cfg.gpio_cfg.dout = I2S_GPIO_UNUSED;
    rx_cfg.gpio_cfg.din = BOARD_I2S_PIN_DIN;

    err = i2s_channel_init_std_mode(
        s_rx,
        &rx_cfg
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to initialize I2S RX: %s",
            esp_err_to_name(err)
        );
        cleanup_i2s();
        return err;
    }

    // RX is intentionally not enabled here.
    // mic.c controls its activation and audio capture lifecycle.
    return ESP_OK;
}

// Start the shared clocks. Marks the clock core ready.
static esp_err_t clock_core_enable(void) {
    if (s_clocks_ready) {
        return ESP_OK;
    }

    const esp_err_t err = i2s_channel_enable(s_tx);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to enable I2S TX: %s",
            esp_err_to_name(err)
        );
        return err;
    }

    s_tx_enabled = true;
    s_clocks_ready = true;

    return ESP_OK;
}

// Register and configure the ES8311 output codec on the board I2C bus.
//
// Must be called while holding s_mutex.
static esp_err_t output_codec_init(i2c_master_bus_handle_t bus) {
    const i2c_device_config_t codec_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = ES8311_ADDR,
        .scl_speed_hz = 400000,
    };

    esp_err_t err = i2c_master_bus_add_device(
        bus,
        &codec_cfg,
        &s_codec
    );

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to register ES8311: %s",
            esp_err_to_name(err)
        );
        return err;
    }

    uint8_t chip_id = 0;

    err = codec_read_locked(
        REG_CHIP_ID,
        &chip_id
    );

    if (err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "ES8311 does not respond at 0x%02X",
            ES8311_ADDR
        );
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(
        TAG,
        "ES8311 detected (chip ID 0x%02X)",
        chip_id
    );

    err = codec_init_locked();

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "ES8311 initialization failed: %s",
            esp_err_to_name(err)
        );
        return err;
    }

    // Apply the volume configured before initialization.
    err = codec_set_volume_locked(s_volume);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "Failed to configure initial volume: %s",
            esp_err_to_name(err)
        );
        return err;
    }

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Initialization
// -----------------------------------------------------------------------------

esp_err_t sound_init(i2c_master_bus_handle_t bus) {
    if (bus == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_ready) {
        return ESP_OK;
    }

    esp_err_t err = ensure_mutex();

    if (err != ESP_OK) {
        return err;
    }

    SOUND_LOCK();

    // Clean up resources left from a previous unsuccessful initialization.
    // An already running clock core must be preserved: it is shared with the
    // microphone, which does not need the ES8311 at all.
    if (s_clocks_ready) {
        cleanup_output();
    } else {
        cleanup_init();
    }

    // -------------------------------------------------------------------------
    // Shared I2S channels
    // -------------------------------------------------------------------------
    //
    // Created first and independently of the output stage. The TX channel is
    // the clock master that the ES7210 microphone depends on, so microphone
    // capture must not be blocked by the speaker codec or the amplifier GPIO.

    if (!s_clocks_ready) {
        err = clock_core_create();

        if (err != ESP_OK) {
            goto fail;
        }
    }

    // -------------------------------------------------------------------------
    // Speaker amplifier GPIO
    // -------------------------------------------------------------------------

    const gpio_config_t pa_cfg = {
        .pin_bit_mask = 1ULL << BOARD_I2S_PIN_PA_EN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    err = gpio_config(&pa_cfg);

    if (err != ESP_OK) {
        goto fail;
    }

    s_pa_configured = true;

    err = gpio_set_level(
        BOARD_I2S_PIN_PA_EN,
        0
    );

    if (err != ESP_OK) {
        goto fail;
    }

    // -------------------------------------------------------------------------
    // ES8311 output codec
    // -------------------------------------------------------------------------

    err = output_codec_init(bus);

    if (err != ESP_OK) {
        // Audible notifications are unavailable. The shared clock core is
        // independent of the ES8311 and must survive so that microphone
        // capture keeps working.
        goto fail;
    }

    // -------------------------------------------------------------------------
    // Notification queue
    // -------------------------------------------------------------------------

    s_queue = xQueueCreate(
        SOUND_QUEUE_LENGTH,
        sizeof(sound_effect_t)
    );

    if (s_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create notification queue");
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    // -------------------------------------------------------------------------
    // Enable the shared clocks
    // -------------------------------------------------------------------------
    //
    // Everything needed by the microphone is in place from here on, so the
    // clocks are started even if the notification task below cannot be
    // created.

    err = clock_core_enable();

    if (err != ESP_OK) {
        goto fail;
    }

    // -------------------------------------------------------------------------
    // Notification task
    // -------------------------------------------------------------------------

    BaseType_t task_result = xTaskCreatePinnedToCore(
        sound_task,
        "sound",
        SOUND_TASK_STACK_SIZE,
        NULL,
        SOUND_TASK_PRIORITY,
        NULL,
        SOUND_TASK_CORE
    );

    if (task_result != pdPASS) {
        ESP_LOGE(TAG, "Failed to create sound task");
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    s_ready = true;

    SOUND_UNLOCK();

    ESP_LOGI(
        TAG,
        "Audio initialized (ES8311, %d Hz, volume %u%%)",
        SAMPLE_RATE,
        s_volume
    );

    return ESP_OK;

fail:
    if (s_tx != NULL) {
        // The shared I2S channels were created, so microphone capture can
        // survive an output-stage failure. Discard only the output stage and
        // make sure the clocks the microphone needs are actually running.
        cleanup_output();

        if (clock_core_enable() == ESP_OK) {
            ESP_LOGW(
                TAG,
                "Audio output unavailable (%s); shared I2S clocks kept for the microphone",
                esp_err_to_name(err)
            );
        } else {
            // Without clocks neither output nor capture can work.
            cleanup_init();
        }
    } else {
        cleanup_init();
    }

    SOUND_UNLOCK();

    return err;
}

// -----------------------------------------------------------------------------
// Public API
// -----------------------------------------------------------------------------

bool sound_available(void) {
    return s_ready;
}

bool sound_clocks_ready(void) {
    return s_clocks_ready;
}

i2s_chan_handle_t sound_i2s_rx(void) {
    return s_clocks_ready ? s_rx : NULL;
}

void sound_play(sound_effect_t fx) {
    if (!s_ready || s_queue == NULL) {
        return;
    }

    if (fx < SOUND_ALERT || fx >= SOUND_EFFECT_COUNT) {
        ESP_LOGW(TAG, "Ignoring invalid sound effect: %d", fx);
        return;
    }

    // Non-blocking: notification is discarded when the queue is full.
    if (xQueueSend(s_queue, &fx, 0) != pdTRUE) {
        ESP_LOGD(TAG, "Notification queue full; effect discarded");
    }
}

void sound_set_volume(uint8_t percent) {
    if (percent > 100) {
        percent = 100;
    }

    // Allow setting the desired volume before sound_init().
    if (s_mutex == NULL) {
        s_volume = percent;
        return;
    }

    SOUND_LOCK();

    s_volume = percent;

    esp_err_t err = ESP_OK;

    if (s_codec != NULL) {
        err = codec_set_volume_locked(percent);
    }

    SOUND_UNLOCK();

    if (err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Failed to update codec volume: %s",
            esp_err_to_name(err)
        );
    }
}
