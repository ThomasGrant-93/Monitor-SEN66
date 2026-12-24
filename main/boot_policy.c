#include "boot_policy.h"

#include <string.h>

const char *boot_component_key(boot_component_t component) {
    switch (component) {
    case BOOT_COMPONENT_NVS:      return "nvs";
    case BOOT_COMPONENT_SETTINGS: return "settings";
    case BOOT_COMPONENT_DISPLAY:  return "display";
    case BOOT_COMPONENT_UI:       return "ui";
    case BOOT_COMPONENT_UI_TICK:  return "ui_tick";
    case BOOT_COMPONENT_SERVICES: return "services";
    case BOOT_COMPONENT_RTC:      return "rtc";
    case BOOT_COMPONENT_PMU:      return "pmu";
    case BOOT_COMPONENT_AUDIO:    return "audio";
    case BOOT_COMPONENT_MIC:      return "mic";
    case BOOT_COMPONENT_SENSOR:   return "sensor";
    case BOOT_COMPONENT_MQTT:     return "mqtt";
    case BOOT_COMPONENT_NETWORK:  return "network";
    default:                      return "unknown";
    }
}

const char *boot_component_text(boot_component_t component) {
    switch (component) {
    case BOOT_COMPONENT_NVS:
        return "settings storage";
    case BOOT_COMPONENT_SETTINGS:
        return "configuration";
    case BOOT_COMPONENT_DISPLAY:
        return "display";
    case BOOT_COMPONENT_UI:
        return "user interface";
    case BOOT_COMPONENT_UI_TICK:
        return "user interface timer";
    case BOOT_COMPONENT_SERVICES:
        return "application services";
    case BOOT_COMPONENT_RTC:
        return "real-time clock";
    case BOOT_COMPONENT_PMU:
        return "power management";
    case BOOT_COMPONENT_AUDIO:
        return "audio output";
    case BOOT_COMPONENT_MIC:
        return "microphone";
    case BOOT_COMPONENT_SENSOR:
        return "air sensor";
    case BOOT_COMPONENT_MQTT:
        return "MQTT broker";
    case BOOT_COMPONENT_NETWORK:
        return "network connection";
    default:
        return "unknown component";
    }
}

bool boot_component_is_mandatory(boot_component_t component) {
    switch (component) {
    case BOOT_COMPONENT_NVS:
    case BOOT_COMPONENT_SETTINGS:
    case BOOT_COMPONENT_DISPLAY:
    case BOOT_COMPONENT_UI:
    case BOOT_COMPONENT_UI_TICK:
    case BOOT_COMPONENT_SERVICES:
        return true;

    case BOOT_COMPONENT_RTC:
    case BOOT_COMPONENT_PMU:
    case BOOT_COMPONENT_AUDIO:
    case BOOT_COMPONENT_MIC:
    case BOOT_COMPONENT_SENSOR:
    case BOOT_COMPONENT_MQTT:
    case BOOT_COMPONENT_NETWORK:
        return false;

    default:
        return false;
    }
}

const char *boot_verdict_key(boot_verdict_t verdict) {
    switch (verdict) {
    case BOOT_VERDICT_CONFIRM: return "confirmed";
    case BOOT_VERDICT_WAIT:    return "waiting";
    case BOOT_VERDICT_FAILED:  return "failed";
    case BOOT_VERDICT_EXPIRED: return "expired";
    default:                   return "unknown";
    }
}

const char *boot_verdict_text(boot_verdict_t verdict) {
    switch (verdict) {
    case BOOT_VERDICT_CONFIRM:
        return "all mandatory checks passed";
    case BOOT_VERDICT_WAIT:
        return "still starting up";
    case BOOT_VERDICT_FAILED:
        return "a mandatory component failed";
    case BOOT_VERDICT_EXPIRED:
        return "startup did not complete inside the confirmation window";
    default:
        return "unknown verdict";
    }
}

void boot_state_init(boot_state_t *state) {
    if (state == NULL) {
        return;
    }

    memset(state, 0, sizeof(*state));

    for (int i = 0; i < BOOT_COMPONENT_COUNT; i++) {
        state->results[i] = BOOT_RESULT_PENDING;
    }
}

void boot_state_set(boot_state_t *state, boot_component_t component,
                    boot_result_t result) {
    if (state == NULL || component < 0 || component >= BOOT_COMPONENT_COUNT) {
        return;
    }

    state->results[component] = result;
}

boot_verdict_t boot_policy_evaluate(const boot_state_t *state,
                                   boot_component_t *first_bad) {
    if (first_bad != NULL) {
        *first_bad = BOOT_COMPONENT_COUNT;
    }

    if (state == NULL) {
        return BOOT_VERDICT_FAILED;
    }

    bool pending = false;

    for (int i = 0; i < BOOT_COMPONENT_COUNT; i++) {
        const boot_component_t component = (boot_component_t) i;

        // Optional components are observed, never decisive.
        if (!boot_component_is_mandatory(component)) {
            continue;
        }

        if (state->results[i] == BOOT_RESULT_FAILED) {
            if (first_bad != NULL) {
                *first_bad = component;
            }
            return BOOT_VERDICT_FAILED;
        }

        if (state->results[i] == BOOT_RESULT_PENDING) {
            if (first_bad != NULL && *first_bad == BOOT_COMPONENT_COUNT) {
                *first_bad = component;
            }
            pending = true;
        }
    }

    if (!pending) {
        return BOOT_VERDICT_CONFIRM;
    }

    // Pending and out of time: the image stays unconfirmed on purpose. The
    // device keeps running this firmware until the next reset, and the
    // bootloader then rolls back to the previous one.
    if (state->elapsed_ms >= BOOT_CONFIRM_DEADLINE_MS) {
        return BOOT_VERDICT_EXPIRED;
    }

    return BOOT_VERDICT_WAIT;
}

bool boot_verdict_needs_rollback(boot_verdict_t verdict) {
    return verdict == BOOT_VERDICT_FAILED || verdict == BOOT_VERDICT_EXPIRED;
}
