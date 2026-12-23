#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_err.h"

// -----------------------------------------------------------------------------
// Sound notification driver
//
// Hardware:
//   ES8311 audio codec
//   External speaker amplifier
//   Shared I2S interface with ES7210 microphones
//
// Audio format:
//   16 kHz
//   16-bit samples
//   I2S Philips standard format
//
// Sounds are generated synthetically. No audio files or SD card are required.
// -----------------------------------------------------------------------------

typedef enum {
    SOUND_ALERT = 0, // Two beeps: CO2 exceeded its threshold.
    SOUND_CLEAR, // Descending tone: air quality recovered.
    SOUND_TEST, // Test notification.
    SOUND_EFFECT_COUNT
} sound_effect_t;

/**
 * @brief Initialize the audio subsystem.
 *
 * Two independent stages are brought up:
 *
 *   1. The shared I2S clock core: the TX and RX channels on I2S_NUM_0, with
 *      the TX channel enabled so it generates MCLK/BCLK/WS. This is the only
 *      audio prerequisite of the ES7210 microphone.
 *   2. The ES8311 output codec and the notification task. Only this stage
 *      makes sound_available() true and sound_play() effective.
 *
 * The TX clocks are started once the ES8311 is configured. If stage 2 fails,
 * the clocks are still started: the device loses audible notifications but
 * keeps microphone capture and the noise measurement. Call
 * sound_clocks_ready() to decide whether the microphone can be started.
 *
 * The RX channel is initialized but its activation is managed by mic.c.
 *
 * The speaker amplifier is disabled by default.
 *
 * @param bus Existing I2C master bus.
 *
 * @return ESP_OK on success.
 *         ESP_ERR_INVALID_ARG if bus is NULL.
 *         ESP_ERR_NO_MEM if memory allocation fails.
 *         ESP_ERR_NOT_FOUND if the codec does not respond.
 *         Other ESP-IDF error codes on initialization failure.
 */
esp_err_t sound_init(i2c_master_bus_handle_t bus);

/**
 * @brief Check whether the audio output subsystem is initialized.
 *
 * False does not mean that microphone capture is unavailable.
 * Use sound_clocks_ready() for that.
 */
bool sound_available(void);

/**
 * @brief Check whether the shared I2S clock core is running.
 *
 * True once the TX channel is enabled and generating MCLK/BCLK/WS.
 *
 * The microphone depends on this and not on the ES8311, so this stays true
 * when the ES8311 output stage fails.
 */
bool sound_clocks_ready(void);

/**
 * @brief Queue a sound notification.
 *
 * Non-blocking. Notifications are discarded if the queue is full
 * or the audio subsystem is unavailable.
 *
 * @param fx Sound effect identifier.
 */
void sound_play(sound_effect_t fx);

/**
 * @brief Set the DAC output volume.
 *
 * Range: 0..100.
 *
 * The volume is mapped logarithmically to the ES8311 DAC range.
 * The maximum level is limited to 0 dB to avoid positive digital gain.
 *
 * Zero enables hardware DAC mute.
 *
 * @param percent Requested volume percentage.
 */
void sound_set_volume(uint8_t percent);

/**
 * @brief Get the initialized I2S receive channel.
 *
 * The channel shares BCLK, WS and MCLK with the speaker TX channel.
 * Its operation and enabling are managed by mic.c.
 *
 * @return I2S RX channel handle, or NULL if the shared clock core is not
 *         running.
 */
i2s_chan_handle_t sound_i2s_rx(void);
