#include "oled_care.h"

#include <string.h>

/*
 * The eight positions of the Balanced profile, in the order they are used. A
 * fixed sequence (rather than a random or a same-position repeat) is what makes
 * the behaviour deterministic: consecutive shifts never land on the same
 * position, and the host tests can assert the exact sequence.
 */
static const oled_care_offset_t s_positions[OLED_CARE_POSITION_COUNT] = {
    {  0,  0 },
    { +2,  0 },
    { +2, +2 },
    {  0, +2 },
    { -2, +2 },
    { -2,  0 },
    { -2, -2 },
    {  0, -2 },
};

static oled_care_config_t sane_config(const oled_care_config_t *cfg) {
    oled_care_config_t sane = (cfg != NULL) ? *cfg : oled_care_default_config();

    oled_care_config_sanitize(&sane);

    return sane;
}

// Park the UI at the origin and stop the schedule. Reported through the
// decision so the caller can undo a shift it has already applied.
static void park_at_origin(oled_care_t *oc, oled_care_decision_t *decision) {
    oc->position = 0U;
    oc->since_shift_ms = 0U;

    if (oc->offset.x != 0 || oc->offset.y != 0) {
        oc->offset = s_positions[0];

        decision->offset_changed = true;
        decision->offset = oc->offset;
    }
}

// Attribute `elapsed_ms` to the state the module is currently in. Whole seconds
// are accumulated and the remainder is carried, so a long run does not drift by
// up to a second per update.
static void add_exposure(oled_care_t *oc, uint32_t elapsed_ms) {
    uint32_t seconds = elapsed_ms / 1000U;

    oc->partial_ms += elapsed_ms % 1000U;

    if (oc->partial_ms >= 1000U) {
        oc->partial_ms -= 1000U;
        seconds++;
    }

    switch (oc->state) {
        case OLED_CARE_STATE_DIMMED:
            oc->dimmed_s += seconds;
            break;

        case OLED_CARE_STATE_SLEEP:
            oc->sleep_s += seconds;
            break;

        default:
            oc->active_s += seconds;
            break;
    }
}

oled_care_config_t oled_care_default_config(void) {
    const oled_care_config_t cfg = {
        .enabled = true,
        .shift_interval_s = OLED_CARE_SHIFT_INTERVAL_DEFAULT_S,
        .dim_percent = OLED_CARE_DIM_PERCENT_DEFAULT,
        .active_brightness = OLED_CARE_BRIGHTNESS_DEFAULT,
    };

    return cfg;
}

void oled_care_config_sanitize(oled_care_config_t *cfg) {
    if (cfg == NULL) {
        return;
    }

    // Zero is "unset", not "shift every tick" / "dim to nothing".
    if (cfg->shift_interval_s == 0U) {
        cfg->shift_interval_s = OLED_CARE_SHIFT_INTERVAL_DEFAULT_S;
    }

    if (cfg->shift_interval_s < OLED_CARE_SHIFT_INTERVAL_MIN_S) {
        cfg->shift_interval_s = OLED_CARE_SHIFT_INTERVAL_MIN_S;
    }

    if (cfg->shift_interval_s > OLED_CARE_SHIFT_INTERVAL_MAX_S) {
        cfg->shift_interval_s = OLED_CARE_SHIFT_INTERVAL_MAX_S;
    }

    if (cfg->dim_percent == 0U) {
        cfg->dim_percent = OLED_CARE_DIM_PERCENT_DEFAULT;
    }

    if (cfg->dim_percent > OLED_CARE_DIM_PERCENT_MAX) {
        cfg->dim_percent = OLED_CARE_DIM_PERCENT_MAX;
    }

    if (cfg->active_brightness < OLED_CARE_BRIGHTNESS_MIN) {
        cfg->active_brightness = OLED_CARE_BRIGHTNESS_MIN;
    }
}

uint8_t oled_care_dim_brightness(const oled_care_config_t *cfg) {
    const oled_care_config_t sane = sane_config(cfg);

    // Round half up, then never go below one step and never above what the user
    // configured: a brightness of 4 dimmed to 25 % is 1, not 0 and not 25.
    uint32_t value =
            (((uint32_t) sane.active_brightness * sane.dim_percent) + 50U) / 100U;

    if (value < OLED_CARE_BRIGHTNESS_MIN) {
        value = OLED_CARE_BRIGHTNESS_MIN;
    }

    if (value > sane.active_brightness) {
        value = sane.active_brightness;
    }

    return (uint8_t) value;
}

uint8_t oled_care_effective_brightness(const oled_care_config_t *cfg,
                                       oled_care_state_t state) {
    const oled_care_config_t sane = sane_config(cfg);

    switch (state) {
        case OLED_CARE_STATE_DIMMED:
            // The switch covers dimming too: with care off, an idle panel is
            // left at the brightness the user configured until it sleeps.
            return sane.enabled ? oled_care_dim_brightness(&sane)
                                : sane.active_brightness;

        case OLED_CARE_STATE_SLEEP:
            // The panel is off. ui.c owns that sequence; this is the value the
            // statistics report.
            return 0U;

        default:
            return sane.active_brightness;
    }
}

void oled_care_init(oled_care_t *oc, const oled_care_config_t *cfg,
                    uint32_t now_ms) {
    if (oc == NULL) {
        return;
    }

    memset(oc, 0, sizeof(*oc));

    oc->cfg = sane_config(cfg);
    oc->state = OLED_CARE_STATE_ACTIVE;
    oc->offset = s_positions[0];
    oc->position = 0U;
    oc->last_ms = now_ms;
    oc->effective_brightness =
            oled_care_effective_brightness(&oc->cfg, OLED_CARE_STATE_ACTIVE);
    oc->configured = true;
}

void oled_care_set_config(oled_care_t *oc, const oled_care_config_t *cfg) {
    if (oc == NULL) {
        return;
    }

    const uint16_t previous_interval = oc->cfg.shift_interval_s;

    oc->cfg = sane_config(cfg);

    if (oc->cfg.shift_interval_s != previous_interval) {
        // Restart the schedule, so shortening the interval cannot fire a shift
        // on the very next update.
        oc->since_shift_ms = 0U;
    }
}

void oled_care_update(oled_care_t *oc, oled_care_state_t state, uint32_t now_ms,
                      oled_care_decision_t *decision) {
    oled_care_decision_t local = {
        .offset_changed = false,
        .offset = { 0, 0 },
        .brightness_changed = false,
        .brightness = 0U,
    };

    if (oc != NULL) {
        if (!oc->configured) {
            oled_care_init(oc, NULL, now_ms);
        }

        if ((unsigned) state >= OLED_CARE_STATE_COUNT) {
            state = OLED_CARE_STATE_ACTIVE;
        }

        // The time since the previous update was spent in the state the module
        // is still in.
        const uint32_t elapsed_ms = now_ms - oc->last_ms;

        oc->last_ms = now_ms;

        add_exposure(oc, elapsed_ms);

        // True when the period covered by `elapsed_ms` was spent asleep. That
        // time belongs to no shift: on the wake update the whole sleep period
        // would otherwise land in the schedule at once.
        const bool was_asleep = (oc->state == OLED_CARE_STATE_SLEEP);

        if (state != oc->state) {
            if (state == OLED_CARE_STATE_SLEEP) {
                oc->sleep_transitions++;

                // Stop shifting and go back to the origin. ui.c applies this
                // while drawing is frozen, so it costs no panel traffic.
                park_at_origin(oc, &local);
            } else if (was_asleep) {
                oc->wake_transitions++;

                // A fresh interval: time spent asleep never accumulates into a
                // burst of shifts when the panel comes back.
                park_at_origin(oc, &local);
            }

            oc->state = state;
        }

        const uint8_t target = oled_care_effective_brightness(&oc->cfg, state);

        if (target != oc->effective_brightness) {
            oc->effective_brightness = target;

            // The existing sleep sequence already turned the panel off: asking
            // for a brightness here would be a redundant command at best and an
            // unexpected wake at worst.
            if (state != OLED_CARE_STATE_SLEEP) {
                local.brightness_changed = true;
                local.brightness = target;
            }
        }

        if (!oc->cfg.enabled) {
            // Disabled: park the UI, so turning the feature off also undoes a
            // shift that is already on screen.
            park_at_origin(oc, &local);
        } else if (state != OLED_CARE_STATE_SLEEP) {
            const uint32_t interval_ms =
                    (uint32_t) oc->cfg.shift_interval_s * 1000U;

            if (!was_asleep) {
                oc->since_shift_ms += elapsed_ms;
            }

            // At most one shift per update, and the schedule restarts from
            // zero when it fires. A gap longer than the interval (a stalled
            // timer, a clock jump) therefore produces one shift and not a
            // burst of accumulated ones.
            if (oc->since_shift_ms >= interval_ms) {
                oc->since_shift_ms = 0U;
                oc->position = (oc->position + 1U) % OLED_CARE_POSITION_COUNT;
                oc->offset = s_positions[oc->position];
                oc->shifts++;

                local.offset_changed = true;
                local.offset = oc->offset;
            }
        }
    }

    if (decision != NULL) {
        *decision = local;
    }
}

void oled_care_get_stats(const oled_care_t *oc, oled_care_stats_t *out) {
    if (oc == NULL || out == NULL) {
        return;
    }

    out->active_s = oc->active_s;
    out->dimmed_s = oc->dimmed_s;
    out->sleep_s = oc->sleep_s;
    out->shifts = oc->shifts;
    out->sleep_transitions = oc->sleep_transitions;
    out->wake_transitions = oc->wake_transitions;
    out->offset = oc->offset;
    out->brightness = oc->effective_brightness;
}

void oled_care_note_applied_brightness(oled_care_t *oc, uint8_t level) {
    if (oc == NULL) {
        return;
    }

    oc->effective_brightness = level;
}

const oled_care_offset_t *oled_care_position(unsigned index) {
    if (index >= OLED_CARE_POSITION_COUNT) {
        return NULL;
    }

    return &s_positions[index];
}
