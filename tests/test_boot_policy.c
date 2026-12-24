/*
 * Host tests for the boot validation policy (main/boot_policy.c).
 *
 * This is the rule that decides whether a freshly installed image gets kept:
 * fw_boot.c reports what actually happened during startup, and the decision
 * lives here so it can be tested without a board.
 *
 * The two things that matter and are easy to get wrong:
 *
 *   * a missing SEN66, broker or Wi-Fi must NOT send a working image back,
 *   * anything that did not finish in time stays PENDING, it does not get
 *     confirmed by default.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "boot_policy.h"

static int s_failures;
static int s_checks;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        s_checks++;                                                           \
        if (!(cond)) {                                                        \
            s_failures++;                                                     \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

// A startup where every component reported, all of them fine.
static boot_state_t healthy(void) {
    boot_state_t st;
    boot_state_init(&st);

    for (int i = 0; i < BOOT_COMPONENT_COUNT; i++) {
        boot_state_set(&st, (boot_component_t) i, BOOT_RESULT_PASSED);
    }

    return st;
}

static void test_mandatory_split(void) {
    printf("policy: which components decide\n");

    const boot_component_t mandatory[] = {
        BOOT_COMPONENT_NVS,   BOOT_COMPONENT_SETTINGS, BOOT_COMPONENT_DISPLAY,
        BOOT_COMPONENT_UI,    BOOT_COMPONENT_UI_TICK,  BOOT_COMPONENT_SERVICES};
    const boot_component_t optional[] = {
        BOOT_COMPONENT_RTC,    BOOT_COMPONENT_PMU,     BOOT_COMPONENT_AUDIO,
        BOOT_COMPONENT_MIC,    BOOT_COMPONENT_SENSOR,  BOOT_COMPONENT_MQTT,
        BOOT_COMPONENT_NETWORK};

    for (size_t i = 0U; i < sizeof(mandatory) / sizeof(mandatory[0]); i++) {
        CHECK(boot_component_is_mandatory(mandatory[i]), "%s is mandatory",
              boot_component_key(mandatory[i]));
    }

    for (size_t i = 0U; i < sizeof(optional) / sizeof(optional[0]); i++) {
        CHECK(!boot_component_is_mandatory(optional[i]), "%s is optional",
              boot_component_key(optional[i]));
    }

    CHECK(BOOT_COMPONENT_COUNT == 13, "six mandatory and seven optional");
    CHECK(sizeof(mandatory) / sizeof(mandatory[0]) == 6U, "six mandatory");
    CHECK(sizeof(optional) / sizeof(optional[0]) == 7U, "seven optional");
}

static void test_healthy_start(void) {
    printf("policy: a startup that went well\n");

    boot_state_t st = healthy();
    boot_component_t bad = BOOT_COMPONENT_COUNT;

    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_CONFIRM, "confirm");
    CHECK(bad == BOOT_COMPONENT_COUNT, "nothing is named as bad");
    CHECK(!boot_verdict_needs_rollback(BOOT_VERDICT_CONFIRM), "no rollback");

    // An optional component that failed does not change any of that.
    boot_state_set(&st, BOOT_COMPONENT_MQTT, BOOT_RESULT_FAILED);
    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_CONFIRM,
          "a broker that is down does not send the image back");
    CHECK(bad == BOOT_COMPONENT_COUNT, "and is not named");

    boot_state_set(&st, BOOT_COMPONENT_NETWORK, BOOT_RESULT_FAILED);
    boot_state_set(&st, BOOT_COMPONENT_SENSOR, BOOT_RESULT_FAILED);
    boot_state_set(&st, BOOT_COMPONENT_AUDIO, BOOT_RESULT_FAILED);
    boot_state_set(&st, BOOT_COMPONENT_RTC, BOOT_RESULT_FAILED);
    boot_state_set(&st, BOOT_COMPONENT_PMU, BOOT_RESULT_FAILED);
    boot_state_set(&st, BOOT_COMPONENT_MIC, BOOT_RESULT_FAILED);
    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_CONFIRM,
          "no optional component can decide");

    // An optional component that never reported is equally irrelevant.
    boot_state_t st2 = healthy();
    boot_state_set(&st2, BOOT_COMPONENT_MQTT, BOOT_RESULT_PENDING);
    boot_state_set(&st2, BOOT_COMPONENT_MIC, BOOT_RESULT_PENDING);
    CHECK(boot_policy_evaluate(&st2, &bad) == BOOT_VERDICT_CONFIRM,
          "an optional component that did not report does not block");
}

static void test_mandatory_failures(void) {
    printf("policy: a mandatory component that failed\n");

    const boot_component_t mandatory[] = {
        BOOT_COMPONENT_NVS,   BOOT_COMPONENT_SETTINGS, BOOT_COMPONENT_DISPLAY,
        BOOT_COMPONENT_UI,    BOOT_COMPONENT_UI_TICK,  BOOT_COMPONENT_SERVICES};

    for (size_t i = 0U; i < sizeof(mandatory) / sizeof(mandatory[0]); i++) {
        boot_state_t st = healthy();
        boot_component_t bad = BOOT_COMPONENT_COUNT;

        boot_state_set(&st, mandatory[i], BOOT_RESULT_FAILED);

        CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_FAILED,
              "%s failed, so the image must not be kept",
              boot_component_key(mandatory[i]));
        CHECK(bad == mandatory[i], "%s is named as the reason",
              boot_component_key(mandatory[i]));
        CHECK(boot_verdict_needs_rollback(BOOT_VERDICT_FAILED),
              "and that is a rollback");
    }
}

static void test_deadline(void) {
    printf("policy: the confirmation window\n");

    // Still starting up: wait, do not confirm and do not roll back.
    boot_state_t st;
    boot_state_init(&st);
    boot_state_set(&st, BOOT_COMPONENT_NVS, BOOT_RESULT_PASSED);
    boot_state_set(&st, BOOT_COMPONENT_SETTINGS, BOOT_RESULT_PASSED);
    boot_state_set(&st, BOOT_COMPONENT_DISPLAY, BOOT_RESULT_PASSED);
    st.elapsed_ms = 0U;

    boot_component_t bad = BOOT_COMPONENT_COUNT;
    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_WAIT, "wait");
    CHECK(bad == BOOT_COMPONENT_UI, "the first thing still pending is named");
    CHECK(!boot_verdict_needs_rollback(BOOT_VERDICT_WAIT),
          "waiting is not a rollback");

    // One millisecond short of the deadline is still waiting.
    st.elapsed_ms = BOOT_CONFIRM_DEADLINE_MS - 1U;
    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_WAIT, "still waiting");

    // At the deadline it expires, and the image stays pending on purpose: it
    // is not confirmed just because nothing was detected as broken.
    st.elapsed_ms = BOOT_CONFIRM_DEADLINE_MS;
    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_EXPIRED, "expired");
    CHECK(boot_verdict_needs_rollback(BOOT_VERDICT_EXPIRED),
          "expiring leaves the image to be rolled back");

    // A failure is immediate: the deadline does not matter.
    st.elapsed_ms = 1U;
    boot_state_set(&st, BOOT_COMPONENT_UI, BOOT_RESULT_FAILED);
    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_FAILED,
          "a failure does not wait for the deadline");
    CHECK(bad == BOOT_COMPONENT_UI, "and names the component");
}

static void test_missing_results(void) {
    printf("policy: components that never reported\n");

    // Nothing reported at all (the shape of a firmware that panics early, or
    // of a build that forgot to report). Inside the window it waits...
    boot_state_t st;
    boot_state_init(&st);

    boot_component_t bad = BOOT_COMPONENT_COUNT;
    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_WAIT,
          "nothing reported, still inside the window");
    CHECK(bad == BOOT_COMPONENT_NVS, "the first pending one is named");

    // ...and outside it, it expires: never "confirmed by default".
    st.elapsed_ms = BOOT_CONFIRM_DEADLINE_MS;
    CHECK(boot_policy_evaluate(&st, &bad) == BOOT_VERDICT_EXPIRED,
          "nothing reported, out of time");

    // Defensive.
    CHECK(boot_policy_evaluate(NULL, NULL) == BOOT_VERDICT_FAILED,
          "no state at all");
}

static void test_texts(void) {
    printf("policy: keys and sentences\n");

    for (int i = 0; i < BOOT_COMPONENT_COUNT; i++) {
        CHECK(boot_component_key((boot_component_t) i)[0] != '\0',
              "component %d key", i);
        CHECK(boot_component_text((boot_component_t) i)[0] != '\0',
              "component %d text", i);
    }

    for (int i = 0; i <= BOOT_VERDICT_EXPIRED; i++) {
        CHECK(boot_verdict_key((boot_verdict_t) i)[0] != '\0', "verdict %d key",
              i);
        CHECK(boot_verdict_text((boot_verdict_t) i)[0] != '\0',
              "verdict %d text", i);
    }

    CHECK(strcmp(boot_component_key(BOOT_COMPONENT_UI_TICK), "ui_tick") == 0,
          "the UI tick keeps its key: it is what the log and the panel show");
    CHECK(!boot_component_is_mandatory((boot_component_t) 99),
          "an unknown component is not mandatory");
    CHECK(strcmp(boot_component_key((boot_component_t) 99), "unknown") == 0,
          "and does not have a made-up name");
}

int main(void) {
    printf("boot_policy tests\n");

    test_mandatory_split();
    test_healthy_start();
    test_mandatory_failures();
    test_deadline();
    test_missing_results();
    test_texts();

    printf("%d checks, %d failures\n", s_checks, s_failures);

    return s_failures == 0 ? 0 : 1;
}
