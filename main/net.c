#include "net.h"
#include "settings.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"

#include "freertos/FreeRTOS.h"

#define FAILS_BEFORE_PORTAL       8
#define RETRY_BASE_MS             500
#define RETRY_MAX_MS              10000
#define RETRY_MAX_STEP            (RETRY_MAX_MS / RETRY_BASE_MS)

#define WIFI_AP_CHANNEL            1
#define WIFI_AP_MAX_CONNECTIONS    3

#define DEFAULT_NTP_SERVER         "pool.ntp.org"

static const char *TAG = "net";

static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

static net_state_t s_state = NET_IDLE;

static char s_ip[16] = "";
static char s_dev_id[24] = "sen66";
static char s_ap_ssid[24] = "SEN66-setup";

static bool s_initialized;
static bool s_wifi_initialized;
static bool s_wifi_started;
static bool s_has_credentials;
static bool s_sta_has_ip;
static bool s_portal_up;
static bool s_power_save_enabled;

static unsigned int s_fails;

static bool s_netif_initialized;
static bool s_event_loop_ready;
static bool s_sntp_initialized;

static void (*s_time_cb)(void);

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;

static esp_timer_handle_t s_retry_timer;

static esp_event_handler_instance_t s_wifi_handler;
static esp_event_handler_instance_t s_ip_handler;

static void handle_sta_disconnected(
    const wifi_event_sta_disconnected_t *event);

// -----------------------------------------------------------------------------
// State
// -----------------------------------------------------------------------------

static void state_set(net_state_t state, bool has_ip, const char *ip) {
    portENTER_CRITICAL(&s_state_mux);

    s_state = state;
    s_sta_has_ip = has_ip;

    if (ip != NULL) {
        snprintf(s_ip, sizeof(s_ip), "%s", ip);
    } else if (!has_ip) {
        s_ip[0] = '\0';
    }

    portEXIT_CRITICAL(&s_state_mux);
}

static void state_set_only(net_state_t state) {
    portENTER_CRITICAL(&s_state_mux);
    s_state = state;
    portEXIT_CRITICAL(&s_state_mux);
}

static void state_set_wifi_started(bool started) {
    portENTER_CRITICAL(&s_state_mux);
    s_wifi_started = started;
    portEXIT_CRITICAL(&s_state_mux);
}

static bool state_wifi_started(void) {
    portENTER_CRITICAL(&s_state_mux);
    const bool value = s_wifi_started;
    portEXIT_CRITICAL(&s_state_mux);
    return value;
}

static bool state_has_ip(void) {
    portENTER_CRITICAL(&s_state_mux);
    const bool value = s_sta_has_ip;
    portEXIT_CRITICAL(&s_state_mux);
    return value;
}

static bool state_has_credentials(void) {
    portENTER_CRITICAL(&s_state_mux);
    const bool value = s_has_credentials;
    portEXIT_CRITICAL(&s_state_mux);
    return value;
}

static bool state_portal_up(void) {
    portENTER_CRITICAL(&s_state_mux);
    const bool value = s_portal_up;
    portEXIT_CRITICAL(&s_state_mux);
    return value;
}

static void state_set_portal(bool up) {
    portENTER_CRITICAL(&s_state_mux);

    s_portal_up = up;

    if (!s_sta_has_ip) {
        s_state = up
                      ? NET_PORTAL
                      : (s_has_credentials ? NET_CONNECTING : NET_IDLE);
    }

    portEXIT_CRITICAL(&s_state_mux);
}

static unsigned int state_fail_increment(void) {
    portENTER_CRITICAL(&s_state_mux);

    if (s_fails < RETRY_MAX_STEP) {
        s_fails++;
    }

    const unsigned int result = s_fails;

    portEXIT_CRITICAL(&s_state_mux);
    return result;
}

static unsigned int state_fail_count(void) {
    portENTER_CRITICAL(&s_state_mux);
    const unsigned int result = s_fails;
    portEXIT_CRITICAL(&s_state_mux);
    return result;
}

static void state_fail_reset(void) {
    portENTER_CRITICAL(&s_state_mux);
    s_fails = 0;
    portEXIT_CRITICAL(&s_state_mux);
}

static void state_set_power_save(bool enabled) {
    portENTER_CRITICAL(&s_state_mux);
    s_power_save_enabled = enabled;
    portEXIT_CRITICAL(&s_state_mux);
}

static bool state_power_save(void) {
    portENTER_CRITICAL(&s_state_mux);
    const bool value = s_power_save_enabled;
    portEXIT_CRITICAL(&s_state_mux);
    return value;
}

// -----------------------------------------------------------------------------
// Retry timer
// -----------------------------------------------------------------------------

static void retry_timer_stop(void) {
    if (s_retry_timer == NULL) {
        return;
    }

    const esp_err_t err = esp_timer_stop(s_retry_timer);

    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Cannot stop retry timer: %s",
                 esp_err_to_name(err));
    }
}

static uint32_t retry_delay_ms(void) {
    unsigned int step = state_fail_count();

    if (step == 0) {
        step = 1;
    }

    if (step > RETRY_MAX_STEP) {
        step = RETRY_MAX_STEP;
    }

    return RETRY_BASE_MS * step;
}

static void retry_timer_start(void) {
    if (s_retry_timer == NULL) {
        ESP_LOGE(TAG, "Retry timer is not initialized");
        return;
    }

    retry_timer_stop();

    const uint32_t delay_ms = retry_delay_ms();

    const esp_err_t err = esp_timer_start_once(
        s_retry_timer,
        (uint64_t) delay_ms * 1000ULL
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot schedule Wi-Fi retry: %s",
                 esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "Next Wi-Fi retry in %u ms", delay_ms);
}

// -----------------------------------------------------------------------------
// Wi-Fi power management
// -----------------------------------------------------------------------------

static void apply_power_save(void) {
    wifi_mode_t mode;

    esp_err_t err = esp_wifi_get_mode(&mode);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cannot get Wi-Fi mode for power save: %s",
                 esp_err_to_name(err));
        return;
    }

    if (mode != WIFI_MODE_STA && mode != WIFI_MODE_APSTA) {
        return;
    }

    const bool enabled = state_power_save();

    err = esp_wifi_set_ps(
        enabled ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE
    );

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cannot set Wi-Fi power save: %s",
                 esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "Wi-Fi power save %s",
             enabled ? "enabled" : "disabled");
}

// -----------------------------------------------------------------------------
// Access point
// -----------------------------------------------------------------------------

static esp_err_t build_ap_config(wifi_config_t *config) {
    if (config == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(config, 0, sizeof(*config));

    const size_t ssid_len = strnlen(
        s_ap_ssid,
        sizeof(s_ap_ssid)
    );

    if (ssid_len == 0 || ssid_len > sizeof(config->ap.ssid)) {
        return ESP_ERR_INVALID_SIZE;
    }

    memcpy(config->ap.ssid, s_ap_ssid, ssid_len);

    config->ap.ssid_len = (uint8_t) ssid_len;
    config->ap.channel = WIFI_AP_CHANNEL;
    config->ap.max_connection = WIFI_AP_MAX_CONNECTIONS;

    /*
     * The open network is kept for compatibility with the current device
     * provisioning process.
     */
    config->ap.authmode = WIFI_AUTH_OPEN;

    return ESP_OK;
}

static esp_err_t start_portal(void) {
    if (state_portal_up()) {
        return ESP_OK;
    }

    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();

        if (s_ap_netif == NULL) {
            ESP_LOGE(TAG, "Cannot create AP network interface");
            return ESP_ERR_NO_MEM;
        }
    }

    wifi_config_t ap_config;

    esp_err_t err = build_ap_config(&ap_config);

    if (err != ESP_OK) {
        return err;
    }

    wifi_mode_t current_mode = WIFI_MODE_NULL;

    err = esp_wifi_get_mode(&current_mode);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot get Wi-Fi mode: %s",
                 esp_err_to_name(err));
        return err;
    }

    const bool wifi_started = state_wifi_started();
    const bool has_credentials = state_has_credentials();

    const wifi_mode_t target_mode = has_credentials
                                        ? WIFI_MODE_APSTA
                                        : WIFI_MODE_AP;

    /*
     * If STA is already running, enable APSTA without a second
     * esp_wifi_start().
     */
    if (current_mode != target_mode) {
        err = esp_wifi_set_mode(target_mode);

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot enable AP mode: %s",
                     esp_err_to_name(err));
            return err;
        }
    }

    err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot configure AP: %s",
                 esp_err_to_name(err));

        if (wifi_started && has_credentials) {
            esp_wifi_set_mode(WIFI_MODE_STA);
        } else if (!wifi_started) {
            esp_wifi_set_mode(WIFI_MODE_NULL);
        }

        return err;
    }

    if (!wifi_started) {
        err = esp_wifi_start();

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot start Wi-Fi AP: %s",
                     esp_err_to_name(err));

            esp_wifi_set_mode(WIFI_MODE_NULL);
            return err;
        }

        state_set_wifi_started(true);
    }

    state_set_portal(true);

    ESP_LOGW(
        TAG,
        "Configuration portal enabled: SSID='%s', URL=http://192.168.4.1",
        s_ap_ssid
    );

    return ESP_OK;
}

static esp_err_t stop_portal(void) {
    if (!state_portal_up()) {
        return ESP_OK;
    }

    if (!state_has_ip()) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_mode_t mode;

    esp_err_t err = esp_wifi_get_mode(&mode);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot get Wi-Fi mode: %s",
                 esp_err_to_name(err));
        return err;
    }

    if (mode == WIFI_MODE_APSTA) {
        /*
         * APSTA -> STA turns off the SoftAP while preserving the STA
         * connection.
         */
        err = esp_wifi_set_mode(WIFI_MODE_STA);

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot stop configuration AP: %s",
                     esp_err_to_name(err));
            return err;
        }
    } else if (mode == WIFI_MODE_AP) {
        ESP_LOGE(TAG, "STA has IP but Wi-Fi is in AP-only mode");
        return ESP_ERR_INVALID_STATE;
    }

    state_set_portal(false);

    ESP_LOGI(TAG, "Configuration portal stopped after STA connection");

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Wi-Fi reconnect
// -----------------------------------------------------------------------------

static void retry_connect_cb(void *arg) {
    (void) arg;

    if (!state_wifi_started() ||
        !state_has_credentials() ||
        state_has_ip()) {
        return;
    }

    wifi_mode_t mode;

    esp_err_t err = esp_wifi_get_mode(&mode);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Cannot get Wi-Fi mode for retry: %s",
                 esp_err_to_name(err));
        retry_timer_start();
        return;
    }

    if (mode != WIFI_MODE_STA && mode != WIFI_MODE_APSTA) {
        ESP_LOGW(TAG, "STA retry skipped: station mode is not active");
        return;
    }

    err = esp_wifi_connect();

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi reconnect attempt started");
        return;
    }

    if (err == ESP_ERR_WIFI_STATE) {
        ESP_LOGD(TAG, "Wi-Fi connection attempt is already active");
        return;
    }

    ESP_LOGW(TAG, "Wi-Fi reconnect failed: %s",
             esp_err_to_name(err));

    handle_sta_disconnected(NULL);
}

static void handle_sta_disconnected(
    const wifi_event_sta_disconnected_t *event) {
    state_set(NET_CONNECTING, false, NULL);

    if (!state_has_credentials()) {
        state_set_only(
            state_portal_up() ? NET_PORTAL : NET_IDLE
        );
        return;
    }

    const unsigned int fails = state_fail_increment();

    if (event != NULL) {
        ESP_LOGW(
            TAG,
            "Wi-Fi disconnected: reason=%u, consecutive failures=%u",
            (unsigned int)event->reason,
            fails
        );
    } else {
        ESP_LOGW(TAG, "Wi-Fi connection failed, failures=%u", fails);
    }

    if (fails >= FAILS_BEFORE_PORTAL && !state_portal_up()) {
        ESP_LOGW(
            TAG,
            "%u consecutive failures: enabling configuration portal",
            fails
        );

        const esp_err_t err = start_portal();

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot start configuration portal: %s",
                     esp_err_to_name(err));
        }
    }

    retry_timer_start();
}

// -----------------------------------------------------------------------------
// SNTP
// -----------------------------------------------------------------------------

static void on_time_sync(struct timeval *tv) {
    (void) tv;

    ESP_LOGI(TAG, "System time synchronized by SNTP");

    void (*callback)(void) = NULL;

    portENTER_CRITICAL(&s_state_mux);
    callback = s_time_cb;
    portEXIT_CRITICAL(&s_state_mux);

    if (callback != NULL) {
        callback();
    }
}

static void start_sntp(void) {
    if (s_sntp_initialized) {
        return;
    }

    const settings_t *cfg = settings_get();

    const char *server =
            cfg != NULL && cfg->ntp[0] != '\0'
                ? cfg->ntp
                : DEFAULT_NTP_SERVER;

    esp_sntp_config_t sntp_config =
            ESP_NETIF_SNTP_DEFAULT_CONFIG(server);

    sntp_config.sync_cb = on_time_sync;
    sntp_config.start = true;

    const esp_err_t err = esp_netif_sntp_init(&sntp_config);

    if (err != ESP_OK) {
        ESP_LOGE(
            TAG,
            "SNTP initialization failed (server='%s'): %s",
            server,
            esp_err_to_name(err)
        );
        return;
    }

    s_sntp_initialized = true;

    ESP_LOGI(TAG, "SNTP started using server '%s'", server);
}

// -----------------------------------------------------------------------------
// Event handlers
// -----------------------------------------------------------------------------

static void wifi_event(
    void *arg,
    esp_event_base_t base,
    int32_t id,
    void *data) {
    (void) arg;

    if (base != WIFI_EVENT) {
        return;
    }

    switch (id) {
        case WIFI_EVENT_STA_START: {
            state_set_wifi_started(true);
            state_set(NET_CONNECTING, false, NULL);

            apply_power_save();

            ESP_LOGI(TAG, "Wi-Fi station started");

            const esp_err_t err = esp_wifi_connect();

            if (err != ESP_OK && err != ESP_ERR_WIFI_STATE) {
                ESP_LOGW(TAG, "Initial Wi-Fi connect failed: %s",
                         esp_err_to_name(err));

                handle_sta_disconnected(NULL);
            }

            break;
        }

        case WIFI_EVENT_STA_CONNECTED:
            retry_timer_stop();
            state_set(NET_CONNECTING, false, NULL);

            ESP_LOGI(TAG, "Associated with access point");
            break;

        case WIFI_EVENT_STA_DISCONNECTED:
            handle_sta_disconnected(data);
            break;

        case WIFI_EVENT_STA_STOP:
            state_set_wifi_started(false);
            state_set(NET_IDLE, false, NULL);
            retry_timer_stop();

            ESP_LOGI(TAG, "Wi-Fi station stopped");
            break;

        case WIFI_EVENT_AP_START:
            ESP_LOGI(TAG, "Configuration AP started");
            state_set_portal(true);
            break;

        case WIFI_EVENT_AP_STOP:
            ESP_LOGI(TAG, "Configuration AP stopped");
            state_set_portal(false);
            break;

        default:
            break;
    }
}

static void ip_event(
    void *arg,
    esp_event_base_t base,
    int32_t id,
    void *data) {
    (void) arg;

    if (base != IP_EVENT || id != IP_EVENT_STA_GOT_IP || data == NULL) {
        return;
    }

    const ip_event_got_ip_t *event = data;

    char ip[16];

    snprintf(
        ip,
        sizeof(ip),
        IPSTR,
        IP2STR(&event->ip_info.ip)
    );

    retry_timer_stop();
    state_fail_reset();

    state_set(NET_CONNECTED, true, ip);

    ESP_LOGI(TAG, "Connected to Wi-Fi, IP=%s", ip);

    /*
     * The emergency AP turns itself off automatically after an IP has been
     * successfully obtained from the main network.
     */
    if (state_portal_up()) {
        const esp_err_t err = stop_portal();

        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Cannot stop configuration portal: %s",
                     esp_err_to_name(err));
        }
    }

    start_sntp();
}

// -----------------------------------------------------------------------------
// Initialization cleanup
// -----------------------------------------------------------------------------

static void cleanup_init(void) {
    if (s_ip_handler != NULL) {
        esp_event_handler_instance_unregister(
            IP_EVENT,
            IP_EVENT_STA_GOT_IP,
            s_ip_handler
        );

        s_ip_handler = NULL;
    }

    if (s_wifi_handler != NULL) {
        esp_event_handler_instance_unregister(
            WIFI_EVENT,
            ESP_EVENT_ANY_ID,
            s_wifi_handler
        );

        s_wifi_handler = NULL;
    }

    if (s_retry_timer != NULL) {
        esp_timer_stop(s_retry_timer);
        esp_timer_delete(s_retry_timer);
        s_retry_timer = NULL;
    }

    if (s_ap_netif != NULL) {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }

    if (s_sta_netif != NULL) {
        esp_netif_destroy_default_wifi(s_sta_netif);
        s_sta_netif = NULL;
    }

    if (s_wifi_initialized) {
        esp_wifi_deinit();
        s_wifi_initialized = false;
    }

    s_initialized = false;

    state_set_wifi_started(false);
    state_set_portal(false);
    state_set(NET_IDLE, false, NULL);
}

// -----------------------------------------------------------------------------
// Public API: initialization
// -----------------------------------------------------------------------------

esp_err_t net_init(void) {
    if (s_initialized) {
        return ESP_OK;
    }

    esp_err_t err;

    /*
     * ESP-NETIF is a global subsystem.
     * Its deinit is not supported in ESP-IDF 6.1.
     */
    if (!s_netif_initialized) {
        err = esp_netif_init();

        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            s_netif_initialized = true;
        } else {
            ESP_LOGE(TAG, "ESP-NETIF initialization failed: %s",
                     esp_err_to_name(err));
            return err;
        }
    }

    /*
     * The default event loop may have already been created by another
     * component.
     */
    if (!s_event_loop_ready) {
        err = esp_event_loop_create_default();

        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            s_event_loop_ready = true;
        } else {
            ESP_LOGE(TAG, "Default event loop creation failed: %s",
                     esp_err_to_name(err));
            return err;
        }
    }

    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();

    err = esp_wifi_init(&wifi_config);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi initialization failed: %s",
                 esp_err_to_name(err));
        return err;
    }

    s_wifi_initialized = true;

    s_sta_netif = esp_netif_create_default_wifi_sta();

    if (s_sta_netif == NULL) {
        ESP_LOGE(TAG, "Cannot create STA network interface");

        cleanup_init();

        return ESP_ERR_NO_MEM;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = retry_connect_cb,
        .arg = NULL,
        .name = "wifi_retry",
    };

    err = esp_timer_create(&timer_args, &s_retry_timer);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Retry timer creation failed: %s",
                 esp_err_to_name(err));

        cleanup_init();

        return err;
    }

    uint8_t mac[6] = {0};

    err = esp_read_mac(mac, ESP_MAC_WIFI_STA);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot read Wi-Fi MAC: %s",
                 esp_err_to_name(err));

        cleanup_init();

        return err;
    }

    snprintf(
        s_dev_id,
        sizeof(s_dev_id),
        "sen66-%02x%02x%02x",
        mac[3],
        mac[4],
        mac[5]
    );

    snprintf(
        s_ap_ssid,
        sizeof(s_ap_ssid),
        "SEN66-%02X%02X%02X",
        mac[3],
        mac[4],
        mac[5]
    );

    err = esp_event_handler_instance_register(
        WIFI_EVENT,
        ESP_EVENT_ANY_ID,
        wifi_event,
        NULL,
        &s_wifi_handler
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi event registration failed: %s",
                 esp_err_to_name(err));

        cleanup_init();

        return err;
    }

    err = esp_event_handler_instance_register(
        IP_EVENT,
        IP_EVENT_STA_GOT_IP,
        ip_event,
        NULL,
        &s_ip_handler
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "IP event registration failed: %s",
                 esp_err_to_name(err));

        cleanup_init();

        return err;
    }

    s_initialized = true;

    ESP_LOGI(TAG, "Network initialized");
    ESP_LOGI(TAG, "Device ID: %s", s_dev_id);

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Public API: start
// -----------------------------------------------------------------------------

esp_err_t net_start(void) {
    if (!s_initialized) {
        ESP_LOGE(TAG, "net_init() must be called before net_start()");
        return ESP_ERR_INVALID_STATE;
    }

    if (state_wifi_started()) {
        ESP_LOGW(TAG, "Wi-Fi is already started");
        return ESP_OK;
    }

    const settings_t *cfg = settings_get();

    if (cfg == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * No saved credentials — start AP-only.
     */
    if (cfg->wifi_ssid[0] == '\0') {
        portENTER_CRITICAL(&s_state_mux);
        s_has_credentials = false;
        s_fails = 0;
        portEXIT_CRITICAL(&s_state_mux);

        ESP_LOGW(TAG, "No Wi-Fi credentials configured");

        return start_portal();
    }

    const size_t ssid_len = strnlen(
        cfg->wifi_ssid,
        sizeof(cfg->wifi_ssid)
    );

    const size_t pass_len = strnlen(
        cfg->wifi_pass,
        sizeof(cfg->wifi_pass)
    );

    if (ssid_len == 0 ||
        ssid_len > sizeof(((wifi_config_t *) 0)->sta.ssid)) {
        ESP_LOGE(TAG, "Invalid Wi-Fi SSID length: %u",
                 (unsigned)ssid_len);
        return ESP_ERR_INVALID_SIZE;
    }

    if (pass_len >= sizeof(cfg->wifi_pass)) {
        ESP_LOGE(TAG, "Wi-Fi password is not terminated");
        return ESP_ERR_INVALID_SIZE;
    }

    if (pass_len > sizeof(((wifi_config_t *) 0)->sta.password)) {
        ESP_LOGE(TAG, "Wi-Fi password is too long");
        return ESP_ERR_INVALID_SIZE;
    }

    wifi_config_t sta_config = {0};

    memcpy(sta_config.sta.ssid, cfg->wifi_ssid, ssid_len);
    memcpy(sta_config.sta.password, cfg->wifi_pass, pass_len);

    sta_config.sta.threshold.authmode = pass_len > 0
                                            ? WIFI_AUTH_WPA2_PSK
                                            : WIFI_AUTH_OPEN;

    sta_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot set STA mode: %s",
                 esp_err_to_name(err));
        return err;
    }

    err = esp_wifi_set_config(WIFI_IF_STA, &sta_config);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot configure STA: %s",
                 esp_err_to_name(err));
        return err;
    }

    portENTER_CRITICAL(&s_state_mux);

    s_has_credentials = true;
    s_fails = 0;
    s_portal_up = false;
    s_sta_has_ip = false;
    s_state = NET_CONNECTING;
    s_ip[0] = '\0';

    portEXIT_CRITICAL(&s_state_mux);

    err = esp_wifi_start();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot start Wi-Fi: %s",
                 esp_err_to_name(err));

        state_set(NET_IDLE, false, NULL);
        return err;
    }

    state_set_wifi_started(true);

    ESP_LOGI(TAG, "Connecting to Wi-Fi SSID '%s'", cfg->wifi_ssid);

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Public API: status
// -----------------------------------------------------------------------------

net_state_t net_state(void) {
    portENTER_CRITICAL(&s_state_mux);
    const net_state_t state = s_state;
    portEXIT_CRITICAL(&s_state_mux);

    return state;
}

const char *net_ip(void) {
    /*
     * Compatible API.
     * For concurrent reads use net_ip_copy().
     */
    return s_ip;
}

esp_err_t net_ip_copy(char *buffer, size_t size) {
    if (buffer == NULL || size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    portENTER_CRITICAL(&s_state_mux);

    const size_t len = strlen(s_ip) + 1;

    if (len > size) {
        portEXIT_CRITICAL(&s_state_mux);
        return ESP_ERR_INVALID_SIZE;
    }

    memcpy(buffer, s_ip, len);

    portEXIT_CRITICAL(&s_state_mux);

    return ESP_OK;
}

int net_rssi(void) {
    if (net_state() != NET_CONNECTED) {
        return 0;
    }

    wifi_ap_record_t ap = {0};

    const esp_err_t err = esp_wifi_sta_get_ap_info(&ap);

    if (err != ESP_OK) {
        return 0;
    }

    return ap.rssi;
}

const char *net_device_id(void) {
    return s_dev_id;
}

const char *net_ap_ssid(void) {
    return s_ap_ssid;
}

// -----------------------------------------------------------------------------
// Public API: power management
// -----------------------------------------------------------------------------

void net_set_power_save(bool enabled) {
    state_set_power_save(enabled);

    if (!state_wifi_started()) {
        return;
    }

    apply_power_save();
}

// -----------------------------------------------------------------------------
// Public API: time synchronization callback
// -----------------------------------------------------------------------------

void net_set_time_sync_cb(void (*cb)(void)) {
    portENTER_CRITICAL(&s_state_mux);
    s_time_cb = cb;
    portEXIT_CRITICAL(&s_state_mux);
}
