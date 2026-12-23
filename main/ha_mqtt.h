#pragma once

#include <stdbool.h>

#include "air.h"

/**
 * @brief Start the MQTT client and Home Assistant discovery.
 *
 * If no mqtt_uri is configured, the function does nothing.
 * Calling it again while the client is running is safe.
 */
void ha_mqtt_start(void);

/**
 * @brief Stop the MQTT client.
 *
 * Before stopping it tries to publish a retained availability=offline and
 * wait for the QoS 1 acknowledgement.
 *
 * Do not call from an MQTT event callback.
 */
void ha_mqtt_stop(void);

/**
 * @brief Return the connection state to the MQTT broker.
 */
bool ha_mqtt_connected(void);

/**
 * @brief Publish the current sensor sample.
 *
 * The function does not wait for the network send: the message is placed in
 * the MQTT outbox. If the client is disconnected, the device is unavailable
 * or the outbox is full, the publish may be skipped.
 *
 * Metrics with invalid (NAN) values are not included in the JSON: a missing
 * measurement must arrive in Home Assistant as unknown, not as a stale last
 * value. A sample may contain noise only, if the SEN66 is unavailable but the
 * microphone is working.
 */
void ha_mqtt_publish(const air_sample_t *sample);

/**
 * @brief Control the device availability in Home Assistant.
 *
 * true  -> online
 * false -> offline
 *
 * Availability describes the device, not an individual sensor: a SEN66
 * failure must not mark the whole device offline while the microphone and the
 * remaining subsystems keep working. The state is kept even if MQTT is
 * currently disconnected.
 */
void ha_mqtt_set_available(bool available);
