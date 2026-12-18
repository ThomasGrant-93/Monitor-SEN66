
#pragma once

#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "lvgl.h"

/**
 * @brief Инициализирует AMOLED CO5300, сенсор CST9217 и LVGL port.
 *
 * Идемпотентная функция: повторный вызов после успешной инициализации
 * возвращает ESP_OK.
 *
 * При ошибке выполняется откат созданных ресурсов.
 */
esp_err_t display_init(void);

/**
 * @brief Возвращает LVGL display handle.
 *
 * Возвращает NULL до успешной инициализации.
 */
lv_display_t *display_get(void);

/**
 * @brief Возвращает общую I2C-шину платы.
 *
 * Используется RTC, IMU, PMU и аудиокодеком.
 * SEN66 подключён к отдельной шине.
 *
 * Шина принадлежит display-модулю и существует до выключения устройства.
 */
i2c_master_bus_handle_t display_i2c_bus(void);

/**
 * @brief Управляет яркостью AMOLED.
 *
 * level == 0 полностью выключает вывод изображения.
 * level > 0 включает дисплей и устанавливает яркость командой 0x51.
 */
void display_set_brightness(uint8_t level);
