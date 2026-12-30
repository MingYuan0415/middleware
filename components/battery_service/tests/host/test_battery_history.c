#include "battery_history.h"
#include <assert.h>
#include <string.h>

#define DAY_MS INT64_C(86400000)
#define BASE (INT64_C(20000) * DAY_MS)
#define TODAY BATTERY_TODAY

static power_service_snapshot_t _snap(int level, bool charging, uint32_t mw)
{
    power_service_snapshot_t s = {0};
    s.valid = true;
    s.info.battery_percent = (int8_t)level;
    s.info.is_charging = charging;
    s.info.battery_current_valid = mw != BATTERY_NO_POWER;
    s.battery_power_mw = mw;
    return s;
}

static void _sample_at(battery_history_t *h, int64_t now, int level, bool charging, uint32_t mw)
{
    power_service_snapshot_t s = _snap(level, charging, mw);
    battery_history_sample(h, now, &s);
}

static uint32_t _app_ms(const battery_usage_t *u, const char *id)
{
    for (unsigned i = 0; i < u->app_count; ++i)
    {
        if (strcmp(u->apps[i].id, id) == 0)
        {
            return u->apps[i].milliseconds;
        }
    }
    return 0;
}

static void test_points_midnight_gaps(void)
{
    battery_history_t h;
    battery_usage_t u;
    battery_history_init(&h, 1000, false);
    battery_history_sync(&h, 1000, BASE + INT64_C(86040000)); /* 23:54 */
    _sample_at(&h, 1100, 80, true, 3000);
    battery_history_advance(&h, 1000 + 60000); /* 23:55, bucket 287 */
    _sample_at(&h, 61000, 70, false, 2500);
    _sample_at(&h, 62000, 65, true, 4000);
    battery_history_usage(&h, 62000, TODAY, &u);
    assert(u.points[287].level == 65);
    assert(u.points[287].power_mw == 4000);
    assert(u.points[287].charging);
    power_service_snapshot_t bad = {0};
    battery_history_sample(&h, 63000, &bad);
    battery_history_usage(&h, 63000, TODAY, &u);
    assert(u.points[287].level == 65 && u.points[287].power_mw == 4000);
    battery_history_advance(&h, 361000); /* next midnight */
    battery_history_sample(&h, 361001, &bad);
    battery_history_usage(&h, 361001, TODAY, &u);
    assert(u.points[0].level < 0 && u.points[0].power_mw == BATTERY_NO_POWER);
    battery_history_usage(&h, 361001, TODAY - 1, &u);
    assert(u.points[286].level == 65 && u.points[287].level == -1);
    assert(u.selected.mode_ms[POWER_MODE_ACTIVE] == 360000);
    assert(u.days[TODAY].mode_ms[POWER_MODE_ACTIVE] == 1);
    assert(u.selected.charging_ms == 16000);
    _sample_at(&h, 361002, 60, false, BATTERY_NO_POWER);
    battery_history_usage(&h, 361002, TODAY, &u);
    assert(u.points[287].power_mw == BATTERY_NO_POWER && u.selected.average_mw == BATTERY_NO_POWER);
}

static void test_retention_sync_archive(void)
{
    battery_history_t h, h2;
    battery_usage_t u;
    battery_history_init(&h, 0, false);
    _sample_at(&h, 10, 55, false, 2000); /* undated window */
    battery_history_sync(&h, 20, BASE + INT64_C(43200000));
    battery_history_usage(&h, 20, TODAY, &u);
    assert(u.selected.samples == 1);
    battery_history_advance(&h, DAY_MS);
    _sample_at(&h, DAY_MS + 1, 44, false, 2100);
    battery_history_usage(&h, DAY_MS + 1, TODAY, &u);
    assert(u.days[TODAY].day == 20001);
    for (int d = 2; d <= 8; ++d)
    {
        battery_history_advance(&h, (int64_t)d * DAY_MS);
        _sample_at(&h, (int64_t)d * DAY_MS + 1, 40 + d, false, 2200);
    }
    battery_history_usage(&h, 8 * DAY_MS + 1, TODAY, &u);
    assert(u.days[TODAY].day == 20008);
    assert(u.days[0].day == 20002);
    assert(battery_archive_valid(&h.saved));
    battery_history_init(&h2, 9 * DAY_MS, false);
    h2.saved = h.saved;
    battery_history_sync(&h2, 9 * DAY_MS, BASE + 9 * DAY_MS + 3600000);
    battery_history_advance(&h2, 9 * DAY_MS + 60000);
    battery_history_usage(&h2, 9 * DAY_MS + 60000, TODAY, &u);
    assert(u.selected.day == 20009 && u.selected.samples == 0);
    battery_archive_t bad = h.saved;
    bad.version++;
    assert(!battery_archive_valid(&bad));
}

static void test_modes_sleep_apps(void)
{
    battery_history_t h;
    battery_usage_t u;
    battery_history_init(&h, 0, true);
    battery_history_sync(&h, 0, BASE + 3600000);
    battery_history_app(&h, 0, "a");
    battery_history_advance(&h, 10000);
    battery_history_app(&h, 10000, NULL);
    battery_history_advance(&h, 15000);
    battery_history_app(&h, 15000, "a");
    battery_history_display(&h, 15000, POWER_MODE_SCREEN_OFF);
    battery_history_advance(&h, 25000);
    battery_history_sleep(&h, 25000, 20000);
    battery_history_usage(&h, 25000, TODAY, &u);
    assert(_app_ms(&u, "a") == 10000);
    assert(u.selected.mode_ms[POWER_MODE_SCREEN_OFF] == 0 && u.selected.mode_ms[POWER_MODE_STANDBY] == 10000);
    battery_history_display(&h, 25000, POWER_MODE_DIM);
    battery_history_advance(&h, 31000);
    battery_history_usage(&h, 31000, TODAY, &u);
    assert(u.selected.mode_ms[POWER_MODE_DIM] == 6000 && _app_ms(&u, "a") == 16000);
    battery_history_track(&h, 31000, false);
    battery_history_usage(&h, 31000, TODAY, &u);
    assert(u.app_count == 0);
    battery_history_track(&h, 31000, true);
    battery_history_clear(&h, 31000);
    battery_history_app(&h, 31000, "b");
    battery_history_advance(&h, 35000);
    battery_history_usage(&h, 35000, TODAY, &u);
    assert(_app_ms(&u, "b") == 4000);
}

static void test_stats_charging(void)
{
    battery_history_t h;
    battery_usage_t u;
    battery_history_init(&h, 0, false);
    battery_history_sync(&h, 0, BASE + 43200000);
    _sample_at(&h, 0, 20, true, 2000);
    battery_history_advance(&h, 8000);
    _sample_at(&h, 8000, 30, false, 3000);
    _sample_at(&h, 9000, 40, false, 4000);
    battery_history_usage(&h, 9000, TODAY, &u);
    assert(u.selected.minimum == 20 && u.selected.maximum == 40);
    assert(u.selected.average == 30 && u.selected.average_mw == 3000);
    assert(u.selected.charging_ms == 8000 && u.points[287].charging);
}

static void test_undated_rebase_boundary(void)
{
    battery_history_t h;
    battery_usage_t u;
    battery_history_init(&h, 0, false);
    _sample_at(&h, 1000, 30, false, 3000);
    _sample_at(&h, 245000, 27, false, 2700);
    battery_history_sync(&h, 250000, BASE + INT64_C(43200000) + INT64_C(310000));
    battery_history_usage(&h, 250000, TODAY, &u);
    /* Both samples landed in the same uptime bucket. Only its last point
     * survives, at the right edge of the rolling 24-hour view. */
    assert(u.points[287].level == 27 && u.points[287].power_mw == 2700);
    assert(u.points[286].level < 0 && u.points[286].power_mw == BATTERY_NO_POWER);
    assert(u.days[TODAY].samples == 2);
    assert(u.days[TODAY].minimum == 27 && u.days[TODAY].maximum == 30);
}

static void test_dated_clock_jump_back_forward(void)
{
    battery_history_t h;
    battery_usage_t u;
    battery_history_init(&h, 0, true);
    battery_history_sync(&h, 0, BASE + INT64_C(43500000)); /* 12:05 */
    _sample_at(&h, 0, 50, false, 5000);
    battery_history_app(&h, 0, "a");
    battery_history_advance(&h, 10000);
    battery_history_sync(&h, 10000, BASE - 2 * DAY_MS + INT64_C(43200000)); /* 2 days back, 12:00 */
    battery_history_usage(&h, 10000, TODAY, &u);
    assert(u.selected.day == 19998 && u.days[TODAY].samples == 0);
    assert(u.points[287].level < 0 && _app_ms(&u, "a") == 0);
    battery_history_advance(&h, 20000);
    battery_history_sync(&h, 20000, BASE + INT64_C(43520000)); /* forward to 12:05:20 */
    battery_history_advance(&h, 35000);
    battery_history_usage(&h, 35000, TODAY, &u);
    assert(u.selected.day == 20000);
    assert(u.points[287].level < 0 && !u.selected.samples);
    assert(_app_ms(&u, "a") == 15000 && u.selected.mode_ms[POWER_MODE_ACTIVE] == 15000);
    battery_history_usage(&h, 35000, BATTERY_ALL_DAYS, &u);
    assert(_app_ms(&u, "a") == 25000 && u.selected.mode_ms[POWER_MODE_ACTIVE] == 25000);
}

int main(void)
{
    test_points_midnight_gaps();
    test_retention_sync_archive();
    test_modes_sleep_apps();
    test_stats_charging();
    test_undated_rebase_boundary();
    test_dated_clock_jump_back_forward();
    return 0;
}
