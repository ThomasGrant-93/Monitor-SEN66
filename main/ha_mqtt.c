#include "ha_mqtt.h"

#include "air.h"
#include "net.h"
#include "pmu_axp2101.h"
#include "settings.h"
#include "version.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "mqtt_client.h"

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "ha_mqtt";

/* -------------------------------------------------------------------------- */
/* Configuration                                                              */
/* -------------------------------------------------------------------------- */

#define HA_MQTT_QOS                    1
#define HA_MQTT_STORE                  true

#define HA_MQTT_TOPIC_MAX              192
#define HA_MQTT_STATE_TOPIC_MAX        128
#define HA_MQTT_DEVICE_ID_MAX          40
#define HA_MQTT_UNIQUE_ID_MAX          96

#define HA_MQTT_LOCK_TIMEOUT_MS        100
#define HA_MQTT_OFFLINE_TIMEOUT_MS     2500
#define HA_MQTT_PUBACK_EVENT           BIT0
#define HA_MQTT_PUBACK_HISTORY         8

/* -------------------------------------------------------------------------- */
/* MQTT client and immutable runtime configuration                            */
/* -------------------------------------------------------------------------- */

static esp_mqtt_client_handle_t s_client;
static SemaphoreHandle_t s_api_mutex;
static EventGroupHandle_t s_events;

/* Settings are snapshotted once at MQTT start. Network/MQTT settings are
 * applied after reboot, so this copy remains immutable while the client runs.
 */
static settings_t s_settings;
static char s_device_id[HA_MQTT_DEVICE_ID_MAX];
static char s_state_topic[HA_MQTT_STATE_TOPIC_MAX];
static char s_avty_topic[HA_MQTT_STATE_TOPIC_MAX];

/* -------------------------------------------------------------------------- */
/* Cross-task state                                                           */
/* -------------------------------------------------------------------------- */

static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;

static bool s_connected;
static bool s_available;
static bool s_availability_dirty = true;
static uint32_t s_availability_generation;

static bool s_discovery_pending = true;
static bool s_discovery_running;

static bool s_battery_presence_known;
static bool s_battery_present;

/* Recent QoS 1 acknowledgements are kept to handle the case where PUBACK is
 * delivered before esp_mqtt_client_enqueue() returns its message ID to the
 * caller. The ring is only used by the graceful-stop path.
 */
static int s_puback_ids[HA_MQTT_PUBACK_HISTORY];
static unsigned s_puback_next;

/* -------------------------------------------------------------------------- */
/* Small synchronization helpers                                              */
/* -------------------------------------------------------------------------- */

static bool api_mutex_init(void) {
    /* ha_mqtt_start() is called once by app_main before the sensor task starts. */
    if (s_api_mutex != NULL) {
        return true;
    }

    s_api_mutex = xSemaphoreCreateMutex();
    if (s_api_mutex == NULL) {
        ESP_LOGE(TAG, "Cannot create MQTT API mutex");
        return false;
    }

    return true;
}

static bool api_lock(TickType_t timeout) {
    return s_api_mutex != NULL &&
           xSemaphoreTake(s_api_mutex, timeout) == pdTRUE;
}

static void api_unlock(void) {
    if (s_api_mutex != NULL) {
        (void) xSemaphoreGive(s_api_mutex);
    }
}

static bool state_is_connected(void) {
    bool value;

    portENTER_CRITICAL(&s_state_mux);
    value = s_connected;
    portEXIT_CRITICAL(&s_state_mux);

    return value;
}

static bool state_is_available(void) {
    bool value;

    portENTER_CRITICAL(&s_state_mux);
    value = s_available;
    portEXIT_CRITICAL(&s_state_mux);

    return value;
}

static void state_set_connected(bool connected) {
    portENTER_CRITICAL(&s_state_mux);

    s_connected = connected;
    s_availability_dirty = true;
    s_availability_generation++;

    if (connected) {
        s_discovery_pending = true;
        s_discovery_running = false;
        s_battery_presence_known = false;
    } else {
        s_discovery_pending = true;
        s_discovery_running = false;
        s_battery_presence_known = false;
    }

    portEXIT_CRITICAL(&s_state_mux);
}

static void state_set_available(bool available) {
    portENTER_CRITICAL(&s_state_mux);

    if (s_available != available) {
        s_available = available;
        s_availability_dirty = true;
        s_availability_generation++;
    }

    portEXIT_CRITICAL(&s_state_mux);
}

static bool state_claim_discovery(void) {
    bool claimed = false;

    portENTER_CRITICAL(&s_state_mux);

    if (s_connected && s_discovery_pending && !s_discovery_running) {
        s_discovery_running = true;
        claimed = true;
    }

    portEXIT_CRITICAL(&s_state_mux);

    return claimed;
}

static void state_finish_discovery(bool success) {
    portENTER_CRITICAL(&s_state_mux);
    /* A disconnect may race with discovery enqueueing. Never mark discovery
     * complete for a connection that disappeared during publication.
     */
    s_discovery_pending = !success || !s_connected;
    s_discovery_running = false;
    portEXIT_CRITICAL(&s_state_mux);
}

static bool state_discovery_pending(void) {
    bool pending;

    portENTER_CRITICAL(&s_state_mux);
    pending = s_discovery_pending;
    portEXIT_CRITICAL(&s_state_mux);

    return pending;
}

static void battery_presence_set(bool known, bool present) {
    portENTER_CRITICAL(&s_state_mux);
    s_battery_presence_known = known;
    s_battery_present = present;
    portEXIT_CRITICAL(&s_state_mux);
}

static void battery_presence_get(bool *known, bool *present) {
    portENTER_CRITICAL(&s_state_mux);
    if (known != NULL) {
        *known = s_battery_presence_known;
    }
    if (present != NULL) {
        *present = s_battery_present;
    }
    portEXIT_CRITICAL(&s_state_mux);
}

/* -------------------------------------------------------------------------- */
/* MQTT publication                                                           */
/* -------------------------------------------------------------------------- */

static int mqtt_enqueue_raw(
    esp_mqtt_client_handle_t client,
    const char *topic,
    const char *payload,
    int payload_len,
    bool retain) {
    if (client == NULL || topic == NULL || payload_len < 0 ||
        (payload == NULL && payload_len != 0)) {
        return -1;
    }

    /* Use a valid pointer for zero-length retained messages. An empty retained
     * payload removes the corresponding discovery configuration in MQTT.
     */
    if (payload == NULL) {
        payload = "";
    }

    const int message_id = esp_mqtt_client_enqueue(
        client,
        topic,
        payload,
        payload_len,
        HA_MQTT_QOS,
        retain ? 1 : 0,
        HA_MQTT_STORE
    );

    if (message_id < 0) {
        if (message_id == -2) {
            ESP_LOGW(TAG, "MQTT outbox full; message dropped: %s", topic);
        } else {
            ESP_LOGW(TAG, "Cannot enqueue MQTT message: %s (id=%d)",
                     topic, message_id);
        }
    }

    return message_id;
}

static int mqtt_enqueue_text(
    esp_mqtt_client_handle_t client,
    const char *topic,
    const char *payload,
    bool retain) {
    if (payload == NULL) {
        return mqtt_enqueue_raw(client, topic, "", 0, retain);
    }

    const size_t len = strlen(payload);
    if (len > INT32_MAX) {
        ESP_LOGE(TAG, "MQTT payload is too large");
        return -1;
    }

    return mqtt_enqueue_raw(client, topic, payload, (int) len, retain);
}

static bool mqtt_publish_json(
    esp_mqtt_client_handle_t client,
    const char *topic,
    cJSON *root,
    bool retain) {
    if (root == NULL) {
        return false;
    }

    char *payload = cJSON_PrintUnformatted(root);
    if (payload == NULL) {
        ESP_LOGE(TAG, "Cannot serialize JSON for topic %s", topic);
        cJSON_Delete(root);
        return false;
    }

    const int message_id = mqtt_enqueue_text(client, topic, payload, retain);

    cJSON_free(payload);
    cJSON_Delete(root);

    return message_id >= 0;
}

/* -------------------------------------------------------------------------- */
/* Availability                                                               */
/* -------------------------------------------------------------------------- */

static bool publish_availability_if_dirty(esp_mqtt_client_handle_t client) {
    bool connected;
    bool available;
    bool dirty;
    uint32_t generation;

    portENTER_CRITICAL(&s_state_mux);
    connected = s_connected;
    available = s_available;
    dirty = s_availability_dirty;
    generation = s_availability_generation;
    portEXIT_CRITICAL(&s_state_mux);

    if (!connected || !dirty || client == NULL || s_avty_topic[0] == '\0') {
        return false;
    }

    const char *payload = available ? "online" : "offline";
    const int message_id = mqtt_enqueue_text(client, s_avty_topic, payload, true);
    if (message_id < 0) {
        /* Keep dirty set. It will be retried by the next state update,
         * reconnect, or PUBACK event after the outbox has made room.
         */
        return false;
    }

    portENTER_CRITICAL(&s_state_mux);
    if (s_availability_generation == generation &&
        s_available == available && s_connected) {
        s_availability_dirty = false;
    }
    portEXIT_CRITICAL(&s_state_mux);

    return true;
}

/* -------------------------------------------------------------------------- */
/* JSON helpers                                                               */
/* -------------------------------------------------------------------------- */

static bool json_add_string(cJSON *object, const char *key, const char *value) {
    return object != NULL && key != NULL && value != NULL &&
           cJSON_AddStringToObject(object, key, value) != NULL;
}

static bool json_add_number(cJSON *object, const char *key, double value) {
    return object != NULL && key != NULL && isfinite(value) &&
           cJSON_AddNumberToObject(object, key, value) != NULL;
}

static bool json_add_bool(cJSON *object, const char *key, bool value) {
    return object != NULL && key != NULL &&
           cJSON_AddBoolToObject(object, key, value) != NULL;
}

static bool json_add_device(cJSON *root) {
    if (root == NULL || s_device_id[0] == '\0') {
        return false;
    }

    const char *device_name = s_settings.device_name[0]
                                  ? s_settings.device_name
                                  : APP_NAME;

    cJSON *device = cJSON_AddObjectToObject(root, "dev");
    if (device == NULL) {
        return false;
    }

    cJSON *identifiers = cJSON_AddArrayToObject(device, "ids");
    if (identifiers == NULL) {
        return false;
    }

    cJSON *identifier = cJSON_CreateString(s_device_id);
    if (identifier == NULL) {
        return false;
    }

    if (!cJSON_AddItemToArray(identifiers, identifier)) {
        cJSON_Delete(identifier);
        return false;
    }

    return json_add_string(device, "name", device_name) &&
           json_add_string(device, "mdl", "SEN66 + ESP32-S3 AMOLED 1.75") &&
           json_add_string(device, "mf", "DIY") &&
           json_add_string(device, "sw", APP_VERSION);
}

static bool build_discovery_topic(
    char *out,
    size_t out_size,
    const char *component,
    const char *key) {
    if (out == NULL || out_size == 0 || component == NULL || key == NULL ||
        s_settings.mqtt_prefix[0] == '\0' || s_device_id[0] == '\0') {
        return false;
    }

    size_t prefix_len = strnlen(
        s_settings.mqtt_prefix,
        sizeof(s_settings.mqtt_prefix)
    );

    while (prefix_len > 0 && s_settings.mqtt_prefix[prefix_len - 1] == '/') {
        prefix_len--;
    }

    if (prefix_len == 0) {
        return false;
    }

    for (size_t i = 0; i < prefix_len; i++) {
        const unsigned char ch = (unsigned char) s_settings.mqtt_prefix[i];
        if (ch == '+' || ch == '#' || ch < 0x20U || ch == 0x7fU) {
            ESP_LOGE(TAG, "Invalid MQTT discovery prefix");
            return false;
        }
    }

    const int written = snprintf(
        out,
        out_size,
        "%.*s/%s/%s/%s/config",
        (int) prefix_len,
        s_settings.mqtt_prefix,
        component,
        s_device_id,
        key
    );

    return written > 0 && (size_t) written < out_size;
}

static bool build_unique_id(char *out, size_t out_size, const char *key) {
    if (out == NULL || out_size == 0 || key == NULL || s_device_id[0] == '\0') {
        return false;
    }

    const int written = snprintf(out, out_size, "%s_%s", s_device_id, key);
    return written > 0 && (size_t) written < out_size;
}

static bool build_value_template(char *out, size_t out_size, const char *key) {
    if (out == NULL || out_size == 0 || key == NULL) {
        return false;
    }

    const int written = snprintf(out, out_size, "{{ value_json.%s }}", key);
    return written > 0 && (size_t) written < out_size;
}

/* -------------------------------------------------------------------------- */
/* Home Assistant metadata                                                   */
/* -------------------------------------------------------------------------- */

static const char *metric_device_class(air_metric_t metric) {
    switch (metric) {
        case AIR_PM1: return "pm1";
        case AIR_PM25: return "pm25";
        case AIR_PM4: return "pm4";
        case AIR_PM10: return "pm10";
        case AIR_HUM: return "humidity";
        case AIR_TEMP: return "temperature";
        case AIR_CO2: return "carbon_dioxide";
        case AIR_NOISE: return "sound_pressure";
        default: return "";
    }
}

static const char *metric_icon(air_metric_t metric) {
    switch (metric) {
        case AIR_VOC: return "mdi:air-filter";
        case AIR_NOX: return "mdi:molecule";
        case AIR_PM4: return "mdi:blur";
        default: return "";
    }
}

/* -------------------------------------------------------------------------- */
/* Home Assistant sensor discovery                                            */
/* -------------------------------------------------------------------------- */

static bool publish_sensor_discovery(
    esp_mqtt_client_handle_t client,
    const char *component,
    const char *key,
    const char *name,
    const char *value_template,
    const char *unit,
    const char *device_class,
    const char *state_class,
    const char *entity_category,
    const char *icon,
    int suggested_precision) {
    if (client == NULL || component == NULL || key == NULL || name == NULL ||
        value_template == NULL) {
        return false;
    }

    char topic[HA_MQTT_TOPIC_MAX];
    char unique_id[HA_MQTT_UNIQUE_ID_MAX];

    if (!build_discovery_topic(topic, sizeof(topic), component, key) ||
        !build_unique_id(unique_id, sizeof(unique_id), key)) {
        return false;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return false;
    }

    bool ok =
            json_add_string(root, "name", name) &&
            json_add_string(root, "uniq_id", unique_id) &&
            json_add_string(root, "stat_t", s_state_topic) &&
            json_add_string(root, "avty_t", s_avty_topic) &&
            json_add_string(root, "pl_avail", "online") &&
            json_add_string(root, "pl_not_avail", "offline") &&
            json_add_string(root, "val_tpl", value_template);

    if (ok && unit != NULL && unit[0] != '\0') {
        ok = json_add_string(root, "unit_of_meas", unit);
    }
    if (ok && device_class != NULL && device_class[0] != '\0') {
        ok = json_add_string(root, "dev_cla", device_class);
    }
    if (ok && state_class != NULL && state_class[0] != '\0') {
        ok = json_add_string(root, "stat_cla", state_class);
    }
    if (ok && entity_category != NULL && entity_category[0] != '\0') {
        ok = json_add_string(root, "ent_cat", entity_category);
    }
    if (ok && icon != NULL && icon[0] != '\0') {
        ok = json_add_string(root, "ic", icon);
    }
    if (ok && suggested_precision >= 0) {
        ok = json_add_number(root, "sug_dsp_prc", suggested_precision);
    }
    if (ok) {
        ok = json_add_device(root);
    }

    if (!ok) {
        ESP_LOGE(TAG, "Cannot build discovery JSON for %s", key);
        cJSON_Delete(root);
        return false;
    }

    return mqtt_publish_json(client, topic, root, true);
}

static bool publish_metric_discovery(
    esp_mqtt_client_handle_t client,
    air_metric_t metric) {
    const char *key = air_metric_key(metric);
    if (key == NULL || key[0] == '\0') {
        return false;
    }

    char value_template[96];
    if (!build_value_template(value_template, sizeof(value_template), key)) {
        return false;
    }

    return publish_sensor_discovery(
        client,
        "sensor",
        key,
        air_metric_label(metric),
        value_template,
        air_metric_unit_ha(metric),
        metric_device_class(metric),
        "measurement",
        NULL,
        metric_icon(metric),
        air_metric_decimals(metric)
    );
}

static bool publish_extra_discovery(esp_mqtt_client_handle_t client) {
    const bool level_ok = publish_sensor_discovery(
        client,
        "sensor",
        "level",
        "Air quality",
        "{{ value_json.level }}",
        NULL,
        NULL,
        NULL,
        NULL,
        "mdi:weather-windy",
        -1
    );

    const bool rssi_ok = publish_sensor_discovery(
        client,
        "sensor",
        "rssi",
        "WiFi",
        "{{ value_json.rssi }}",
        "dBm",
        "signal_strength",
        "measurement",
        "diagnostic",
        NULL,
        -1
    );

    return level_ok && rssi_ok;
}

/* -------------------------------------------------------------------------- */
/* Battery discovery                                                          */
/* -------------------------------------------------------------------------- */

typedef struct {
    const char *component;
    const char *key;
    const char *name;
    const char *value_template;
    const char *unit;
    const char *device_class;
    const char *state_class;
    const char *payload_on;
    const char *payload_off;
} battery_entity_t;

static const battery_entity_t s_battery_entities[] = {
    {
        .component = "sensor",
        .key = "battery",
        .name = "Battery",
        .value_template = "{{ value_json.bat }}",
        .unit = "%",
        .device_class = "battery",
        .state_class = "measurement",
    },
    {
        .component = "sensor",
        .key = "bat_mv",
        .name = "Battery voltage",
        .value_template = "{{ value_json.bat_mv }}",
        .unit = "mV",
        .device_class = "voltage",
        .state_class = "measurement",
    },
    {
        .component = "binary_sensor",
        .key = "charging",
        .name = "Charging",
        .value_template = "{{ 'ON' if value_json.charging else 'OFF' }}",
        .device_class = "battery_charging",
        .payload_on = "ON",
        .payload_off = "OFF",
    },
    {
        .component = "binary_sensor",
        .key = "usb",
        .name = "USB power",
        .value_template = "{{ 'ON' if value_json.usb else 'OFF' }}",
        .device_class = "plug",
        .payload_on = "ON",
        .payload_off = "OFF",
    },
};

static bool publish_battery_entity(
    esp_mqtt_client_handle_t client,
    const battery_entity_t *entity) {
    if (client == NULL || entity == NULL) {
        return false;
    }

    char topic[HA_MQTT_TOPIC_MAX];
    char unique_id[HA_MQTT_UNIQUE_ID_MAX];

    if (!build_discovery_topic(topic, sizeof(topic), entity->component, entity->key) ||
        !build_unique_id(unique_id, sizeof(unique_id), entity->key)) {
        return false;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return false;
    }

    bool ok =
            json_add_string(root, "name", entity->name) &&
            json_add_string(root, "uniq_id", unique_id) &&
            json_add_string(root, "stat_t", s_state_topic) &&
            json_add_string(root, "avty_t", s_avty_topic) &&
            json_add_string(root, "pl_avail", "online") &&
            json_add_string(root, "pl_not_avail", "offline") &&
            json_add_string(root, "val_tpl", entity->value_template) &&
            json_add_string(root, "ent_cat", "diagnostic");

    if (ok && entity->unit != NULL) {
        ok = json_add_string(root, "unit_of_meas", entity->unit);
    }
    if (ok && entity->device_class != NULL) {
        ok = json_add_string(root, "dev_cla", entity->device_class);
    }
    if (ok && entity->state_class != NULL) {
        ok = json_add_string(root, "stat_cla", entity->state_class);
    }
    if (ok && entity->payload_on != NULL) {
        ok = json_add_string(root, "pl_on", entity->payload_on);
    }
    if (ok && entity->payload_off != NULL) {
        ok = json_add_string(root, "pl_off", entity->payload_off);
    }
    if (ok) {
        ok = json_add_device(root);
    }

    if (!ok) {
        ESP_LOGE(TAG, "Cannot build battery discovery JSON: %s", entity->key);
        cJSON_Delete(root);
        return false;
    }

    return mqtt_publish_json(client, topic, root, true);
}

static bool clear_battery_entity(
    esp_mqtt_client_handle_t client,
    const battery_entity_t *entity) {
    char topic[HA_MQTT_TOPIC_MAX];

    if (entity == NULL ||
        !build_discovery_topic(topic, sizeof(topic), entity->component, entity->key)) {
        return false;
    }

    return mqtt_enqueue_raw(client, topic, "", 0, true) >= 0;
}

static bool publish_battery_discovery(
    esp_mqtt_client_handle_t client,
    bool present) {
    bool success = true;

    for (size_t i = 0;
         i < sizeof(s_battery_entities) / sizeof(s_battery_entities[0]);
         i++) {
        const battery_entity_t *entity = &s_battery_entities[i];
        const bool result = present
                                ? publish_battery_entity(client, entity)
                                : clear_battery_entity(client, entity);
        if (!result) {
            success = false;
        }
    }

    if (success) {
        ESP_LOGI(TAG, "%s battery discovery", present ? "Published" : "Cleared");
    }

    return success;
}

typedef struct {
    bool known;
    bool present;
    pmu_status_t status;
} battery_snapshot_t;

/* Read the PMU before taking the MQTT API mutex. PMU access may perform I2C
 * transactions and must not hold up unrelated MQTT operations.
 */
static battery_snapshot_t battery_snapshot_read(void) {
    battery_snapshot_t snapshot = {0};

    if (!pmu_available()) {
        snapshot.known = true;
        snapshot.present = false;
        return snapshot;
    }

    if (pmu_read(&snapshot.status) != ESP_OK) {
        return snapshot;
    }

    snapshot.known = true;
    snapshot.present = snapshot.status.present;
    return snapshot;
}

static void refresh_battery_discovery(
    esp_mqtt_client_handle_t client,
    const battery_snapshot_t *battery) {
    if (client == NULL || battery == NULL || !battery->known ||
        s_settings.mqtt_prefix[0] == '\0') {
        return;
    }

    bool known;
    bool previous;
    battery_presence_get(&known, &previous);

    if (known && previous == battery->present) {
        return;
    }

    if (!publish_battery_discovery(client, battery->present)) {
        /* Keep the old value but mark it unknown so the next telemetry cycle
         * retries the retained discovery update.
         */
        battery_presence_set(false, previous);
        return;
    }

    battery_presence_set(true, battery->present);
}

/* -------------------------------------------------------------------------- */
/* Discovery publication                                                      */
/* -------------------------------------------------------------------------- */

static bool publish_all_discovery(esp_mqtt_client_handle_t client) {
    if (s_settings.mqtt_prefix[0] == '\0') {
        ESP_LOGI(TAG, "Home Assistant discovery disabled (empty prefix)");
        battery_presence_set(false, false);
        return true;
    }

    if (client == NULL || !state_is_connected()) {
        return false;
    }

    bool success = true;

    for (int metric = 0; metric < AIR_METRIC_COUNT; metric++) {
        if (!publish_metric_discovery(client, (air_metric_t) metric)) {
            ESP_LOGW(TAG, "Discovery enqueue failed for metric %d", metric);
            success = false;
        }
    }

    if (!publish_extra_discovery(client)) {
        ESP_LOGW(TAG, "Extra discovery enqueue failed");
        success = false;
    }

    ESP_LOGI(TAG, "Discovery enqueue %s", success ? "completed" : "incomplete; will retry");
    return success;
}

static void discovery_try_pending(esp_mqtt_client_handle_t client) {
    if (!state_claim_discovery()) {
        return;
    }

    const bool success = publish_all_discovery(client);
    state_finish_discovery(success);
}

/* -------------------------------------------------------------------------- */
/* PUBACK history for graceful shutdown                                       */
/* -------------------------------------------------------------------------- */

static void puback_history_clear(void) {
    portENTER_CRITICAL(&s_state_mux);
    memset(s_puback_ids, 0xff, sizeof(s_puback_ids));
    s_puback_next = 0;
    portEXIT_CRITICAL(&s_state_mux);

    if (s_events != NULL) {
        (void) xEventGroupClearBits(s_events, HA_MQTT_PUBACK_EVENT);
    }
}

static void puback_record(int message_id) {
    portENTER_CRITICAL(&s_state_mux);
    s_puback_ids[s_puback_next] = message_id;
    s_puback_next = (s_puback_next + 1U) % HA_MQTT_PUBACK_HISTORY;
    portEXIT_CRITICAL(&s_state_mux);

    if (s_events != NULL) {
        (void) xEventGroupSetBits(s_events, HA_MQTT_PUBACK_EVENT);
    }
}

static bool puback_seen(int message_id) {
    bool found = false;

    portENTER_CRITICAL(&s_state_mux);
    for (size_t i = 0; i < HA_MQTT_PUBACK_HISTORY; i++) {
        if (s_puback_ids[i] == message_id) {
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_state_mux);

    return found;
}

static bool wait_for_puback(int message_id, TickType_t timeout) {
    if (message_id < 0 || s_events == NULL) {
        return false;
    }

    const TickType_t started = xTaskGetTickCount();

    for (;;) {
        if (puback_seen(message_id)) {
            return true;
        }

        const TickType_t elapsed = xTaskGetTickCount() - started;
        if (elapsed >= timeout) {
            return puback_seen(message_id);
        }

        const TickType_t remaining = timeout - elapsed;
        (void) xEventGroupWaitBits(
            s_events,
            HA_MQTT_PUBACK_EVENT,
            pdTRUE,
            pdFALSE,
            remaining
        );
    }
}

/* -------------------------------------------------------------------------- */
/* MQTT event handler                                                         */
/* -------------------------------------------------------------------------- */

static void mqtt_event(
    void *arg,
    esp_event_base_t base,
    int32_t id,
    void *data) {
    (void) base;

    /* The event argument is the client instance. Avoid reading the mutable
     * global s_client from the MQTT task while another task stops the client.
     */
    esp_mqtt_client_handle_t client = (esp_mqtt_client_handle_t) arg;
    const esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t) data;

    if (client == NULL) {
        return;
    }

    switch ((esp_mqtt_event_id_t) id) {
        case MQTT_EVENT_CONNECTED:
            state_set_connected(true);
            ESP_LOGI(TAG, "Connected to MQTT broker");
            (void) publish_availability_if_dirty(client);
            discovery_try_pending(client);
            break;

        case MQTT_EVENT_DISCONNECTED:
            state_set_connected(false);
            ESP_LOGW(TAG, "Disconnected from MQTT broker");
            break;

        case MQTT_EVENT_PUBLISHED:
            if (event != NULL) {
                puback_record(event->msg_id);
            }
            /* An outbox-full availability message remains dirty. Retry it
             * when an earlier QoS 1 message is acknowledged and frees space.
             */
            (void) publish_availability_if_dirty(client);
            break;

        case MQTT_EVENT_ERROR:
            if (event != NULL && event->error_handle != NULL) {
                ESP_LOGW(TAG, "MQTT error, type=%d", event->error_handle->error_type);
            } else {
                ESP_LOGW(TAG, "MQTT error");
            }
            break;

        default:
            break;
    }
}

/* -------------------------------------------------------------------------- */
/* Public API: start / stop / status                                          */
/* -------------------------------------------------------------------------- */

void ha_mqtt_start(void) {
    settings_t cfg;
    esp_err_t err = settings_snapshot(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot read settings: %s", esp_err_to_name(err));
        return;
    }

    if (cfg.mqtt_uri[0] == '\0') {
        ESP_LOGI(TAG, "MQTT broker is not configured");
        return;
    }

    if (!api_mutex_init()) {
        return;
    }

    if (!api_lock(pdMS_TO_TICKS(1000))) {
        ESP_LOGE(TAG, "Cannot acquire MQTT API mutex");
        return;
    }

    if (s_client != NULL) {
        api_unlock();
        return;
    }

    const char *device_id = net_device_id();
    if (device_id == NULL || device_id[0] == '\0') {
        ESP_LOGE(TAG, "Device ID is unavailable");
        api_unlock();
        return;
    }

    const int id_len = snprintf(s_device_id, sizeof(s_device_id), "%s", device_id);
    if (id_len <= 0 || (size_t) id_len >= sizeof(s_device_id)) {
        ESP_LOGE(TAG, "Device ID is too long");
        s_device_id[0] = '\0';
        api_unlock();
        return;
    }

    s_settings = cfg;

    int written = snprintf(s_state_topic, sizeof(s_state_topic), "%s/state", s_device_id);
    if (written <= 0 || (size_t) written >= sizeof(s_state_topic)) {
        ESP_LOGE(TAG, "State topic is too long");
        api_unlock();
        return;
    }

    written = snprintf(s_avty_topic, sizeof(s_avty_topic), "%s/status", s_device_id);
    if (written <= 0 || (size_t) written >= sizeof(s_avty_topic)) {
        ESP_LOGE(TAG, "Availability topic is too long");
        api_unlock();
        return;
    }

    if (s_events == NULL) {
        s_events = xEventGroupCreate();
        if (s_events == NULL) {
            ESP_LOGE(TAG, "Cannot create MQTT event group");
            api_unlock();
            return;
        }
    }

    puback_history_clear();

    const esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = s_settings.mqtt_uri,
        .credentials.username =
        s_settings.mqtt_user[0] ? s_settings.mqtt_user : NULL,
        .credentials.authentication.password =
        s_settings.mqtt_pass[0] ? s_settings.mqtt_pass : NULL,
        .credentials.client_id = s_device_id,
        .session.last_will = {
            .topic = s_avty_topic,
            .msg = "offline",
            .qos = HA_MQTT_QOS,
            .retain = true,
        },
        .session.keepalive = 30,
        .network.reconnect_timeout_ms = 5000,
    };

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (s_client == NULL) {
        ESP_LOGE(TAG, "Cannot create MQTT client");
        api_unlock();
        return;
    }

    err = esp_mqtt_client_register_event(
        s_client,
        ESP_EVENT_ANY_ID,
        mqtt_event,
        s_client
    );

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT event registration failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        api_unlock();
        return;
    }

    state_set_connected(false);

    err = esp_mqtt_client_start(s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT client start failed: %s", esp_err_to_name(err));
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
        api_unlock();
        return;
    }

    ESP_LOGI(TAG, "MQTT client started");
    api_unlock();
}

void ha_mqtt_stop(void) {
    if (s_api_mutex == NULL || !api_lock(portMAX_DELAY)) {
        return;
    }

    esp_mqtt_client_handle_t client = s_client;
    if (client == NULL) {
        api_unlock();
        return;
    }

    if (state_is_connected() && s_events != NULL) {
        puback_history_clear();

        const int message_id = mqtt_enqueue_text(
            client,
            s_avty_topic,
            "offline",
            true
        );

        if (message_id >= 0 &&
            !wait_for_puback(message_id, pdMS_TO_TICKS(HA_MQTT_OFFLINE_TIMEOUT_MS))) {
            ESP_LOGW(TAG, "Timed out waiting for offline PUBACK");
        }
    }

    esp_err_t err = esp_mqtt_client_stop(client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT client stop failed: %s", esp_err_to_name(err));
        api_unlock();
        return;
    }

    /* stop() has joined the MQTT task, so the event callback can no longer
     * access this instance. Clear the global before destroy to prevent new
     * public API calls from obtaining a stopped handle.
     */
    s_client = NULL;
    state_set_connected(false);
    state_finish_discovery(false);
    battery_presence_set(false, false);

    err = esp_mqtt_client_destroy(client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MQTT client destroy failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "MQTT client stopped");
    }

    api_unlock();
}

bool ha_mqtt_connected(void) {
    return state_is_connected();
}

/* -------------------------------------------------------------------------- */
/* Public API: availability                                                   */
/* -------------------------------------------------------------------------- */

void ha_mqtt_set_available(bool available) {
    state_set_available(available);

    /* Do not drop a state transition because the API mutex was briefly busy.
     * The sensor task can wait here: this operation only enqueues one small
     * MQTT message and does not wait for a broker acknowledgement.
     */
    if (!api_lock(portMAX_DELAY)) {
        return;
    }

    esp_mqtt_client_handle_t client = s_client;
    if (client != NULL) {
        (void) publish_availability_if_dirty(client);
    }

    api_unlock();
}

/* -------------------------------------------------------------------------- */
/* Measurement JSON                                                           */
/* -------------------------------------------------------------------------- */

static double metric_round(float value, int decimals) {
    static const double factors[] = {1.0, 10.0, 100.0, 1000.0};

    if (decimals < 0) {
        decimals = 0;
    } else if (decimals > 3) {
        decimals = 3;
    }

    const double factor = factors[decimals];
    return round((double) value * factor) / factor;
}

static bool add_measurements(cJSON *root, const air_sample_t *sample) {
    for (int m = 0; m < AIR_METRIC_COUNT; m++) {
        const float value = sample->v[m];
        if (!isfinite(value)) {
            continue;
        }

        const air_metric_t metric = (air_metric_t) m;
        const char *key = air_metric_key(metric);
        if (key == NULL || key[0] == '\0') {
            continue;
        }

        const double rounded = metric_round(value, air_metric_decimals(metric));
        if (!json_add_number(root, key, rounded)) {
            ESP_LOGE(TAG, "Cannot add metric to JSON: %s", key);
            return false;
        }
    }

    return true;
}

static bool add_overall_level(cJSON *root, const air_sample_t *sample) {
    static const char *const levels[] = {
        "good", "fair", "moderate", "poor", "bad"
    };

    const air_level_t level = air_overall(sample);
    const char *name = ((unsigned) level < (sizeof(levels) / sizeof(levels[0])))
                           ? levels[level]
                           : "unknown";

    return json_add_string(root, "level", name);
}

static bool add_battery_state(cJSON *root, const battery_snapshot_t *battery) {
    if (root == NULL || battery == NULL || !battery->known || !battery->present) {
        return true;
    }

    if (battery->status.percent >= 0 && battery->status.percent <= 100) {
        if (!json_add_number(root, "bat", battery->status.percent)) {
            return false;
        }
    }

    if (battery->status.millivolts > 0) {
        if (!json_add_number(root, "bat_mv", battery->status.millivolts)) {
            return false;
        }
    }

    return json_add_bool(root, "charging", battery->status.charging) &&
           json_add_bool(root, "usb", battery->status.vbus);
}

/* -------------------------------------------------------------------------- */
/* Public API: telemetry                                                      */
/* -------------------------------------------------------------------------- */

void ha_mqtt_publish(const air_sample_t *sample) {
    if (sample == NULL || s_api_mutex == NULL) {
        return;
    }

    /* Do potentially blocking I2C work before taking the MQTT API mutex. */
    const battery_snapshot_t battery = battery_snapshot_read();

    if (!api_lock(pdMS_TO_TICKS(HA_MQTT_LOCK_TIMEOUT_MS))) {
        return;
    }

    esp_mqtt_client_handle_t client = s_client;
    if (client == NULL || !state_is_connected()) {
        api_unlock();
        return;
    }

    (void) publish_availability_if_dirty(client);

    if (state_discovery_pending()) {
        discovery_try_pending(client);
    }

    if (s_settings.mqtt_prefix[0] != '\0' && !state_discovery_pending()) {
        refresh_battery_discovery(client, &battery);
    }

    if (!state_is_available()) {
        api_unlock();
        return;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        ESP_LOGE(TAG, "Cannot allocate telemetry JSON");
        api_unlock();
        return;
    }

    const bool ok =
            add_measurements(root, sample) &&
            add_overall_level(root, sample) &&
            json_add_number(root, "rssi", net_rssi()) &&
            add_battery_state(root, &battery);

    if (!ok) {
        ESP_LOGE(TAG, "Cannot build telemetry JSON");
        cJSON_Delete(root);
        api_unlock();
        return;
    }

    if (!mqtt_publish_json(client, s_state_topic, root, true)) {
        ESP_LOGW(TAG, "Telemetry enqueue failed");
    }

    api_unlock();
}
