#include "display.h"
#include "board.h"
#include "ui.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_co5300.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_cst9217.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "display";

#define LCD_CMD_SLEEP_IN         0x10
#define LCD_CMD_SLEEP_OUT        0x11
#define LCD_CMD_BRIGHTNESS       0x51

// Opcode of the QSPI command phase. Taken from esp_lcd_co5300_spi.c, which is
// the only place in the whole stack that actually talks to the panel.
#define LCD_OPCODE_WRITE_CMD     0x02

// MIPI DCS settle time after entering or leaving sleep mode. The controller
// ignores anything sent before it has elapsed, which leaves the panel dark.
#define LCD_SLEEP_SETTLE_MS      120

#define LCD_GRAM_SIZE            480
#define LCD_CLEAR_STRIPE_HEIGHT  24

#define LVGL_BUFFER_MIN_ROWS     40
#define LVGL_BUFFER_MAX_ROWS     185
#define LVGL_BUFFER_RESERVE      (56U * 1024U)
#define LVGL_BUFFER_MIN_RESERVE  (4U * 1024U)

#define PANEL_DMA_TIMEOUT_MS     2000

static lv_display_t *s_disp;
static lv_indev_t *s_touch_indev;

static i2c_master_bus_handle_t s_i2c_bus;
static esp_lcd_panel_io_handle_t s_touch_io;
static esp_lcd_touch_handle_t s_touch;

static esp_lcd_panel_io_handle_t s_panel_io;
static esp_lcd_panel_handle_t s_panel;

/*
 * GRAM clear buffer.
 *
 * Normally freed right after the DMA synchronization.
 * If the synchronization fails, the pointer is kept until the panel IO is
 * deleted, so memory that may still be in use by DMA is not freed.
 */
static void *s_pending_dma_buffer;

static bool s_spi_bus_initialized;
static bool s_lvgl_initialized;
static bool s_display_ready;
static bool s_display_on;
static bool s_asleep;

// -----------------------------------------------------------------------------
// LVGL touch input
// -----------------------------------------------------------------------------

static void IRAM_ATTR touch_isr_cb(esp_lcd_touch_handle_t tp) {
    (void) tp;

    lv_indev_t *indev = s_touch_indev;
    if (indev != NULL) {
        lvgl_port_task_wake(LVGL_PORT_EVENT_TOUCH, indev);
    }
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    if (indev == NULL || data == NULL) {
        return;
    }

    esp_lcd_touch_handle_t touch = lv_indev_get_driver_data(indev);

    if (touch == NULL) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    esp_lcd_touch_point_data_t points[CONFIG_ESP_LCD_TOUCH_MAX_POINTS] = {0};
    uint8_t count = 0;

    esp_err_t err = esp_lcd_touch_read_data(touch);

    if (err == ESP_OK) {
        err = esp_lcd_touch_get_data(
            touch,
            points,
            &count,
            CONFIG_ESP_LCD_TOUCH_MAX_POINTS
        );
    }

    if (err != ESP_OK) {
        /*
         * A single failed CST9217 read must not reset the device.
         * When it happens, treat it as no touch.
         */
        static unsigned int failures;

        failures++;

        if ((failures & 0x3FU) == 1U) {
            ESP_LOGW(TAG, "Touch read failed (count=%u): %s",
                     failures, esp_err_to_name(err));
        }

        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    if (count > CONFIG_ESP_LCD_TOUCH_MAX_POINTS) {
        count = CONFIG_ESP_LCD_TOUCH_MAX_POINTS;
    }

    if (count > 0) {
        data->point.x = points[0].x;
        data->point.y = points[0].y;
        data->state = LV_INDEV_STATE_PRESSED;

        /*
         * A pressed sample is user activity, whatever it is over: the idle
         * timeouts must not depend on the press landing on a clickable object
         * that bubbles LV_EVENT_PRESSED. Cheap and safe to call from here: it
         * only records a timestamp.
         */
        ui_note_user_activity();
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static esp_err_t touch_attach(lv_display_t *display,
                              esp_lcd_touch_handle_t touch) {
    if (display == NULL || touch == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const bool has_interrupt = (BOARD_TOUCH_PIN_INT != GPIO_NUM_NC);

    if (!lvgl_port_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }

    s_touch_indev = lv_indev_create();

    if (s_touch_indev != NULL) {
        lv_indev_set_type(s_touch_indev, LV_INDEV_TYPE_POINTER);

        /*
         * With an INT pin available, use event mode:
         * LVGL polls the touch panel after being woken from the ISR.
         *
         * Without INT, keep the standard polling.
         */
        if (has_interrupt) {
            lv_indev_set_mode(s_touch_indev, LV_INDEV_MODE_EVENT);
        }

        lv_indev_set_read_cb(s_touch_indev, touch_read_cb);
        lv_indev_set_disp(s_touch_indev, display);
        lv_indev_set_driver_data(s_touch_indev, touch);
    }

    lvgl_port_unlock();

    if (s_touch_indev == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /*
     * The interrupt handler is registered only after the indev has been
     * created. That way the ISR cannot hand LVGL a NULL or not-yet-created
     * handle.
     */
    if (has_interrupt) {
        esp_err_t err = esp_lcd_touch_register_interrupt_callback(
            touch,
            touch_isr_cb
        );

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register touch interrupt: %s",
                     esp_err_to_name(err));
            return err;
        }
    }

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Display area alignment
// -----------------------------------------------------------------------------

static void round_area_cb(lv_event_t *event) {
    if (event == NULL) {
        return;
    }

    lv_area_t *area = lv_event_get_param(event);

    if (area == NULL) {
        return;
    }

    /*
     * CO5300 QSPI requires the window edges to be aligned to 2 pixels.
     *
     * The start is rounded down to an even coordinate,
     * the end up to an odd one.
     *
     * After rounding, the area must be clamped to the display's real
     * resolution of 466x466.
     */

    if (area->x1 < 0) {
        area->x1 = 0;
    }

    if (area->y1 < 0) {
        area->y1 = 0;
    }

    if (area->x2 >= BOARD_LCD_H_RES) {
        area->x2 = BOARD_LCD_H_RES - 1;
    }

    if (area->y2 >= BOARD_LCD_V_RES) {
        area->y2 = BOARD_LCD_V_RES - 1;
    }

    area->x1 &= ~1;
    area->y1 &= ~1;

    area->x2 |= 1;
    area->y2 |= 1;

    if (area->x2 >= BOARD_LCD_H_RES) {
        area->x2 = BOARD_LCD_H_RES - 1;
    }

    if (area->y2 >= BOARD_LCD_V_RES) {
        area->y2 = BOARD_LCD_V_RES - 1;
    }
}

// -----------------------------------------------------------------------------
// Panel GRAM initialization
// -----------------------------------------------------------------------------

static esp_err_t panel_clear_gram(void) {
    if (s_panel == NULL || s_panel_io == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const size_t stripe_bytes =
            LCD_GRAM_SIZE *
            LCD_CLEAR_STRIPE_HEIGHT *
            sizeof(uint16_t);

    uint16_t *black = heap_caps_calloc(
        1,
        stripe_bytes,
        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
    );

    if (black == NULL) {
        ESP_LOGE(TAG, "Cannot allocate DMA buffer for panel initialization");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t draw_err = ESP_OK;

    /*
     * The CO5300's internal GRAM is 480x480.
     * The visible screen area is 466x466.
     *
     * The whole GRAM is cleared so that no random data is left outside the
     * visible area.
     *
     * draw_bitmap() queues the colour transactions and returns before the DMA
     * has finished.
     */
    for (int y = 0; y < LCD_GRAM_SIZE; y += LCD_CLEAR_STRIPE_HEIGHT) {
        draw_err = esp_lcd_panel_draw_bitmap(
            s_panel,
            0,
            y,
            LCD_GRAM_SIZE,
            y + LCD_CLEAR_STRIPE_HEIGHT,
            black
        );

        if (draw_err != ESP_OK) {
            ESP_LOGE(TAG, "GRAM clear failed at row %d: %s",
                     y, esp_err_to_name(draw_err));
            break;
        }
    }

    /*
     * Synchronization barrier.
     *
     * ESP-IDF guarantees that tx_param() waits for the colour transactions
     * queued earlier to finish.
     *
     * lcd_cmd == -1 means there is no extra command. That allows waiting for
     * the DMA without sending a stray command to the display controller.
     */
    esp_err_t sync_err = esp_lcd_panel_io_tx_param(
        s_panel_io,
        -1,
        NULL,
        0
    );

    if (sync_err != ESP_OK) {
        ESP_LOGE(TAG, "GRAM DMA synchronization failed: %s",
                 esp_err_to_name(sync_err));

        /*
         * Do not free the buffer: if the synchronization failed, there is no
         * guarantee that the DMA is no longer using that memory.
         *
         * It is freed after the panel IO is deleted, during rollback.
         */
        s_pending_dma_buffer = black;

        return sync_err;
    }

    free(black);

    return draw_err;
}

// -----------------------------------------------------------------------------
// Panel initialization
// -----------------------------------------------------------------------------

static esp_err_t panel_init(void) {
    const spi_bus_config_t bus_cfg = CO5300_PANEL_BUS_QSPI_CONFIG(
        BOARD_LCD_PIN_PCLK,
        BOARD_LCD_PIN_DATA0,
        BOARD_LCD_PIN_DATA1,
        BOARD_LCD_PIN_DATA2,
        BOARD_LCD_PIN_DATA3,
        BOARD_LCD_H_RES * BOARD_LCD_V_RES * 2
    );

    esp_err_t err = spi_bus_initialize(
        BOARD_LCD_QSPI_HOST,
        &bus_cfg,
        SPI_DMA_CH_AUTO
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus initialization failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    s_spi_bus_initialized = true;

    esp_lcd_panel_io_spi_config_t io_cfg =
            CO5300_PANEL_IO_QSPI_CONFIG(
                BOARD_LCD_PIN_CS,
                NULL,
                NULL
            );

    /*
     * The driver macro sets 40 MHz.
     * For the CO5300 used here, 80 MHz is set.
     */
    io_cfg.pclk_hz = 80 * 1000 * 1000;

    err = esp_lcd_new_panel_io_spi(
        (esp_lcd_spi_bus_handle_t) BOARD_LCD_QSPI_HOST,
        &io_cfg,
        &s_panel_io
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Panel IO initialization failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    co5300_vendor_config_t vendor_cfg = {
        .flags = {
            .use_qspi_interface = 1,
        },
    };

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = BOARD_LCD_PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor_cfg,
    };

    err = esp_lcd_new_panel_co5300(
        s_panel_io,
        &panel_cfg,
        &s_panel
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "CO5300 panel creation failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    err = esp_lcd_panel_reset(s_panel);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Panel reset failed: %s", esp_err_to_name(err));
        return err;
    }

    err = esp_lcd_panel_init(s_panel);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Panel initialization failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    err = panel_clear_gram();

    if (err != ESP_OK) {
        return err;
    }

    err = esp_lcd_panel_set_gap(s_panel, 0, 0);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Panel gap configuration failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    /*
     * The display rotation is set through lvgl_port_display_cfg_t.
     * There is no need to call swap_xy/mirror here: the LVGL port applies the
     * configuration when the display is added.
     */
    err = esp_lcd_panel_disp_on_off(s_panel, true);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Panel display-on failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    s_display_on = true;
    s_asleep = false;

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Touch initialization
// -----------------------------------------------------------------------------

static esp_err_t touch_init(void) {
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = BOARD_I2C_PORT,
        .sda_io_num = BOARD_I2C_PIN_SDA,
        .scl_io_num = BOARD_I2C_PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };

    esp_err_t err = i2c_new_master_bus(
        &i2c_cfg,
        &s_i2c_bus
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Board I2C bus initialization failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    esp_lcd_panel_io_i2c_config_t touch_io_cfg =
            ESP_LCD_TOUCH_IO_I2C_CST9217_CONFIG();

    /*
     * For the new I2C master driver the speed has to be set explicitly.
     */
    touch_io_cfg.scl_speed_hz = 400000;

    err = esp_lcd_new_panel_io_i2c(
        s_i2c_bus,
        &touch_io_cfg,
        &s_touch_io
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Touch I2C IO initialization failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    const esp_lcd_touch_config_t touch_cfg = {
        .x_max = BOARD_LCD_H_RES,
        .y_max = BOARD_LCD_V_RES,
        .rst_gpio_num = BOARD_TOUCH_PIN_RST,
        .int_gpio_num = BOARD_TOUCH_PIN_INT,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
#if BOARD_TOUCH_ROTATION == 90
            .swap_xy = 1,
            .mirror_y = 1,
#elif BOARD_TOUCH_ROTATION == 180
            .mirror_x = 1,
            .mirror_y = 1,
#elif BOARD_TOUCH_ROTATION == 270
            .swap_xy = 1,
            .mirror_x = 1,
#endif
        },
    };

    err = esp_lcd_touch_new_i2c_cst9217(
        s_touch_io,
        &touch_cfg,
        &s_touch
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "CST9217 initialization failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// LVGL display buffer sizing
// -----------------------------------------------------------------------------

static esp_err_t calculate_lvgl_buffer_rows(int *out_rows) {
    if (out_rows == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t row_bytes =
            BOARD_LCD_H_RES * sizeof(uint16_t);

    const size_t min_buffer_bytes =
            row_bytes * LVGL_BUFFER_MIN_ROWS;

    const size_t largest =
            heap_caps_get_largest_free_block(
                MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA
            );

    /*
     * Normally 56 KB of internal DMA memory are left free for WiFi, MQTT, OTA
     * and the remaining components.
     *
     * If the available block is smaller than the minimum buffer plus that
     * reserve, a smaller reserve is kept and the available memory is used.
     *
     * Insufficient memory is not papered over with a forced minimum number of
     * rows: that led to trying to allocate more memory than is really
     * available.
     */
    size_t reserve = LVGL_BUFFER_RESERVE;

    if (largest < min_buffer_bytes + reserve) {
        reserve = LVGL_BUFFER_MIN_RESERVE;
    }

    if (largest <= reserve) {
        ESP_LOGE(TAG, "Insufficient internal DMA memory: %u bytes",
                 (unsigned)largest);
        return ESP_ERR_NO_MEM;
    }

    const size_t usable = largest - reserve;
    size_t rows = usable / row_bytes;

    if (rows < LVGL_BUFFER_MIN_ROWS) {
        ESP_LOGE(TAG,
                 "Insufficient DMA memory for LVGL buffer: "
                 "largest=%u bytes, required=%u bytes",
                 (unsigned)largest,
                 (unsigned)(min_buffer_bytes + reserve));

        return ESP_ERR_NO_MEM;
    }

    if (rows > LVGL_BUFFER_MAX_ROWS) {
        rows = LVGL_BUFFER_MAX_ROWS;
    }

    *out_rows = (int) rows;

    ESP_LOGI(
        TAG,
        "DMA heap: largest=%u KB, LVGL buffer=%d rows (%u KB)",
        (unsigned)(largest / 1024),
        *out_rows,
        (unsigned)(*out_rows * row_bytes / 1024)
    );

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Partial initialization rollback
// -----------------------------------------------------------------------------

static void cleanup_partial(void) {
    /*
     * Delete the LVGL indev created by hand.
     * It was not added through lvgl_port_add_touch(), so
     * lvgl_port_remove_touch() does not apply here.
     */
    if (s_touch_indev != NULL && s_lvgl_initialized) {
        if (lvgl_port_lock(1000)) {
            lv_indev_delete(s_touch_indev);
            s_touch_indev = NULL;
            lvgl_port_unlock();
        }
    }

    if (s_disp != NULL) {
        esp_err_t err = lvgl_port_remove_disp(s_disp);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Cannot remove LVGL display: %s",
                     esp_err_to_name(err));
        }

        s_disp = NULL;
    }

    if (s_lvgl_initialized) {
        esp_err_t err = lvgl_port_stop();

        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Cannot stop LVGL port: %s",
                     esp_err_to_name(err));
        }

        err = lvgl_port_deinit();

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Cannot deinitialize LVGL port: %s",
                     esp_err_to_name(err));
        }

        s_lvgl_initialized = false;
        s_touch_indev = NULL;
    }

    /*
     * The touch driver must be deleted before its I2C panel IO, and the panel
     * IO before the shared I2C bus is deleted.
     */
    if (s_touch != NULL) {
        esp_err_t err = esp_lcd_touch_del(s_touch);

        if (err == ESP_OK) {
            s_touch = NULL;
        } else {
            ESP_LOGW(TAG, "Cannot delete touch driver: %s",
                     esp_err_to_name(err));
        }
    }

    if (s_touch == NULL && s_touch_io != NULL) {
        esp_err_t err = esp_lcd_panel_io_del(s_touch_io);

        if (err == ESP_OK) {
            s_touch_io = NULL;
        } else {
            ESP_LOGW(TAG, "Cannot delete touch IO: %s",
                     esp_err_to_name(err));
        }
    }

    if (s_touch == NULL && s_touch_io == NULL && s_i2c_bus != NULL) {
        esp_err_t err = i2c_del_master_bus(s_i2c_bus);

        if (err == ESP_OK) {
            s_i2c_bus = NULL;
        } else {
            ESP_LOGW(TAG, "Cannot delete board I2C bus: %s",
                     esp_err_to_name(err));
        }
    }

    /*
     * Delete the panel before the panel IO.
     */
    if (s_panel != NULL) {
        esp_err_t err = esp_lcd_panel_del(s_panel);

        if (err == ESP_OK) {
            s_panel = NULL;
            s_display_on = false;
            s_asleep = false;
        } else {
            ESP_LOGW(TAG, "Cannot delete LCD panel: %s",
                     esp_err_to_name(err));
        }
    }

    if (s_panel == NULL && s_panel_io != NULL) {
        esp_err_t err = esp_lcd_panel_io_del(s_panel_io);

        if (err == ESP_OK) {
            s_panel_io = NULL;
        } else {
            ESP_LOGW(TAG, "Cannot delete panel IO: %s",
                     esp_err_to_name(err));
        }
    }

    /*
     * The deferred DMA buffer is freed only after the panel IO has been
     * deleted: until then there is no guarantee that the controller is no
     * longer accessing that memory.
     */
    if (s_panel_io == NULL && s_pending_dma_buffer != NULL) {
        free(s_pending_dma_buffer);
        s_pending_dma_buffer = NULL;
    }

    if (s_panel == NULL &&
        s_panel_io == NULL &&
        s_spi_bus_initialized) {
        esp_err_t err = spi_bus_free(BOARD_LCD_QSPI_HOST);

        if (err == ESP_OK) {
            s_spi_bus_initialized = false;
        } else {
            ESP_LOGW(TAG, "Cannot free LCD SPI bus: %s",
                     esp_err_to_name(err));
        }
    }

    s_display_ready = false;
}

// -----------------------------------------------------------------------------
// Public API
// -----------------------------------------------------------------------------

esp_err_t display_init(void) {
    if (s_display_ready) {
        return ESP_OK;
    }

    /*
     * If the previous initialization attempt could not fully release its
     * resources, do not try to create the same devices again on top of them.
     */
    if (s_panel != NULL ||
        s_panel_io != NULL ||
        s_touch != NULL ||
        s_touch_io != NULL ||
        s_i2c_bus != NULL ||
        s_spi_bus_initialized ||
        s_lvgl_initialized) {
        ESP_LOGE(TAG, "Display module contains resources from failed init");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err;

    err = panel_init();

    if (err != ESP_OK) {
        goto fail;
    }

    err = touch_init();

    if (err != ESP_OK) {
        goto fail;
    }

    const lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();

    err = lvgl_port_init(&port_cfg);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LVGL port initialization failed: %s",
                 esp_err_to_name(err));
        goto fail;
    }

    s_lvgl_initialized = true;

    int rows = 0;

    err = calculate_lvgl_buffer_rows(&rows);

    if (err != ESP_OK) {
        goto fail;
    }

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = s_panel_io,
        .panel_handle = s_panel,
        .buffer_size = BOARD_LCD_H_RES * rows,
        .double_buffer = false,
        .hres = BOARD_LCD_H_RES,
        .vres = BOARD_LCD_V_RES,
        .color_format = LV_COLOR_FORMAT_RGB565,

        .rotation = {
#if BOARD_LCD_ROTATION == 90
            .swap_xy = true,
            .mirror_y = true,
#elif BOARD_LCD_ROTATION == 180
            .mirror_x = true,
            .mirror_y = true,
#elif BOARD_LCD_ROTATION == 270
            .swap_xy = true,
            .mirror_x = true,
#endif
        },

        .flags = {
            .buff_dma = true,
            .swap_bytes = true,
        },
    };

    s_disp = lvgl_port_add_disp(&disp_cfg);

    if (s_disp == NULL) {
        ESP_LOGE(TAG, "Cannot add display to LVGL port");
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    if (!lvgl_port_lock(1000)) {
        ESP_LOGE(TAG, "Cannot lock LVGL for display configuration");
        err = ESP_ERR_TIMEOUT;
        goto fail;
    }

    lv_event_dsc_t *event_dsc = lv_display_add_event_cb(
        s_disp,
        round_area_cb,
        LV_EVENT_INVALIDATE_AREA,
        NULL
    );

    lvgl_port_unlock();

    if (event_dsc == NULL) {
        ESP_LOGE(TAG, "Cannot register LVGL area alignment callback");
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    err = touch_attach(s_disp, s_touch);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot attach touch input: %s",
                 esp_err_to_name(err));
        goto fail;
    }

    s_display_ready = true;

    ESP_LOGI(
        TAG,
        "Display initialized: %dx%d, rotation=%d, touch rotation=%d",
        BOARD_LCD_H_RES,
        BOARD_LCD_V_RES,
        BOARD_LCD_ROTATION,
        BOARD_TOUCH_ROTATION
    );

    return ESP_OK;

fail:
    ESP_LOGE(TAG, "Display initialization failed: %s",
             esp_err_to_name(err));

    cleanup_partial();

    return err;
}

lv_display_t *display_get(void) {
    return s_display_ready ? s_disp : NULL;
}

i2c_master_bus_handle_t display_i2c_bus(void) {
    return s_display_ready ? s_i2c_bus : NULL;
}

bool display_touch_available(void) {
    return s_display_ready && s_touch_indev != NULL;
}

// Send a DCS command, with parameters, over the QSPI panel IO.
//
// The CO5300 is on QSPI: the command phase is 32 bits wide and the "write
// command" opcode has to sit in the most significant byte, exactly as the
// driver does in tx_param() (esp_lcd_co5300_spi.c). The panel IO reverses the
// bytes for the bus, so a bare command byte would go out with 0x00 in front
// and be ignored.
static esp_err_t panel_write_cmd(uint8_t cmd, const void *param, size_t size) {
    const int encoded =
            (LCD_OPCODE_WRITE_CMD << 24) | ((int) cmd << 8);

    return esp_lcd_panel_io_tx_param(
        s_panel_io,
        encoded,
        param,
        size
    );
}

// Leave sleep mode. No-op when the panel is already awake.
static esp_err_t panel_sleep_out(void) {
    if (!s_asleep) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(
        panel_write_cmd(LCD_CMD_SLEEP_OUT, NULL, 0),
        TAG,
        "Cannot exit panel sleep"
    );

    /*
     * The controller needs this settle time before it accepts any other
     * command. Without it the following Display ON and brightness write are
     * dropped and the panel stays dark.
     */
    vTaskDelay(pdMS_TO_TICKS(LCD_SLEEP_SETTLE_MS));

    s_asleep = false;
    return ESP_OK;
}

void display_set_brightness(uint8_t level) {
    if (!s_display_ready || s_panel == NULL || s_panel_io == NULL) {
        ESP_LOGW(TAG, "Brightness requested before display initialization");
        return;
    }

    /*
     * A brightness request means the screen has to be visible, so this is also
     * the wake path: ui.c restores the configured brightness on wake and the
     * panel is brought out of sleep here first.
     */
    if (panel_sleep_out() != ESP_OK) {
        return;
    }

    /*
     * On this AMOLED board a zero level is treated as turning the display off
     * through DCS Display OFF.
     *
     * That stops the image output, but it is not control of a dedicated panel
     * power rail.
     */
    if (level == 0) {
        if (!s_display_on) {
            return;
        }

        esp_err_t err = esp_lcd_panel_disp_on_off(s_panel, false);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Cannot turn display off: %s",
                     esp_err_to_name(err));
            return;
        }

        s_display_on = false;
        return;
    }

    if (!s_display_on) {
        esp_err_t err = esp_lcd_panel_disp_on_off(s_panel, true);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Cannot turn display on: %s",
                     esp_err_to_name(err));
            return;
        }

        s_display_on = true;
    }

    esp_err_t err = panel_write_cmd(
        LCD_CMD_BRIGHTNESS,
        &level,
        sizeof(level)
    );

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cannot set display brightness to %u: %s",
                 level, esp_err_to_name(err));
    }
}

void display_set_sleep(bool sleep) {
    if (!s_display_ready || s_panel == NULL || s_panel_io == NULL) {
        ESP_LOGW(TAG, "Sleep requested before display initialization");
        return;
    }

    if (!sleep) {
        if (panel_sleep_out() != ESP_OK) {
            return;
        }

        if (!s_display_on) {
            esp_err_t err = esp_lcd_panel_disp_on_off(s_panel, true);

            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Cannot turn display on after sleep: %s",
                         esp_err_to_name(err));
                return;
            }

            s_display_on = true;
        }

        return;
    }

    if (s_asleep) {
        return;
    }

    /*
     * Two steps, deepest last:
     *   1. DCS Display OFF stops the image output.
     *   2. DCS Sleep IN quiesces the controller itself.
     *
     * Neither removes the panel power rail, so this is the deepest state
     * reachable without touching the AXP2101 rails.
     */
    if (s_display_on) {
        esp_err_t err = esp_lcd_panel_disp_on_off(s_panel, false);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Cannot turn display off before sleep: %s",
                     esp_err_to_name(err));
            return;
        }

        s_display_on = false;
    }

    esp_err_t err = panel_write_cmd(LCD_CMD_SLEEP_IN, NULL, 0);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cannot enter panel sleep: %s", esp_err_to_name(err));
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(LCD_SLEEP_SETTLE_MS));

    s_asleep = true;

    ESP_LOGI(TAG, "Panel asleep (Display OFF + Sleep IN)");
}
