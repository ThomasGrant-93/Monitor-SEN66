// Boot validation policy: which checks gate the acceptance of a new image.
//
// Pure: no ESP-IDF, no LVGL. fw_boot.c supplies the observed results and acts
// on the verdict; the decision of what counts as "good enough to keep this
// firmware" is here, where it can be tested.
//
// The split is deliberate and is the whole point of the module:
//
//   Mandatory: the firmware cannot function without them. A failure means the
//   image must not be marked valid, and the bootloader will take the device
//   back to the firmware that was working.
//
//   Optional: real hardware and services that legitimately come and go. A
//   missing SEN66, an unreachable MQTT broker, an absent RTC or a Wi-Fi
//   network that is down must never send a good image back.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Components, in the order the startup sequence touches them.
typedef enum {
    // Mandatory
    BOOT_COMPONENT_NVS = 0,     // non-volatile storage usable
    BOOT_COMPONENT_SETTINGS,    // settings loaded (or defaults available)
    BOOT_COMPONENT_DISPLAY,     // panel and LVGL port up
    BOOT_COMPONENT_UI,          // UI built and the 1 Hz timer running
    BOOT_COMPONENT_UI_TICK,     // that timer has actually fired (the UI lives)
    BOOT_COMPONENT_SERVICES,    // web server, sensor task and queues started

    // Optional
    BOOT_COMPONENT_RTC,
    BOOT_COMPONENT_PMU,
    BOOT_COMPONENT_AUDIO,
    BOOT_COMPONENT_MIC,
    BOOT_COMPONENT_SENSOR,      // SEN66 may be disconnected
    BOOT_COMPONENT_MQTT,        // the broker may be down
    BOOT_COMPONENT_NETWORK,     // Wi-Fi may be out of range

    BOOT_COMPONENT_COUNT
} boot_component_t;

const char *boot_component_key(boot_component_t component);
const char *boot_component_text(boot_component_t component);
bool boot_component_is_mandatory(boot_component_t component);

// Result of a single component, as observed during startup.
typedef enum {
    BOOT_RESULT_PENDING = 0, // not attempted yet
    BOOT_RESULT_PASSED,
    BOOT_RESULT_FAILED
} boot_result_t;

// The confirmation window. Reaching the end of it without a verdict does NOT
// change the running firmware: it simply leaves the image pending, so that the
// next reset rolls back instead of repeatedly booting something broken.
#define BOOT_CONFIRM_DEADLINE_MS 20000U

typedef struct {
    boot_result_t results[BOOT_COMPONENT_COUNT];
    uint32_t elapsed_ms; // since the start of app_main
} boot_state_t;

typedef enum {
    BOOT_VERDICT_CONFIRM = 0, // every mandatory component passed
    BOOT_VERDICT_WAIT,        // still inside the deadline, nothing broken
    BOOT_VERDICT_FAILED,      // a mandatory component failed
    BOOT_VERDICT_EXPIRED      // the deadline passed with checks still pending
} boot_verdict_t;

const char *boot_verdict_key(boot_verdict_t verdict);
const char *boot_verdict_text(boot_verdict_t verdict);

void boot_state_init(boot_state_t *state);

// Record an observation. Optional components are recorded too, for the boot
// log and the diagnostics, but they cannot change the verdict.
void boot_state_set(boot_state_t *state, boot_component_t component,
                    boot_result_t result);

// The decision. `first_bad` (optional) receives the first mandatory component
// that is not PASSED, which is what the log and the diagnostics should name.
boot_verdict_t boot_policy_evaluate(const boot_state_t *state,
                                    boot_component_t *first_bad);

// True when the verdict means the image must stay pending.
bool boot_verdict_needs_rollback(boot_verdict_t verdict);
