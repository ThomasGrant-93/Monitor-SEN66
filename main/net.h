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
 * @brief Initialize ESP-NETIF, the event loop, Wi-Fi and the retry timer.
 *
 * Called once at application startup.
 * Calling it again after a successful initialization is safe.
 */
esp_err_t net_init(void);

/**
 * @brief Start the network according to the saved settings.
 *
 * With Wi-Fi credentials it starts STA.
 * Without credentials it starts the configuration AP.
 *
 * Calling it again while Wi-Fi is already running changes nothing.
 * Applying new credentials requires the network to be restarted.
 */
esp_err_t net_start(void);

/**
 * @brief Return the current network connection state.
 */
net_state_t net_state(void);

/**
 * @brief Return a pointer to the current IPv4 address.
 *
 * The returned buffer belongs to the net module.
 * To read it safely from another task, prefer net_ip_copy().
 */
const char *net_ip(void);

/**
 * @brief Copy the current IP into a caller-supplied buffer.
 *
 * Returns ESP_ERR_INVALID_SIZE if the buffer is too small.
 * An empty string means no IP has been obtained.
 */
esp_err_t net_ip_copy(char *buffer, size_t size);

/**
 * @brief Return the RSSI of the connected Wi-Fi network in dBm.
 *
 * Returns 0 if STA is not connected.
 */
int net_rssi(void);

/**
 * @brief Stable device identifier derived from the MAC.
 *
 * Format: sen66-a1b2c3
 */
const char *net_device_id(void);

/**
 * @brief SSID of the configuration access point.
 */
const char *net_ap_ssid(void);

/**
 * @brief Enable or disable Wi-Fi power saving.
 *
 * The setting is remembered even before Wi-Fi starts, if the function is
 * called ahead of time.
 */
void net_set_power_save(bool enabled);

/**
 * @brief Register a callback for a successful SNTP time synchronization.
 *
 * The callback runs in the SNTP context. It must be short and must not
 * perform lengthy blocking operations.
 */
void net_set_time_sync_cb(void (*cb)(void));
