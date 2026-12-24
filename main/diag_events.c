#include "diag_events.h"

#include <stdio.h>
#include <string.h>

const char *diag_cat_key(diag_cat_t cat) {
    switch (cat) {
    case DIAG_CAT_SYSTEM:  return "system";
    case DIAG_CAT_OTA:     return "ota";
    case DIAG_CAT_SENSOR:  return "sensor";
    case DIAG_CAT_NETWORK: return "network";
    case DIAG_CAT_BROKER:  return "broker";
    case DIAG_CAT_DISPLAY: return "display";
    case DIAG_CAT_AUDIO:   return "audio";
    default:               return "unknown";
    }
}

const char *diag_sev_key(diag_sev_t sev) {
    switch (sev) {
    case DIAG_SEV_INFO:    return "info";
    case DIAG_SEV_WARNING: return "warning";
    case DIAG_SEV_ERROR:   return "error";
    default:               return "unknown";
    }
}

const char *diag_code_key(diag_code_t code) {
    switch (code) {
    case DIAG_CODE_NONE:           return "none";
    case DIAG_CODE_BOOT:           return "boot";
    case DIAG_CODE_ROLLBACK:       return "rollback";
    case DIAG_CODE_BOOT_CONFIRMED: return "boot_confirmed";
    case DIAG_CODE_BOOT_FAILED:    return "boot_failed";
    case DIAG_CODE_BOOT_EXPIRED:   return "boot_expired";
    case DIAG_CODE_OTA_START:      return "ota_start";
    case DIAG_CODE_OTA_SUCCESS:    return "ota_success";
    case DIAG_CODE_OTA_FAILED:     return "ota_failed";
    case DIAG_CODE_OTA_CANCELED:   return "ota_canceled";
    case DIAG_CODE_SENSOR_LOST:    return "sensor_lost";
    case DIAG_CODE_SENSOR_FOUND:   return "sensor_found";
    case DIAG_CODE_NET_UP:         return "network_up";
    case DIAG_CODE_NET_DOWN:       return "network_down";
    case DIAG_CODE_NET_PORTAL:     return "network_portal";
    case DIAG_CODE_MQTT_UP:        return "mqtt_up";
    case DIAG_CODE_MQTT_DOWN:      return "mqtt_down";
    case DIAG_CODE_INIT_SENSOR:    return "init_sensor";
    case DIAG_CODE_INIT_NETWORK:   return "init_network";
    case DIAG_CODE_INIT_DISPLAY:   return "init_display";
    case DIAG_CODE_INIT_AUDIO:     return "init_audio";
    case DIAG_CODE_INIT_MIC:       return "init_mic";
    case DIAG_CODE_INIT_RTC:       return "init_rtc";
    case DIAG_CODE_INIT_PMU:       return "init_pmu";
    case DIAG_CODE_INIT_FAILED:    return "init_failed";
    default:                       return "unknown";
    }
}

diag_cat_t diag_code_cat(diag_code_t code) {
    switch (code) {
    case DIAG_CODE_BOOT:
    case DIAG_CODE_ROLLBACK:
    case DIAG_CODE_BOOT_CONFIRMED:
    case DIAG_CODE_BOOT_FAILED:
    case DIAG_CODE_BOOT_EXPIRED:
    case DIAG_CODE_INIT_RTC:
    case DIAG_CODE_INIT_PMU:
        return DIAG_CAT_SYSTEM;

    case DIAG_CODE_OTA_START:
    case DIAG_CODE_OTA_SUCCESS:
    case DIAG_CODE_OTA_FAILED:
    case DIAG_CODE_OTA_CANCELED:
        return DIAG_CAT_OTA;

    case DIAG_CODE_SENSOR_LOST:
    case DIAG_CODE_SENSOR_FOUND:
    case DIAG_CODE_INIT_SENSOR:
        return DIAG_CAT_SENSOR;

    case DIAG_CODE_NET_UP:
    case DIAG_CODE_NET_DOWN:
    case DIAG_CODE_NET_PORTAL:
    case DIAG_CODE_INIT_NETWORK:
        return DIAG_CAT_NETWORK;

    case DIAG_CODE_MQTT_UP:
    case DIAG_CODE_MQTT_DOWN:
        return DIAG_CAT_BROKER;

    case DIAG_CODE_INIT_DISPLAY:
        return DIAG_CAT_DISPLAY;

    case DIAG_CODE_INIT_AUDIO:
    case DIAG_CODE_INIT_MIC:
        return DIAG_CAT_AUDIO;

    default:
        return DIAG_CAT_SYSTEM;
    }
}

diag_sev_t diag_code_default_severity(diag_code_t code) {
    switch (code) {
    case DIAG_CODE_ROLLBACK:
    case DIAG_CODE_BOOT_FAILED:
    case DIAG_CODE_BOOT_EXPIRED:
    case DIAG_CODE_OTA_FAILED:
    case DIAG_CODE_SENSOR_LOST:
    case DIAG_CODE_MQTT_DOWN:
    case DIAG_CODE_INIT_SENSOR:
    case DIAG_CODE_INIT_NETWORK:
    case DIAG_CODE_INIT_DISPLAY:
    case DIAG_CODE_INIT_FAILED:
        return DIAG_SEV_ERROR;

    case DIAG_CODE_OTA_CANCELED:
    case DIAG_CODE_NET_DOWN:
    case DIAG_CODE_NET_PORTAL:
    case DIAG_CODE_INIT_AUDIO:
    case DIAG_CODE_INIT_MIC:
    case DIAG_CODE_INIT_RTC:
    case DIAG_CODE_INIT_PMU:
        return DIAG_SEV_WARNING;

    case DIAG_CODE_BOOT:
    case DIAG_CODE_BOOT_CONFIRMED:
    case DIAG_CODE_OTA_START:
    case DIAG_CODE_OTA_SUCCESS:
    case DIAG_CODE_SENSOR_FOUND:
    case DIAG_CODE_NET_UP:
    case DIAG_CODE_MQTT_UP:
    default:
        return DIAG_SEV_INFO;
    }
}

void diag_events_init(diag_events_t *ev) {
    diag_events_clear(ev);
}

void diag_events_clear(diag_events_t *ev) {
    if (ev == NULL) {
        return;
    }

    memset(ev, 0, sizeof(*ev));
}

void diag_events_push(diag_events_t *ev, diag_code_t code, diag_sev_t severity,
                      bool have_err, int32_t err, uint32_t uptime_ms) {
    if (ev == NULL) {
        return;
    }

    diag_event_t *slot = &ev->items[ev->next];

    slot->uptime_ms = uptime_ms;
    slot->code = (uint8_t) code;
    slot->severity = (uint8_t) severity;
    slot->category = (uint8_t) diag_code_cat(code);
    slot->have_err = have_err;
    slot->err = err;

    ev->next = (ev->next + 1U) % DIAG_EVENTS_CAPACITY;

    if (ev->count < DIAG_EVENTS_CAPACITY) {
        ev->count++;
    }
}

uint32_t diag_events_count(const diag_events_t *ev) {
    return ev == NULL ? 0U : ev->count;
}

uint32_t diag_events_capacity(void) {
    return DIAG_EVENTS_CAPACITY;
}

const diag_event_t *diag_events_at(const diag_events_t *ev, uint32_t index) {
    if (ev == NULL || index >= ev->count) {
        return NULL;
    }

    // The oldest stored event is `count` places behind the write cursor,
    // whether the ring has wrapped or not. With capacity C and count <= C:
    //   oldest = (next + C - count) % C
    // which for a partially filled ring (next == count) is index 0.
    const uint32_t oldest =
            (ev->next + DIAG_EVENTS_CAPACITY - ev->count) % DIAG_EVENTS_CAPACITY;

    return &ev->items[(oldest + index) % DIAG_EVENTS_CAPACITY];
}

// Append `text` if it fits with room for a terminator. Returns the bytes
// written, or 0 when it did not fit.
static size_t append(char *buf, size_t cap, size_t used, const char *text) {
    const size_t n = strlen(text);

    if (used + n + 1U > cap) {
        return 0U;
    }

    memcpy(buf + used, text, n);
    buf[used + n] = '\0';

    return n;
}

size_t diag_events_format_entry(const diag_event_t *e, char *buf, size_t len) {
    if (e == NULL || buf == NULL || len == 0U) {
        return 0U;
    }

    const int wrote =
            e->have_err
                    ? snprintf(buf, len,
                               "{\"t\":%lu,\"cat\":\"%s\",\"code\":\"%s\","
                               "\"sev\":\"%s\",\"err\":%ld}",
                               (unsigned long) e->uptime_ms,
                               diag_cat_key((diag_cat_t) e->category),
                               diag_code_key((diag_code_t) e->code),
                               diag_sev_key((diag_sev_t) e->severity),
                               (long) e->err)
                    : snprintf(buf, len,
                               "{\"t\":%lu,\"cat\":\"%s\",\"code\":\"%s\","
                               "\"sev\":\"%s\",\"err\":null}",
                               (unsigned long) e->uptime_ms,
                               diag_cat_key((diag_cat_t) e->category),
                               diag_code_key((diag_code_t) e->code),
                               diag_sev_key((diag_sev_t) e->severity));

    if (wrote <= 0 || (size_t) wrote >= len) {
        return 0U;
    }

    return (size_t) wrote;
}

size_t diag_events_format_json(const diag_events_t *ev, char *buf, size_t len) {
    if (buf == NULL || len == 0U) {
        return 0U;
    }

    buf[0] = '\0';

    if (append(buf, len, 0U, "[") == 0U) {
        return 0U;
    }

    size_t used = 1U;

    const uint32_t count = diag_events_count(ev);

    for (uint32_t i = 0U; i < count; i++) {
        const diag_event_t *e = diag_events_at(ev, i);

        if (e == NULL) {
            break;
        }

        char entry[DIAG_EVENT_ENTRY_MAX];

        if (diag_events_format_entry(e, entry, sizeof(entry)) == 0U) {
            break;
        }

        // The comma belongs to the array, not to the entry.
        if (i > 0U) {
            if (append(buf, len, used, ",") == 0U) {
                break;
            }
            used += 1U;
        }

        const size_t n = append(buf, len, used, entry);
        if (n == 0U) {
            break;
        }

        used += n;
    }

    // The array must still be closed when an entry did not fit: drop the last
    // byte written and put the closer there instead.
    if (append(buf, len, used, "]") == 0U) {
        if (used > 1U) {
            buf[used - 1U] = ']';
        }
        return used;
    }

    return used + 1U;
}
