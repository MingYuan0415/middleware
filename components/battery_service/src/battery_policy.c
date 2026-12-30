#include "battery_policy.h"

#define LOW_PERCENT 20
#define CRITICAL_PERCENT 5
#define RECOVERY_MARGIN 5

battery_preferences_t battery_policy_defaults(void)
{
    return (battery_preferences_t)
    {
        .automatic = true,
        .threshold = LOW_PERCENT,
        .low_alert = true,
        .track_apps = true,
    };
}

static bool _policy_valid(const battery_preferences_t *prefs)
{
    return prefs && (prefs->threshold == 10 || prefs->threshold == 15 ||
                     prefs->threshold == 20 || prefs->threshold == 30);
}

void battery_policy_init(battery_policy_t *state, const battery_preferences_t *prefs)
{
    *state = (battery_policy_t)
    {
        .prefs = _policy_valid(prefs) ? *prefs : battery_policy_defaults()
    };
}

static bool _policy_supplied(battery_observation_t sample)
{
    return sample.valid && !sample.discharging && (sample.charging || sample.full);
}

static bool _policy_draining(battery_observation_t sample)
{
    return sample.valid && !_policy_supplied(sample) && (sample.discharging || !sample.external);
}

bool battery_policy_configure(battery_policy_t *state, const battery_preferences_t *prefs,
                              bool manual_off)
{
    if (!_policy_valid(prefs))
    {
        return false;
    }
    if (prefs->automatic != state->prefs.automatic || prefs->threshold != state->prefs.threshold)
    {
        state->enter_count = 0;
        state->leave_count = 0;
        state->suppressed = false;
        state->automatic_active = false;
    }
    if (manual_off && !prefs->manual)
    {
        state->suppressed = prefs->automatic &&
                            (state->automatic_active ||
                             (_policy_draining(state->last) && state->last.percent <= prefs->threshold));
        state->automatic_active = false;
        state->enter_count = 0;
    }
    if ((!prefs->low_alert && (state->pending == BATTERY_ALERT_LOW ||
                               state->pending == BATTERY_ALERT_CRITICAL)) ||
            (!prefs->full_alert && state->pending == BATTERY_ALERT_FULL))
    {
        state->pending = BATTERY_ALERT_NONE;
    }
    state->prefs = *prefs;
    return true;
}

static bool _policy_confirm(uint8_t *count, bool match)
{
    if (!match)
    {
        *count = 0;
    }
    else if (*count < 2)
    {
        ++*count;
    }
    return *count == 2;
}

void battery_policy_sample(battery_policy_t *state, battery_observation_t sample)
{
    if (sample.valid && sample.percent == -1)
    {
        battery_policy_init(state, &state->prefs);
        return;
    }
    sample.valid = sample.valid && sample.percent >= 0 && sample.percent <= 100;
    const bool supplied = _policy_supplied(sample);
    const bool draining = _policy_draining(sample);
    const bool low = draining && sample.percent <= LOW_PERCENT;
    const bool critical = draining && sample.percent <= CRITICAL_PERCENT;
    const bool full = supplied && sample.full;
    const battery_preferences_t *prefs = &state->prefs;
    if (_policy_confirm(&state->enter_count, draining && sample.percent <= prefs->threshold &&
                        prefs->automatic && !state->suppressed))
    {
        state->automatic_active = true;
    }
    if (_policy_confirm(&state->leave_count, supplied ||
                        (sample.valid && sample.percent >= prefs->threshold + RECOVERY_MARGIN)))
    {
        state->automatic_active = false;
        state->suppressed = false;
    }

    /* Rearm independently of the configurable saver threshold. A single
     * noisy reading must not rearm a reminder already shown this cycle. */
    const battery_observation_t *last = &state->last;
    if (sample.valid && last->valid &&
            (supplied || sample.percent >= LOW_PERCENT + RECOVERY_MARGIN) &&
            (_policy_supplied(*last) || last->percent >= LOW_PERCENT + RECOVERY_MARGIN))
    {
        state->low_sent = false;
        state->critical_sent = false;
    }
    if (supplied && !full)
    {
        state->charge_seen = true;
    }
    else if (draining)
    {
        state->charge_seen = false;
    }
    const bool low_ready = _policy_confirm(&state->low_count, low);
    const bool critical_ready = _policy_confirm(&state->critical_count, critical);
    const bool full_ready = _policy_confirm(&state->full_count, full);
    state->last = sample;
    state->condition = critical ? BATTERY_ALERT_CRITICAL : low ? BATTERY_ALERT_LOW :
                       full ? BATTERY_ALERT_FULL : BATTERY_ALERT_NONE;
    state->pending = BATTERY_ALERT_NONE;
    if (prefs->low_alert && critical_ready && !state->critical_sent)
    {
        state->pending = BATTERY_ALERT_CRITICAL;
    }
    else if (prefs->low_alert && !critical && low_ready && !state->low_sent)
    {
        state->pending = BATTERY_ALERT_LOW;
    }
    else if (prefs->full_alert && full_ready && state->charge_seen)
    {
        state->pending = BATTERY_ALERT_FULL;
    }
}

bool battery_policy_active(const battery_policy_t *state)
{
    return state->prefs.manual || state->automatic_active;
}

void battery_policy_ack(battery_policy_t *state, battery_alert_t alert)
{
    if (alert != state->pending)
    {
        return;
    }
    if (alert == BATTERY_ALERT_FULL)
    {
        state->charge_seen = false;
    }
    if (alert == BATTERY_ALERT_CRITICAL || alert == BATTERY_ALERT_LOW)
    {
        state->low_sent = true;
        state->critical_sent |= alert == BATTERY_ALERT_CRITICAL;
    }
    state->pending = BATTERY_ALERT_NONE;
}
