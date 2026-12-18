
#include "display.h"
#include "board.h"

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

static const char *TAG = "display";

#define LCD_CMD_BRIGHTNESS       0x51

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
 * Буфер очистки GRAM.
 *
 * Обычно освобождается непосредственно после синхронизации DMA.
 * Если синхронизация завершилась ошибкой, сохраняем указатель до удаления
 * panel IO, чтобы не освободить память, которая ещё может использоваться DMA.
 */
static void *s_pending_dma_buffer;

static bool s_spi_bus_initialized;
static bool s_lvgl_initialized;
static bool s_display_ready;
static bool s_display_on;

// -----------------------------------------------------------------------------
// LVGL touch input
// -----------------------------------------------------------------------------

static void IRAM_ATTR touch_isr_cb(esp_lcd_touch_handle_t tp)
{
    (void)tp;

    lv_indev_t *indev = s_touch_indev;
    if (indev != NULL) {
        lvgl_port_task_wake(LVGL_PORT_EVENT_TOUCH, indev);
    }
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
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
         * Единичный сбой чтения CST9217 не должен приводить к перезагрузке
         * устройства. В таком случае считаем, что касания нет.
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
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static esp_err_t touch_attach(lv_display_t *display,
                              esp_lcd_touch_handle_t touch)
{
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
         * При наличии INT используем событийный режим:
         * LVGL опрашивает touch после пробуждения из ISR.
         *
         * Без INT оставляем стандартный polling.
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
     * Обработчик прерывания регистрируется только после создания indev.
     * Поэтому ISR не сможет передать LVGL нулевой или ещё не созданный handle.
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

static void round_area_cb(lv_event_t *event)
{
    if (event == NULL) {
        return;
    }

    lv_area_t *area = lv_event_get_param(event);

    if (area == NULL) {
        return;
    }

    /*
     * CO5300 QSPI требует выравнивания границ окна по 2 пикселям.
     *
     * Начало округляем вниз до чётной координаты,
     * конец — вверх до нечётной.
     *
     * После округления обязательно ограничиваем область реальным
     * разрешением дисплея 466x466.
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

static esp_err_t panel_clear_gram(void)
{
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
     * Внутренняя GRAM CO5300 имеет размер 480x480.
     * Видимая область экрана — 466x466.
     *
     * Очищаем всю GRAM, чтобы за пределами видимой области не оставалось
     * случайных данных.
     *
     * draw_bitmap() ставит цветовые транзакции в очередь и возвращает
     * управление до завершения DMA.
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
     * Синхронный барьер.
     *
     * ESP-IDF гарантирует, что tx_param() дождётся завершения ранее
     * поставленных в очередь цветовых транзакций.
     *
     * lcd_cmd == -1 означает отсутствие дополнительной команды.
     * Это позволяет дождаться DMA без отправки посторонней команды
     * контроллеру дисплея.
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
         * Не освобождаем буфер: если синхронизация не удалась,
         * нельзя гарантировать, что DMA больше не использует эту память.
         *
         * Освободим его после удаления panel IO в rollback.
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

static esp_err_t panel_init(void)
{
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
     * Макрос драйвера задаёт частоту 40 MHz.
     * Для используемого CO5300 устанавливаем 80 MHz.
     */
    io_cfg.pclk_hz = 80 * 1000 * 1000;

    err = esp_lcd_new_panel_io_spi(
        (esp_lcd_spi_bus_handle_t)BOARD_LCD_QSPI_HOST,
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
     * Поворот дисплея задаётся через lvgl_port_display_cfg_t.
     * Вызывать swap_xy/mirror здесь не нужно: LVGL port применит
     * конфигурацию при добавлении display.
     */
    err = esp_lcd_panel_disp_on_off(s_panel, true);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Panel display-on failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    s_display_on = true;

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Touch initialization
// -----------------------------------------------------------------------------

static esp_err_t touch_init(void)
{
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
     * Для нового I2C master driver скорость должна быть задана явно.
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

static esp_err_t calculate_lvgl_buffer_rows(int *out_rows)
{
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
     * В обычном случае оставляем 56 KB свободной внутренней DMA-памяти
     * для WiFi, MQTT, OTA и остальных компонентов.
     *
     * Если доступный блок меньше минимального буфера плюс этот резерв,
     * оставляем небольшой резерв и используем доступную память.
     *
     * Не подменяем недостаточную память принудительным минимумом строк:
     * это приводило к попытке выделить больше памяти, чем реально доступно.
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

    *out_rows = (int)rows;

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

static void cleanup_partial(void)
{
    /*
     * Удаляем вручную созданный LVGL indev.
     * Он не был добавлен через lvgl_port_add_touch(), поэтому
     * lvgl_port_remove_touch() здесь неприменим.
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
     * Touch driver должен быть удалён до его I2C panel IO,
     * а panel IO — до удаления общей I2C-шины.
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
     * Удаляем panel до panel IO.
     */
    if (s_panel != NULL) {
        esp_err_t err = esp_lcd_panel_del(s_panel);

        if (err == ESP_OK) {
            s_panel = NULL;
            s_display_on = false;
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
     * Освобождаем отложенный DMA-буфер только после удаления panel IO:
     * до этого момента нельзя гарантировать, что контроллер больше
     * не обращается к памяти.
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

esp_err_t display_init(void)
{
    if (s_display_ready) {
        return ESP_OK;
    }

    /*
     * Если предыдущая попытка инициализации не смогла полностью освободить
     * ресурсы, не пытаемся повторно создавать те же устройства поверх них.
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

lv_display_t *display_get(void)
{
    return s_display_ready ? s_disp : NULL;
}

i2c_master_bus_handle_t display_i2c_bus(void)
{
    return s_display_ready ? s_i2c_bus : NULL;
}

void display_set_brightness(uint8_t level)
{
    if (!s_display_ready || s_panel == NULL || s_panel_io == NULL) {
        ESP_LOGW(TAG, "Brightness requested before display initialization");
        return;
    }

    /*
     * Для этой AMOLED-платы нулевой уровень трактуется как выключение
     * дисплея через DCS Display OFF.
     *
     * Это отключает вывод изображения, но не является управлением
     * отдельной линией питания панели.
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

    esp_err_t err = esp_lcd_panel_io_tx_param(
        s_panel_io,
        LCD_CMD_BRIGHTNESS,
        &level,
        sizeof(level)
    );

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cannot set display brightness to %u: %s",
                 level, esp_err_to_name(err));
    }
}
