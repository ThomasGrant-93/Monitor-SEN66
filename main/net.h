
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    NET_IDLE = 0,
    NET_CONNECTING,
    NET_CONNECTED,
    NET_PORTAL,
} net_state_t;

/**
 * @brief Инициализирует ESP-NETIF, event loop, Wi-Fi и retry timer.
 *
 * Вызывается один раз при старте приложения.
 * Повторный вызов после успешной инициализации безопасен.
 */
esp_err_t net_init(void);

/**
 * @brief Запускает сеть согласно сохранённым настройкам.
 *
 * При наличии Wi-Fi credentials запускает STA.
 * При отсутствии credentials запускает конфигурационную AP.
 *
 * Повторный вызов при уже работающем Wi-Fi ничего не меняет.
 * Для применения новых credentials требуется перезапуск сети.
 */
esp_err_t net_start(void);

/**
 * @brief Возвращает текущее состояние сетевого подключения.
 */
net_state_t net_state(void);

/**
 * @brief Возвращает указатель на текущий IPv4-адрес.
 *
 * Возвращаемый буфер принадлежит net-модулю.
 * Для безопасного чтения из другой задачи предпочтительно использовать
 * net_ip_copy().
 */
const char *net_ip(void);

/**
 * @brief Копирует текущий IP в пользовательский буфер.
 *
 * Возвращает ESP_ERR_INVALID_SIZE, если буфер слишком мал.
 * Пустая строка означает отсутствие полученного IP.
 */
esp_err_t net_ip_copy(char *buffer, size_t size);

/**
 * @brief Возвращает RSSI подключённой Wi-Fi сети в dBm.
 *
 * Возвращает 0, если STA не подключена.
 */
int net_rssi(void);

/**
 * @brief Стабильный идентификатор устройства на основе MAC.
 *
 * Формат: sen66-a1b2c3
 */
const char *net_device_id(void);

/**
 * @brief SSID конфигурационной точки доступа.
 */
const char *net_ap_ssid(void);

/**
 * @brief Включает или отключает энергосбережение Wi-Fi.
 *
 * Настройка сохраняется и до запуска Wi-Fi, если функция вызвана заранее.
 */
void net_set_power_save(bool enabled);

/**
 * @brief Регистрирует callback успешной синхронизации времени по SNTP.
 *
 * Callback вызывается из контекста SNTP. Он должен быть коротким
 * и не выполнять длительных блокирующих операций.
 */
void net_set_time_sync_cb(void (*cb)(void));
