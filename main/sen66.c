#include "sen66.h"
#include "board.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_rom_sys.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "sen66";

#define SEN66_ADDR 0x6B

// SEN66 I2C command IDs (datasheet, section 4.8)

// Measurement
#define CMD_START_MEASUREMENT              0x0021
#define CMD_STOP_MEASUREMENT               0x0104
#define CMD_GET_DATA_READY                 0x0202
#define CMD_READ_VALUES                    0x0300
#define CMD_READ_NUMBER_CONCENTRATION      0x0316
#define CMD_READ_RAW_VALUES                0x0405

// Configuration
#define CMD_TEMP_OFFSET                    0x60B2
#define CMD_TEMP_ACCELERATION              0x6100
#define CMD_AMBIENT_PRESSURE               0x6720
#define CMD_SENSOR_ALTITUDE                0x6736

// VOC / NOx algorithms
#define CMD_VOC_ALGO_TUNING                0x60D0
#define CMD_VOC_ALGO_STATE                 0x6181
#define CMD_NOX_ALGO_TUNING                0x60E1

// CO2
#define CMD_FORCED_CO2_RECAL               0x6707
#define CMD_CO2_FACTORY_RESET              0x6754
#define CMD_CO2_ASC                        0x6711

// Maintenance
#define CMD_FAN_CLEAN                      0x5607
#define CMD_ACTIVATE_SHT_HEATER            0x6765
#define CMD_GET_SHT_HEATER_MEASUREMENTS    0x6790

// Device information and diagnostics
#define CMD_PRODUCT_TYPE                   0xD002
#define CMD_PRODUCT_NAME                   0xD014
#define CMD_SERIAL_NUMBER                  0xD033
#define CMD_GET_VERSION                    0xD100
#define CMD_READ_STATUS                    0xD206
#define CMD_READ_AND_CLEAR_STATUS          0xD210
#define CMD_DEVICE_RESET                   0xD304

// Values returned by the sensor while it is warming up
#define UNKNOWN_U16 0xFFFF
#define UNKNOWN_I16 0x7FFF

#define CMD_WRITE_MAX_WORDS 8
#define CMD_READ_MAX_WORDS  16

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static int s_sda = -1;
static int s_scl = -1;

static bool s_present;
static SemaphoreHandle_t s_mutex;

// The SEN66 protocol uses write -> wait -> read sequences.
// The I2C driver's internal lock only protects individual transfers,
// so this mutex protects the complete logical transaction.
#define SEN66_LOCK() \
    do { \
        if (s_mutex) { \
            xSemaphoreTake(s_mutex, portMAX_DELAY); \
        } \
    } while (0)

#define SEN66_UNLOCK() \
    do { \
        if (s_mutex) { \
            xSemaphoreGive(s_mutex); \
        } \
    } while (0)

// GNU C statement expression: executes an operation under the bus mutex.
#define SEN66_GUARDED(expr) \
    ({ \
        SEN66_LOCK(); \
        esp_err_t _sen66_err = (expr); \
        SEN66_UNLOCK(); \
        _sen66_err; \
    })

// -----------------------------------------------------------------------------
// CRC-8
//
// Polynomial: 0x31
// Initial value: 0xFF
// No reflection (Sensirion).
// -----------------------------------------------------------------------------

static uint8_t crc8(const uint8_t *data, size_t len) {
    uint8_t crc = 0xFF;

    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];

        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80)
                      ? (uint8_t) ((crc << 1) ^ 0x31)
                      : (uint8_t) (crc << 1);
        }
    }

    return crc;
}

// -----------------------------------------------------------------------------
// I2C transport
// -----------------------------------------------------------------------------

// Writes a 16-bit command followed by optional 16-bit arguments.
// Each argument word is followed by its CRC byte.
//
// The sensor does not use clock stretching. It responds with NACK while
// executing a command, therefore an explicit delay is required.
static esp_err_t cmd_write(uint16_t cmd,
                           const uint16_t *args,
                           int nargs,
                           int delay_ms) {
    ESP_RETURN_ON_FALSE(
        s_dev != NULL,
        ESP_ERR_INVALID_STATE,
        TAG,
        "I2C device not initialized"
    );

    ESP_RETURN_ON_FALSE(
        nargs >= 0 &&
        nargs <= CMD_WRITE_MAX_WORDS &&
        (nargs == 0 || args != NULL),
        ESP_ERR_INVALID_ARG,
        TAG,
        "invalid command arguments"
    );

    ESP_RETURN_ON_FALSE(
        delay_ms >= 0,
        ESP_ERR_INVALID_ARG,
        TAG,
        "invalid command delay"
    );

    uint8_t buf[2 + CMD_WRITE_MAX_WORDS * 3];

    size_t len = 0;

    buf[len++] = (uint8_t) (cmd >> 8);
    buf[len++] = (uint8_t) (cmd & 0xFF);

    for (int i = 0; i < nargs; i++) {
        buf[len] = (uint8_t) (args[i] >> 8);
        buf[len + 1] = (uint8_t) (args[i] & 0xFF);
        buf[len + 2] = crc8(&buf[len], 2);

        len += 3;
    }

    esp_err_t err = i2c_master_transmit(s_dev, buf, len, 100);

    if (err != ESP_OK) {
        return err;
    }

    if (delay_ms > 0) {
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }

    return ESP_OK;
}

// Reads nwords 16-bit words.
// Each word is transferred as two data bytes followed by CRC.
static esp_err_t cmd_read(uint16_t *out, int nwords) {
    ESP_RETURN_ON_FALSE(
        s_dev != NULL,
        ESP_ERR_INVALID_STATE,
        TAG,
        "I2C device not initialized"
    );

    ESP_RETURN_ON_FALSE(
        nwords >= 0 &&
        nwords <= CMD_READ_MAX_WORDS &&
        (nwords == 0 || out != NULL),
        ESP_ERR_INVALID_ARG,
        TAG,
        "invalid read size"
    );

    if (nwords == 0) {
        return ESP_OK;
    }

    uint8_t buf[CMD_READ_MAX_WORDS * 3];

    const size_t len = (size_t) nwords * 3;

    ESP_RETURN_ON_ERROR(
        i2c_master_receive(s_dev, buf, len, 200),
        TAG,
        "I2C receive failed"
    );

    for (int i = 0; i < nwords; i++) {
        const uint8_t *word = &buf[i * 3];

        if (crc8(word, 2) != word[2]) {
            ESP_LOGW(TAG, "CRC mismatch in response word %d", i);
            return ESP_ERR_INVALID_CRC;
        }

        out[i] = (uint16_t) (
            ((uint16_t) word[0] << 8) |
            word[1]
        );
    }

    return ESP_OK;
}

// Executes a command, waits for completion and reads the response.
// Must be called while holding the SEN66 mutex.
static esp_err_t cmd_query(uint16_t cmd,
                           int delay_ms,
                           uint16_t *out,
                           int nwords) {
    ESP_RETURN_ON_ERROR(
        cmd_write(cmd, NULL, 0, delay_ms),
        TAG,
        "command 0x%04X failed",
        cmd
    );

    return cmd_read(out, nwords);
}

// Converts 16-bit words into a null-terminated ASCII string.
// The output is always null-terminated when len > 0.
static void words_to_ascii(const uint16_t *words,
                           int nwords,
                           char *buf,
                           size_t len) {
    if (buf == NULL || len == 0) {
        return;
    }

    buf[0] = '\0';

    if (words == NULL || nwords <= 0) {
        return;
    }

    size_t pos = 0;

    for (int i = 0; i < nwords; i++) {
        const uint8_t bytes[2] = {
            (uint8_t) (words[i] >> 8),
            (uint8_t) (words[i] & 0xFF)
        };

        for (size_t j = 0; j < sizeof(bytes); j++) {
            if (bytes[j] == '\0') {
                return;
            }

            if (pos >= len - 1) {
                return;
            }

            buf[pos++] = (char) bytes[j];
            buf[pos] = '\0';
        }
    }
}

// -----------------------------------------------------------------------------
// I2C bus recovery
// -----------------------------------------------------------------------------

// If the ESP32 resets in the middle of an I2C transaction, the sensor may
// keep SDA low while waiting for the remaining clock pulses.
//
// Recover the bus before installing the I2C driver:
// release SDA by generating up to nine clock pulses and then issuing STOP.
static void bus_recover(int sda, int scl) {
    if (sda < 0 || scl < 0 ||
        sda >= GPIO_NUM_MAX || scl >= GPIO_NUM_MAX ||
        sda == scl) {
        return;
    }

    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << sda) | (1ULL << scl),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };

    if (gpio_config(&io) != ESP_OK) {
        return;
    }

    // Release both open-drain lines.
    gpio_set_level(sda, 1);
    gpio_set_level(scl, 1);

    esp_rom_delay_us(10);

    int pulses = 0;

    while (gpio_get_level(sda) == 0 && pulses < 9) {
        gpio_set_level(scl, 0);
        esp_rom_delay_us(5);

        gpio_set_level(scl, 1);
        esp_rom_delay_us(5);

        pulses++;
    }

    // Generate STOP: SDA transitions low-to-high while SCL is high.
    gpio_set_level(sda, 0);
    esp_rom_delay_us(5);

    gpio_set_level(scl, 1);
    esp_rom_delay_us(5);

    gpio_set_level(sda, 1);
    esp_rom_delay_us(5);

    if (pulses > 0) {
        ESP_LOGW(
            TAG,
            "I2C bus recovered using %d clock pulses",
            pulses
        );
    }

    gpio_reset_pin(sda);
    gpio_reset_pin(scl);
}

// -----------------------------------------------------------------------------
// I2C bus management
// -----------------------------------------------------------------------------

static esp_err_t bus_open(int sda, int scl) {
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = BOARD_SEN66_I2C_PORT,
        .sda_io_num = sda,
        .scl_io_num = scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };

    i2c_master_bus_handle_t bus = NULL;

    ESP_RETURN_ON_ERROR(
        i2c_new_master_bus(&bus_cfg, &bus),
        TAG,
        "failed to create I2C bus on SDA=%d SCL=%d",
        sda,
        scl
    );

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SEN66_ADDR,
        .scl_speed_hz = 100000,
    };

    i2c_master_dev_handle_t dev = NULL;

    esp_err_t err = i2c_master_bus_add_device(bus, &dev_cfg, &dev);

    if (err != ESP_OK) {
        i2c_del_master_bus(bus);
        return err;
    }

    s_bus = bus;
    s_dev = dev;

    return ESP_OK;
}

static void bus_close(void) {
    if (s_dev != NULL) {
        esp_err_t err = i2c_master_bus_rm_device(s_dev);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "failed to remove I2C device: %s",
                     esp_err_to_name(err));
        }

        s_dev = NULL;
    }

    if (s_bus != NULL) {
        esp_err_t err = i2c_del_master_bus(s_bus);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "failed to delete I2C bus: %s",
                     esp_err_to_name(err));
        }

        s_bus = NULL;
    }
}

// -----------------------------------------------------------------------------
// Device detection
// -----------------------------------------------------------------------------

static esp_err_t sen66_product_name_unlocked(char *buf, size_t len);

// Verify that the device at 0x6B is specifically an SEN66.
static bool looks_like_sen66(void) {
    char name[32] = {0};

    if (sen66_product_name_unlocked(name, sizeof(name)) != ESP_OK) {
        return false;
    }

    ESP_LOGI(TAG, "detected product: '%s'", name);

    return strcmp(name, "SEN66") == 0;
}

// -----------------------------------------------------------------------------
// Initialization
// -----------------------------------------------------------------------------

// Must be called under the SEN66 mutex.
static esp_err_t sen66_init_unlocked(bool autodetect) {
    s_present = false;
    s_sda = -1;
    s_scl = -1;

    // Close any previously opened bus before starting a new detection attempt.
    bus_close();

    static const int candidates[][2] = BOARD_SEN66_CANDIDATES;

    const size_t candidate_count =
            sizeof(candidates) / sizeof(candidates[0]);

    const size_t attempts = autodetect ? candidate_count : 1;

    for (size_t i = 0; i < attempts; i++) {
        const int sda = (i == 0)
                            ? BOARD_SEN66_PIN_SDA
                            : candidates[i][0];

        const int scl = (i == 0)
                            ? BOARD_SEN66_PIN_SCL
                            : candidates[i][1];

        // Skip the default pair if it is also present in the candidate list.
        if (i > 0 &&
            sda == BOARD_SEN66_PIN_SDA &&
            scl == BOARD_SEN66_PIN_SCL) {
            continue;
        }

        if (sda < 0 || scl < 0 ||
            sda >= GPIO_NUM_MAX || scl >= GPIO_NUM_MAX ||
            sda == scl) {
            ESP_LOGW(TAG, "skipping invalid GPIO pair SDA=%d SCL=%d",
                     sda, scl);
            continue;
        }

        bus_recover(sda, scl);

        esp_err_t err = bus_open(sda, scl);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "failed to open I2C bus on SDA=%d SCL=%d: %s",
                     sda, scl, esp_err_to_name(err));
            continue;
        }

        // After a reset, the sensor may need some time before responding.
        bool found = false;

        for (int attempt = 0; attempt < 3 && !found; attempt++) {
            if (attempt > 0) {
                vTaskDelay(pdMS_TO_TICKS(60));
            }

            found =
                    (i2c_master_probe(s_bus, SEN66_ADDR, 100) == ESP_OK) &&
                    looks_like_sen66();
        }

        if (found) {
            s_sda = sda;
            s_scl = scl;
            s_present = true;

            if (i > 0) {
                ESP_LOGW(
                    TAG,
                    "SEN66 detected on SDA=%d SCL=%d instead of board.h pins; "
                    "update BOARD_SEN66_PIN_*",
                    sda,
                    scl
                );
            } else {
                ESP_LOGI(TAG, "SEN66 initialized on SDA=%d SCL=%d",
                         sda, scl);
            }

            return ESP_OK;
        }

        bus_close();

        if (i == 0 && autodetect) {
            ESP_LOGW(
                TAG,
                "SEN66 not responding on SDA=%d SCL=%d; scanning header",
                sda,
                scl
            );
        }
    }

    ESP_LOGE(
        TAG,
        "SEN66 not found; check I2C wiring, 3.3V and GND"
    );

    return ESP_ERR_NOT_FOUND;
}

// Initialize the driver before starting tasks that use the SEN66 API.
// The first initialization creates the mutex.
esp_err_t sen66_init(bool autodetect) {
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();

        if (s_mutex == NULL) {
            ESP_LOGE(TAG, "failed to create driver mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    return SEN66_GUARDED(sen66_init_unlocked(autodetect));
}

void sen66_deinit(void) {
    SEN66_LOCK();

    bus_close();

    s_present = false;
    s_sda = -1;
    s_scl = -1;

    SEN66_UNLOCK();
}

void sen66_pins(int *sda, int *scl) {
    SEN66_LOCK();

    if (sda != NULL) {
        *sda = s_sda;
    }

    if (scl != NULL) {
        *scl = s_scl;
    }

    SEN66_UNLOCK();
}

bool sen66_present(void) {
    SEN66_LOCK();

    const bool present = s_present;

    SEN66_UNLOCK();

    return present;
}

// -----------------------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------------------

esp_err_t sen66_set_temp_offset(float celsius) {
    if (!isfinite(celsius)) {
        return ESP_ERR_INVALID_ARG;
    }

    // Temperature offset is represented in units of 1/200 degree Celsius.
    const float scaled = celsius * 200.0f;

    if (scaled < INT16_MIN || scaled > INT16_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    const long raw = lrintf(scaled);

    if (raw < INT16_MIN || raw > INT16_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    // Parameters:
    //   Offset             : 1/200 °C
    //   Offset slope       : 1/10000
    //   Time constant      : seconds
    //   Slot               : 0..4
    //
    // Only the fixed offset in slot 0 is modified.
    const uint16_t args[4] = {
        (uint16_t) (int16_t) raw,
        0,
        0,
        0,
    };

    return SEN66_GUARDED(
        cmd_write(CMD_TEMP_OFFSET, args, 4, 20)
    );
}

esp_err_t sen66_set_altitude(uint16_t meters) {
    return SEN66_GUARDED(
        cmd_write(CMD_SENSOR_ALTITUDE, &meters, 1, 20)
    );
}

esp_err_t sen66_set_co2_asc(bool enabled) {
    const uint16_t value = enabled ? 1 : 0;

    return SEN66_GUARDED(
        cmd_write(CMD_CO2_ASC, &value, 1, 20)
    );
}

// -----------------------------------------------------------------------------
// VOC algorithm state
// -----------------------------------------------------------------------------

static esp_err_t sen66_get_voc_state_unlocked(
    uint8_t state[SEN66_VOC_STATE_LEN]) {
    uint16_t words[SEN66_VOC_STATE_LEN / 2];

    ESP_RETURN_ON_ERROR(
        cmd_query(
            CMD_VOC_ALGO_STATE,
            20,
            words,
            SEN66_VOC_STATE_LEN / 2
        ),
        TAG,
        "failed to read VOC algorithm state"
    );

    for (int i = 0; i < SEN66_VOC_STATE_LEN / 2; i++) {
        state[i * 2] = (uint8_t) (words[i] >> 8);
        state[i * 2 + 1] = (uint8_t) (words[i] & 0xFF);
    }

    return ESP_OK;
}

esp_err_t sen66_get_voc_state(uint8_t state[SEN66_VOC_STATE_LEN]) {
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return SEN66_GUARDED(
        sen66_get_voc_state_unlocked(state)
    );
}

esp_err_t sen66_set_voc_state(
    const uint8_t state[SEN66_VOC_STATE_LEN]) {
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint16_t words[SEN66_VOC_STATE_LEN / 2];

    for (int i = 0; i < SEN66_VOC_STATE_LEN / 2; i++) {
        words[i] = (uint16_t) (
            ((uint16_t) state[i * 2] << 8) |
            state[i * 2 + 1]
        );
    }

    // The state can only be written while measurement is stopped.
    // The restored state takes effect when measurement starts again.
    return SEN66_GUARDED(
        cmd_write(
            CMD_VOC_ALGO_STATE,
            words,
            SEN66_VOC_STATE_LEN / 2,
            20
        )
    );
}

// -----------------------------------------------------------------------------
// Measurement
// -----------------------------------------------------------------------------

esp_err_t sen66_start(void) {
    return SEN66_GUARDED(
        cmd_write(CMD_START_MEASUREMENT, NULL, 0, 50)
    );
}

esp_err_t sen66_stop(void) {
    return SEN66_GUARDED(
        cmd_write(CMD_STOP_MEASUREMENT, NULL, 0, 1400)
    );
}

static float scaled_u16(uint16_t raw, float divisor) {
    return (raw == UNKNOWN_U16)
               ? NAN
               : (float) raw / divisor;
}

static float scaled_i16(uint16_t raw, float divisor) {
    const int16_t value = (int16_t) raw;

    return (value == UNKNOWN_I16)
               ? NAN
               : (float) value / divisor;
}

// Reads the latest measurement.
// Must be called while holding the SEN66 mutex.
static esp_err_t sen66_read_unlocked(air_sample_t *out) {
    ESP_RETURN_ON_FALSE(
        out != NULL,
        ESP_ERR_INVALID_ARG,
        TAG,
        "output sample is NULL"
    );

    uint16_t ready[1];

    ESP_RETURN_ON_ERROR(
        cmd_query(CMD_GET_DATA_READY, 20, ready, 1),
        TAG,
        "failed to query data ready"
    );

    // Bit 0 indicates whether new measurement data is available.
    if ((ready[0] & 0x0001u) == 0) {
        return ESP_ERR_NOT_FINISHED;
    }

    uint16_t words[9];

    ESP_RETURN_ON_ERROR(
        cmd_query(CMD_READ_VALUES, 20, words, 9),
        TAG,
        "failed to read measurement values"
    );

    out->v[AIR_PM1] = scaled_u16(words[0], 10.0f);
    out->v[AIR_PM25] = scaled_u16(words[1], 10.0f);
    out->v[AIR_PM4] = scaled_u16(words[2], 10.0f);
    out->v[AIR_PM10] = scaled_u16(words[3], 10.0f);

    out->v[AIR_HUM] = scaled_i16(words[4], 100.0f);
    out->v[AIR_TEMP] = scaled_i16(words[5], 200.0f);
    out->v[AIR_VOC] = scaled_i16(words[6], 10.0f);
    out->v[AIR_NOX] = scaled_i16(words[7], 10.0f);

    out->v[AIR_CO2] = (words[8] == UNKNOWN_U16)
                          ? NAN
                          : (float) words[8];

    out->valid = true;
    out->age_s = 0;

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Device information
// -----------------------------------------------------------------------------

static esp_err_t sen66_serial_unlocked(char *buf, size_t len) {
    ESP_RETURN_ON_FALSE(
        buf != NULL && len > 0,
        ESP_ERR_INVALID_ARG,
        TAG,
        "invalid serial number buffer"
    );

    buf[0] = '\0';

    uint16_t words[16];

    ESP_RETURN_ON_ERROR(
        cmd_query(CMD_SERIAL_NUMBER, 20, words, 16),
        TAG,
        "failed to read serial number"
    );

    words_to_ascii(words, 16, buf, len);

    return ESP_OK;
}

static esp_err_t sen66_product_name_unlocked(char *buf, size_t len) {
    ESP_RETURN_ON_FALSE(
        buf != NULL && len > 0,
        ESP_ERR_INVALID_ARG,
        TAG,
        "invalid product name buffer"
    );

    buf[0] = '\0';

    uint16_t words[16];

    ESP_RETURN_ON_ERROR(
        cmd_query(CMD_PRODUCT_NAME, 20, words, 16),
        TAG,
        "failed to read product name"
    );

    words_to_ascii(words, 16, buf, len);

    return ESP_OK;
}

static esp_err_t sen66_version_unlocked(uint8_t *major, uint8_t *minor) {
    ESP_RETURN_ON_FALSE(
        major != NULL && minor != NULL,
        ESP_ERR_INVALID_ARG,
        TAG,
        "invalid version output pointers"
    );

    uint16_t words[1];

    ESP_RETURN_ON_ERROR(
        cmd_query(CMD_GET_VERSION, 20, words, 1),
        TAG,
        "failed to read firmware version"
    );

    *major = (uint8_t) (words[0] >> 8);
    *minor = (uint8_t) (words[0] & 0xFF);

    return ESP_OK;
}

static esp_err_t sen66_read_status_unlocked(uint32_t *status) {
    ESP_RETURN_ON_FALSE(
        status != NULL,
        ESP_ERR_INVALID_ARG,
        TAG,
        "status output pointer is NULL"
    );

    uint16_t words[2];

    ESP_RETURN_ON_ERROR(
        cmd_query(CMD_READ_STATUS, 20, words, 2),
        TAG,
        "failed to read device status"
    );

    *status = ((uint32_t) words[0] << 16) | words[1];

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Maintenance
// -----------------------------------------------------------------------------

esp_err_t sen66_reset(void) {
    return SEN66_GUARDED(
        cmd_write(CMD_DEVICE_RESET, NULL, 0, 1200)
    );
}

esp_err_t sen66_fan_clean(void) {
    // The sensor must be in Idle mode.
    // The fan cleaning operation itself takes approximately 10 seconds.
    return SEN66_GUARDED(
        cmd_write(CMD_FAN_CLEAN, NULL, 0, 20)
    );
}

// Forced CO2 recalibration uses a combined write/read sequence.
// The correction value is 0xFFFF if the calibration failed.
static esp_err_t sen66_forced_co2_recal_unlocked(
    uint16_t target_ppm,
    uint16_t *correction) {
    if (correction != NULL) {
        *correction = UNKNOWN_U16;
    }

    ESP_RETURN_ON_ERROR(
        cmd_write(CMD_FORCED_CO2_RECAL, &target_ppm, 1, 500),
        TAG,
        "failed to execute forced CO2 recalibration"
    );

    uint16_t words[1];

    ESP_RETURN_ON_ERROR(
        cmd_read(words, 1),
        TAG,
        "failed to read CO2 recalibration result"
    );

    if (correction != NULL) {
        *correction = words[0];
    }

    return (words[0] == UNKNOWN_U16)
               ? ESP_FAIL
               : ESP_OK;
}

// -----------------------------------------------------------------------------
// Status text
// -----------------------------------------------------------------------------

void sen66_status_text(uint32_t status, char *buf, size_t len) {
    if (buf == NULL || len == 0) {
        return;
    }

    static const struct {
        uint32_t bit;
        const char *text;
    } messages[] = {
        {SEN66_ST_FAN_ERROR, "Fan error"},
        {SEN66_ST_RHT_ERROR, "Temperature/humidity error"},
        {SEN66_ST_GAS_ERROR, "VOC/NOx sensor error"},
        {SEN66_ST_CO2_1_ERROR, "CO2 sensor error"},
        {SEN66_ST_CO2_2_ERROR, "CO2 sensor 2 error"},
        {SEN66_ST_HCHO_ERROR, "Formaldehyde sensor error"},
        {SEN66_ST_PM_ERROR, "Particulate matter sensor error"},
        {SEN66_ST_FAN_WARNING, "Fan warning"},
    };

    buf[0] = '\0';

    size_t used = 0;
    uint32_t known_mask = 0;

    for (size_t i = 0; i < sizeof(messages) / sizeof(messages[0]); i++) {
        known_mask |= messages[i].bit;

        if ((status & messages[i].bit) == 0) {
            continue;
        }

        const size_t available = len - used;

        int written = snprintf(
            buf + used,
            available,
            "%s%s",
            used > 0 ? ", " : "",
            messages[i].text
        );

        if (written < 0) {
            return;
        }

        if ((size_t) written >= available) {
            buf[len - 1] = '\0';
            return;
        }

        used += (size_t) written;
    }

    // Do not silently report OK when unknown status bits are set.
    const uint32_t unknown_bits = status & ~known_mask;

    if (unknown_bits != 0) {
        const size_t available = len - used;

        int written = snprintf(
            buf + used,
            available,
            "%sUnknown status bits: 0x%08" PRIX32,
            used > 0 ? ", " : "",
            unknown_bits
        );

        if (written < 0) {
            return;
        }

        if ((size_t) written >= available) {
            buf[len - 1] = '\0';
            return;
        }

        used += (size_t) written;
    }

    if (used == 0) {
        snprintf(buf, len, "OK");
    }
}

// -----------------------------------------------------------------------------
// Public API wrappers
//
// Each complete I2C transaction is protected by the SEN66 mutex.
// -----------------------------------------------------------------------------

esp_err_t sen66_read(air_sample_t *out) {
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return SEN66_GUARDED(
        sen66_read_unlocked(out)
    );
}

esp_err_t sen66_serial(char *buf, size_t len) {
    if (buf == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    buf[0] = '\0';

    return SEN66_GUARDED(
        sen66_serial_unlocked(buf, len)
    );
}

esp_err_t sen66_product_name(char *buf, size_t len) {
    if (buf == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    buf[0] = '\0';

    return SEN66_GUARDED(
        sen66_product_name_unlocked(buf, len)
    );
}

esp_err_t sen66_version(uint8_t *major, uint8_t *minor) {
    if (major == NULL || minor == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return SEN66_GUARDED(
        sen66_version_unlocked(major, minor)
    );
}

esp_err_t sen66_read_status(uint32_t *status) {
    if (status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return SEN66_GUARDED(
        sen66_read_status_unlocked(status)
    );
}

esp_err_t sen66_forced_co2_recal(
    uint16_t target_ppm,
    uint16_t *correction) {
    return SEN66_GUARDED(
        sen66_forced_co2_recal_unlocked(target_ppm, correction)
    );
}
