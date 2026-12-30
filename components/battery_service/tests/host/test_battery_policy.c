#include "battery_policy.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

static bool _test_same_prefs(battery_preferences_t a, battery_preferences_t b)
{
    return a.manual == b.manual && a.automatic == b.automatic &&
           a.threshold == b.threshold && a.low_alert == b.low_alert &&
           a.full_alert == b.full_alert && a.track_apps == b.track_apps;
}

static battery_observation_t _test_sample(bool valid, int percent, bool charging,
        bool discharging, bool full)
{
    battery_observation_t s = {valid, (int8_t)percent, charging, discharging, full, charging};
    return s;
}

static void _test_feed(battery_policy_t *p, battery_observation_t s, unsigned n)
{
    for (unsigned i = 0; i < n; ++i)
    {
        battery_policy_sample(p, s);
    }
}

static battery_policy_t _test_policy(uint8_t threshold, bool full_alert)
{
    battery_policy_t p;
    battery_preferences_t prefs = battery_policy_defaults();
    prefs.threshold = threshold;
    prefs.full_alert = full_alert;
    battery_policy_init(&p, &prefs);
    return p;
}

static void test_defaults_and_config(void)
{
    battery_preferences_t d = battery_policy_defaults();
    assert(!d.manual && d.automatic && d.threshold == 20);
    assert(d.low_alert && !d.full_alert && d.track_apps);

    battery_policy_t p;
    battery_policy_init(&p, NULL);
    assert(_test_same_prefs(p.prefs, d));
    battery_preferences_t bad = d;
    bad.threshold = 19;
    battery_policy_init(&p, &bad);
    assert(_test_same_prefs(p.prefs, d));

    const uint8_t valid[] = {10, 15, 20, 30};
    for (unsigned i = 0; i < 4; ++i)
    {
        battery_preferences_t good = d;
        good.threshold = valid[i];
        assert(battery_policy_configure(&p, &good, false));
        assert(p.prefs.threshold == valid[i]);
    }
    battery_preferences_t before = p.prefs;
    const uint8_t invalid[] = {0, 9, 11, 25, 31, 100};
    for (unsigned i = 0; i < 6; ++i)
    {
        bad.threshold = invalid[i];
        assert(!battery_policy_configure(&p, &bad, false));
        assert(_test_same_prefs(p.prefs, before));
    }

    battery_preferences_t manual = d;
    manual.manual = true;
    assert(battery_policy_configure(&p, &manual, false));
    _test_feed(&p, _test_sample(true, 100, true, false, true), 3);
    assert(battery_policy_active(&p));
    battery_preferences_t saved = p.prefs;
    battery_policy_init(&p, &saved);
    assert(p.prefs.manual && battery_policy_active(&p));
}

static void test_auto_saver(void)
{
    battery_policy_t p = _test_policy(20, false);
    battery_observation_t low = _test_sample(true, 20, false, true, false);
    battery_policy_sample(&p, low);
    battery_policy_sample(&p, _test_sample(false, 10, false, true, false));
    battery_policy_sample(&p, low);
    assert(!battery_policy_active(&p));
    battery_policy_sample(&p, low);
    assert(battery_policy_active(&p) && p.automatic_active);

    battery_policy_sample(&p, _test_sample(true, 25, false, true, false));
    battery_policy_sample(&p, _test_sample(false, 25, false, true, false));
    assert(battery_policy_active(&p));
    battery_policy_sample(&p, _test_sample(true, 24, false, true, false));
    battery_policy_sample(&p, _test_sample(true, 25, false, true, false));
    assert(battery_policy_active(&p));
    battery_policy_sample(&p, _test_sample(true, 25, false, true, false));
    assert(!p.automatic_active && !battery_policy_active(&p));

    _test_feed(&p, low, 2);
    battery_policy_sample(&p, _test_sample(true, -1, false, false, false));
    assert(!p.automatic_active);
    _test_feed(&p, low, 2);
    battery_preferences_t prefs = p.prefs;
    assert(battery_policy_configure(&p, &prefs, true));
    assert(!battery_policy_active(&p) && p.suppressed);
    _test_feed(&p, low, 4);
    assert(!p.automatic_active);
    _test_feed(&p, _test_sample(true, 25, false, true, false), 2);
    _test_feed(&p, low, 2);
    assert(p.automatic_active);

    _test_feed(&p, _test_sample(true, 20, true, false, false), 1);
    _test_feed(&p, _test_sample(true, 100, false, false, true), 1);
    assert(!p.automatic_active);
}

static void test_low_and_critical(void)
{
    battery_policy_t p = _test_policy(10, false);
    battery_observation_t low = _test_sample(true, 20, false, true, false);
    _test_feed(&p, _test_sample(true, 21, false, true, false), 2);
    assert(p.pending == BATTERY_ALERT_NONE);
    battery_policy_sample(&p, low);
    battery_policy_sample(&p, _test_sample(false, 5, false, true, false));
    battery_policy_sample(&p, low);
    assert(p.pending == BATTERY_ALERT_NONE);
    battery_policy_sample(&p, low);
    assert(p.pending == BATTERY_ALERT_LOW);

    battery_policy_ack(&p, BATTERY_ALERT_FULL);
    assert(p.pending == BATTERY_ALERT_LOW);
    _test_feed(&p, _test_sample(true, 5, false, true, false), 2);
    assert(p.pending == BATTERY_ALERT_CRITICAL);
    battery_policy_ack(&p, BATTERY_ALERT_LOW);
    assert(p.pending == BATTERY_ALERT_CRITICAL);
    battery_policy_ack(&p, BATTERY_ALERT_CRITICAL);
    _test_feed(&p, _test_sample(true, 5, false, true, false), 3);
    assert(p.pending == BATTERY_ALERT_NONE);
    _test_feed(&p, _test_sample(true, 30, true, false, false), 2);
    _test_feed(&p, low, 2);
    assert(p.pending == BATTERY_ALERT_LOW);
    battery_preferences_t prefs = p.prefs;
    prefs.low_alert = false;
    assert(battery_policy_configure(&p, &prefs, false));
    assert(p.pending == BATTERY_ALERT_NONE);
    _test_feed(&p, low, 3);
    assert(p.pending == BATTERY_ALERT_NONE);
}

static void test_full_alert(void)
{
    battery_policy_t p = _test_policy(20, false);
    battery_observation_t full = _test_sample(true, 100, true, false, true);
    _test_feed(&p, full, 3);
    assert(p.pending == BATTERY_ALERT_NONE);
    _test_feed(&p, _test_sample(true, 80, true, false, false), 1);
    _test_feed(&p, full, 2);
    assert(p.pending == BATTERY_ALERT_NONE);

    p = _test_policy(20, true);
    _test_feed(&p, _test_sample(true, 100, false, false, true), 2);
    assert(p.pending == BATTERY_ALERT_NONE);
    _test_feed(&p, _test_sample(true, 80, true, false, false), 1);
    battery_policy_sample(&p, full);
    assert(p.pending == BATTERY_ALERT_NONE);
    battery_policy_sample(&p, full);
    assert(p.pending == BATTERY_ALERT_FULL);
    battery_policy_ack(&p, BATTERY_ALERT_FULL);
    assert(p.pending == BATTERY_ALERT_NONE);
    _test_feed(&p, full, 3);
    assert(p.pending == BATTERY_ALERT_NONE);
}

static void test_manual_off_and_external(void)
{
    battery_policy_t p = _test_policy(20, false);
    battery_observation_t low_idle = _test_sample(true, 20, false, false, false);
    assert(!low_idle.charging && !low_idle.discharging && !low_idle.full &&
           !low_idle.external);
    battery_policy_sample(&p, low_idle);
    battery_preferences_t prefs = p.prefs;
    assert(battery_policy_configure(&p, &prefs, true));
    assert(p.suppressed);
    _test_feed(&p, low_idle, 3);
    assert(!battery_policy_active(&p) && !p.automatic_active);

    p = _test_policy(20, false);
    battery_observation_t external_idle = _test_sample(true, 5, false, false, false);
    external_idle.external = true;
    _test_feed(&p, external_idle, 4);
    assert(!battery_policy_active(&p) && p.pending == BATTERY_ALERT_NONE);
    battery_observation_t external_discharging = external_idle;
    external_discharging.discharging = true;
    _test_feed(&p, external_discharging, 3);
    assert(battery_policy_active(&p) && p.automatic_active);
    assert(p.pending == BATTERY_ALERT_CRITICAL);

    p = _test_policy(20, false);
    battery_policy_sample(&p, external_discharging);
    prefs = p.prefs;
    prefs.automatic = false;
    assert(battery_policy_configure(&p, &prefs, true));
    _test_feed(&p, _test_sample(true, 10, false, true, false), 4);
    assert(!p.suppressed && !battery_policy_active(&p));
}

static void test_absent_cell_resets(void)
{
    battery_policy_t p = _test_policy(20, true);
    battery_observation_t low = _test_sample(true, 10, false, true, false);
    _test_feed(&p, low, 4);
    assert(p.automatic_active && p.pending != BATTERY_ALERT_NONE);
    battery_policy_sample(&p, _test_sample(true, -1, false, false, false));
    assert(!p.automatic_active && !battery_policy_active(&p));
    assert(p.pending == BATTERY_ALERT_NONE && p.condition == BATTERY_ALERT_NONE);
    assert(p.enter_count == 0 && p.leave_count == 0 && p.low_count == 0);
    assert(p.critical_count == 0 && p.full_count == 0);
}

int main(void)
{
    test_defaults_and_config();
    test_auto_saver();
    test_low_and_critical();
    test_full_alert();
    test_manual_off_and_external();
    test_absent_cell_resets();
    return 0;
}
