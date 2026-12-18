
#pragma once

#include <stdbool.h>

#include "air.h"

/**
 * @brief Запускает MQTT-клиент и Home Assistant discovery.
 *
 * Если mqtt_uri не настроен, функция ничего не делает.
 * Повторный вызов при работающем клиенте безопасен.
 */
void ha_mqtt_start(void);

/**
 * @brief Останавливает MQTT-клиент.
 *
 * Перед остановкой пытается отправить retained availability=offline
 * и дождаться подтверждения QoS 1.
 *
 * Не вызывать из MQTT event callback.
 */
void ha_mqtt_stop(void);

/**
 * @brief Возвращает состояние подключения к MQTT broker.
 */
bool ha_mqtt_connected(void);

/**
 * @brief Публикует текущую выборку датчика.
 *
 * Функция не ждёт сетевую отправку: сообщение помещается в MQTT outbox.
 * Если клиент отключён, устройство недоступно или outbox заполнен,
 * публикация может быть пропущена.
 *
 * Метрики с невалидными значениями в JSON не включаются.
 */
void ha_mqtt_publish(const air_sample_t *sample);

/**
 * @brief Управляет availability устройства в Home Assistant.
 *
 * true  -> online
 * false -> offline
 *
 * Состояние сохраняется даже в том случае, если MQTT пока отключён.
 */
void ha_mqtt_set_available(bool available);
