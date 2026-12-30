#include "battery_history.h"

#include <limits.h>
#include <string.h>

#define HISTORY_VERSION 1U
#define DAY_MS INT64_C(86400000)
#define BUCKET_MS INT64_C(300000)
#define CHARGE_SAMPLE_LIFETIME_MS 15000
#define CLOCK_TOLERANCE_MS 2000

_Static_assert(sizeof(battery_archive_t) <= 16384, "app_storage payload size");
_Static_assert(BUCKET_MS * BATTERY_BUCKETS == DAY_MS, "chart length");

static battery_archive_t *_history_window(battery_history_t *h)
{
    return h->dated ? &h->saved : &h->relative;
}

void battery_history_init(battery_history_t *h, int64_t now, bool track_apps)
{
    memset(h, 0, sizeof(*h));
    h->saved.version = HISTORY_VERSION;
    h->relative.version = HISTORY_VERSION;
    h->last_ms = now;
    h->started_ms = now;
    h->track_apps = track_apps;
    /* Leave day and bucket zero available as empty slots. */
    h->offset_ms = DAY_MS - now;
}

bool battery_archive_valid(const battery_archive_t *archive)
{
    if (!archive || archive->version != HISTORY_VERSION)
    {
        return false;
    }
    for (int i = 0; i < BATTERY_BUCKETS; ++i)
    {
        const battery_bucket_t *b = &archive->buckets[i];
        if (b->number && (b->number < 0 || b->number % BATTERY_BUCKETS != i ||
                          b->point.level < 0 || b->point.level > 100))
        {
            return false;
        }
    }
    for (int i = 0; i < BATTERY_DAYS; ++i)
    {
        const battery_day_record_t *d = &archive->days[i];
        if (d->day && (d->day < 0 || d->day % BATTERY_DAYS != i ||
                       d->samples > DAY_MS || (uint64_t)d->sum > (uint64_t)d->samples * 100 ||
                       d->minimum < 0 || d->maximum > 100 || d->minimum > d->maximum ||
                       d->power_samples > d->samples ||
                       d->power_sum > (uint64_t)d->power_samples * (BATTERY_NO_POWER - 1)))
        {
            return false;
        }
    }
    for (int i = 0; i < BATTERY_APPS; ++i)
    {
        if (!memchr(archive->apps[i].id, 0, BATTERY_ID_BYTES))
        {
            return false;
        }
    }
    return true;
}

static battery_day_record_t *_history_day(battery_archive_t *a, int32_t day)
{
    const int index = day % BATTERY_DAYS;
    battery_day_record_t *record = &a->days[index];
    if (record->day != day)
    {
        *record = (battery_day_record_t)
        {
            .day = day
        };
        for (int i = 0; i < BATTERY_APPS; ++i)
        {
            a->apps[i].ms[index] = 0;
        }
    }
    return record;
}

static uint32_t _history_add(uint32_t a, uint32_t b)
{
    return UINT32_MAX - a < b ? UINT32_MAX : a + b;
}

static void _history_add_app(battery_archive_t *a, int32_t day, const char *id, uint32_t ms)
{
    if (!id[0] || !ms)
    {
        return;
    }
    battery_app_record_t *available = NULL;
    for (int i = 0; i < BATTERY_APPS; ++i)
    {
        battery_app_record_t *app = &a->apps[i];
        if (!strcmp(id, app->id))
        {
            const int slot = day % BATTERY_DAYS;
            app->ms[slot] = _history_add(app->ms[slot], ms);
            return;
        }
        if (!available)
        {
            bool used = false;
            for (int j = 0; j < BATTERY_DAYS; ++j)
            {
                used |= app->ms[j] && a->days[j].day > day - BATTERY_DAYS;
            }
            if (!used)
            {
                available = app;
            }
        }
    }
    if (available)
    {
        memset(available, 0, sizeof(*available));
        memcpy(available->id, id, strlen(id) + 1);
        available->ms[day % BATTERY_DAYS] = ms;
    }
}

void battery_history_advance(battery_history_t *h, int64_t now)
{
    if (now <= h->last_ms)
    {
        return;
    }
    const int64_t end = now + h->offset_ms;
    int64_t cursor = h->last_ms + h->offset_ms;
    const int64_t earliest = (end / DAY_MS - BATTERY_DAYS + 1) * DAY_MS;
    if (cursor < earliest)
    {
        cursor = earliest;
    }
    battery_archive_t *a = _history_window(h);
    while (cursor < end)
    {
        const int32_t day = (int32_t)(cursor / DAY_MS);
        const int64_t midnight = (day + 1) * DAY_MS;
        const int64_t until = end < midnight ? end : midnight;
        const uint32_t elapsed = (uint32_t)(until - cursor);
        battery_day_record_t *d = _history_day(a, day);
        d->mode_ms[h->mode] = _history_add(d->mode_ms[h->mode], elapsed);
        const int64_t limit = h->charging_until_ms + h->offset_ms;
        if (limit > cursor)
        {
            d->charging_ms = _history_add(d->charging_ms,
                                          (uint32_t)((limit < until ? limit : until) - cursor));
        }
        if (h->track_apps && (h->mode == POWER_MODE_ACTIVE || h->mode == POWER_MODE_DIM))
        {
            _history_add_app(a, day, h->app, elapsed);
        }
        cursor = until;
    }
    h->last_ms = now;
}

static void _history_combine(battery_day_record_t *dest, const battery_day_record_t *source)
{
    for (int mode = 0; mode < POWER_MODE_COUNT; ++mode)
    {
        dest->mode_ms[mode] = _history_add(dest->mode_ms[mode], source->mode_ms[mode]);
    }
    dest->charging_ms = _history_add(dest->charging_ms, source->charging_ms);
    if (source->samples)
    {
        if (!dest->samples || source->minimum < dest->minimum)
        {
            dest->minimum = source->minimum;
        }
        if (!dest->samples || source->maximum > dest->maximum)
        {
            dest->maximum = source->maximum;
        }
        dest->samples += source->samples;
        dest->sum += source->sum;
        dest->power_samples += source->power_samples;
        dest->power_sum += source->power_sum;
    }
}

/* Rebase only intervals whose calendar day is unambiguous. A prior boot
 * cannot be dated from uptime, so its shutdown gap never becomes usage. */
static void _history_anchor(battery_history_t *h, int64_t now, int64_t offset)
{
    const int64_t delta = offset - h->offset_ms;
    const int32_t last = (int32_t)((now + h->offset_ms) / BUCKET_MS);
    for (int32_t i = last - BATTERY_BUCKETS + 1; i <= last; ++i)
    {
        const battery_bucket_t *b = &h->relative.buckets[i % BATTERY_BUCKETS];
        if (b->number == i)
        {
            const int64_t local = i * BUCKET_MS + h->relative_sample_ms[i % BATTERY_BUCKETS] + delta;
            if (local <= 0)
            {
                continue;
            }
            const int32_t number = (int32_t)(local / BUCKET_MS);
            battery_bucket_t *target = &h->saved.buckets[number % BATTERY_BUCKETS];
            const bool charging = target->number == number && target->point.charging;
            *target = (battery_bucket_t)
            {
                number, b->point
            };
            target->point.charging |= charging;
        }
    }
    for (int i = 0; i < BATTERY_DAYS; ++i)
    {
        const battery_day_record_t *d = &h->relative.days[i];
        if (!d->day)
        {
            continue;
        }
        int64_t start = d->day * DAY_MS + delta;
        int64_t end = start + DAY_MS - 1;
        if (start < h->started_ms + offset)
        {
            start = h->started_ms + offset;
        }
        if (end > now + offset)
        {
            end = now + offset;
        }
        const int32_t day = (int32_t)(start / DAY_MS);
        if (day != end / DAY_MS || day <= (now + offset) / DAY_MS - BATTERY_DAYS)
        {
            continue;
        }
        _history_combine(_history_day(&h->saved, day), d);
        for (int j = 0; j < BATTERY_APPS; ++j)
        {
            const battery_app_record_t *app = &h->relative.apps[j];
            _history_add_app(&h->saved, day, app->id, app->ms[i]);
        }
    }
    memset(&h->relative, 0, sizeof(h->relative));
}

void battery_history_sync(battery_history_t *h, int64_t now, int64_t local_ms)
{
    if (now < h->last_ms || local_ms < 8 * DAY_MS || local_ms > INT64_C(4102444800000))
    {
        return;
    }
    battery_history_advance(h, now);
    const int64_t offset = local_ms - now;
    const int64_t delta = offset - h->offset_ms;
    if (h->dated && delta >= -CLOCK_TOLERANCE_MS && delta <= CLOCK_TOLERANCE_MS)
    {
        return;
    }
    if (!h->dated)
    {
        _history_anchor(h, now, offset);
    }
    h->dated = true;
    h->offset_ms = offset;
    h->off_since_ms = now;
    /* Do not make stale slots reappear after a backwards wall clock step. */
    const int32_t bucket = (int32_t)(local_ms / BUCKET_MS);
    for (int i = 0; i < BATTERY_BUCKETS; ++i)
    {
        battery_bucket_t *b = &h->saved.buckets[i];
        if (b->number > bucket || b->number <= bucket - BATTERY_BUCKETS)
        {
            *b = (battery_bucket_t)
            {
                0
            };
        }
    }
    const int32_t day = (int32_t)(local_ms / DAY_MS);
    for (int i = 0; i < BATTERY_DAYS; ++i)
    {
        battery_day_record_t *d = &h->saved.days[i];
        if (d->day > day || d->day <= day - BATTERY_DAYS)
        {
            *d = (battery_day_record_t)
            {
                0
            };
            for (int j = 0; j < BATTERY_APPS; ++j)
            {
                h->saved.apps[j].ms[i] = 0;
            }
        }
    }
}

void battery_history_sample(battery_history_t *h, int64_t now, const power_service_snapshot_t *sample)
{
    battery_history_advance(h, now);
    h->charging_until_ms = 0;
    const int level = sample->info.battery_percent;
    if (!sample->valid || level < 0 || level > 100)
    {
        return;
    }
    const int64_t local = h->last_ms + h->offset_ms;
    const int32_t number = (int32_t)(local / BUCKET_MS);
    battery_archive_t *a = _history_window(h);
    battery_bucket_t *b = &a->buckets[number % BATTERY_BUCKETS];
    if (!h->dated)
    {
        h->relative_sample_ms[number % BATTERY_BUCKETS] = (uint32_t)(local % BUCKET_MS);
    }
    const bool charging = sample->info.is_charging && !sample->info.battery_full;
    if (charging)
    {
        h->charging_until_ms = now + CHARGE_SAMPLE_LIFETIME_MS;
    }
    b->point.charging = charging || (b->number == number && b->point.charging);
    b->number = number;
    b->point.level = (int8_t)level;
    b->point.power_mw = BATTERY_NO_POWER;
    battery_day_record_t *d = _history_day(a, (int32_t)(local / DAY_MS));
    if (!d->samples || level < d->minimum)
    {
        d->minimum = (int8_t)level;
    }
    if (!d->samples || level > d->maximum)
    {
        d->maximum = (int8_t)level;
    }
    ++d->samples;
    d->sum += level;
    if (sample->info.battery_current_valid && sample->battery_power_mw < BATTERY_NO_POWER)
    {
        b->point.power_mw = (uint16_t)sample->battery_power_mw;
        ++d->power_samples;
        d->power_sum += sample->battery_power_mw;
    }
}

void battery_history_display(battery_history_t *h, int64_t now, power_mode_t mode)
{
    if ((unsigned)mode <= POWER_MODE_SCREEN_OFF && h->mode != mode)
    {
        battery_history_advance(h, now);
        h->mode = mode;
        h->off_since_ms = h->last_ms;
    }
}

void battery_history_sleep(battery_history_t *h, int64_t now, int64_t sleep_ms)
{
    if (h->mode != POWER_MODE_SCREEN_OFF || sleep_ms <= 0)
    {
        return;
    }
    battery_history_advance(h, now);
    int64_t start = now - sleep_ms;
    if (start < h->off_since_ms)
    {
        start = h->off_since_ms;
    }
    h->off_since_ms = now;
    int64_t until = now + h->offset_ms;
    const int64_t begin = start + h->offset_ms;
    for (int i = 0; i < BATTERY_DAYS && begin < until; ++i)
    {
        const int32_t day = (int32_t)((until - 1) / DAY_MS);
        const int64_t lower = begin > day * DAY_MS ? begin : day * DAY_MS;
        battery_day_record_t *d = _history_day(_history_window(h), day);
        uint32_t ms = (uint32_t)(until - lower);
        if (ms > d->mode_ms[POWER_MODE_SCREEN_OFF])
        {
            ms = d->mode_ms[POWER_MODE_SCREEN_OFF];
        }
        d->mode_ms[POWER_MODE_SCREEN_OFF] -= ms;
        d->mode_ms[POWER_MODE_STANDBY] = _history_add(d->mode_ms[POWER_MODE_STANDBY], ms);
        until = lower;
    }
}

void battery_history_app(battery_history_t *h, int64_t now, const char *id)
{
    battery_history_advance(h, now);
    h->app[0] = 0;
    if (id && strlen(id) < sizeof(h->app))
    {
        memcpy(h->app, id, strlen(id) + 1);
    }
}

void battery_history_track(battery_history_t *h, int64_t now, bool enabled)
{
    battery_history_advance(h, now);
    h->track_apps = enabled;
    if (!enabled)
    {
        memset(h->saved.apps, 0, sizeof(h->saved.apps));
        memset(h->relative.apps, 0, sizeof(h->relative.apps));
    }
}

void battery_history_clear(battery_history_t *h, int64_t now)
{
    memset(&h->saved, 0, sizeof(h->saved));
    memset(&h->relative, 0, sizeof(h->relative));
    h->saved.version = HISTORY_VERSION;
    h->relative.version = HISTORY_VERSION;
    h->started_ms = now;
    h->off_since_ms = now;
    h->charging_until_ms = 0;
    h->last_ms = now;
}

static void _history_report_day(battery_day_t *out, const battery_day_record_t *d, int32_t day)
{
    out->day = day;
    memcpy(out->mode_ms, d->mode_ms, sizeof(out->mode_ms));
    out->charging_ms = d->charging_ms;
    out->samples = d->samples;
    out->minimum = d->samples ? d->minimum : -1;
    out->maximum = d->samples ? d->maximum : -1;
    out->average = d->samples ? (int8_t)((d->sum + d->samples / 2) / d->samples) : -1;
    out->average_mw = d->power_samples ?
                      (uint16_t)((d->power_sum + d->power_samples / 2) / d->power_samples) : BATTERY_NO_POWER;
}

static void _history_usage(const battery_archive_t *a, int64_t local, bool dated,
                           int day, battery_usage_t *usage)
{
    const int32_t number = (int32_t)(local / BUCKET_MS);
    const int32_t today = (int32_t)(local / DAY_MS);
    memset(usage, 0, sizeof(*usage));
    usage->dated = dated;
    for (int i = 0; i < BATTERY_BUCKETS; ++i)
    {
        const int32_t n = number - BATTERY_BUCKETS + 1 + i;
        const battery_bucket_t *b = &a->buckets[n % BATTERY_BUCKETS];
        usage->points[i] = b->number == n ? b->point :
                           (battery_point_t)
        {
            .level = -1, .power_mw = BATTERY_NO_POWER
        };
    }

    battery_day_record_t aggregate = {0};
    const battery_day_record_t empty = {0};
    uint32_t app_ms[BATTERY_APPS] = {0};
    for (int i = 0; i < BATTERY_DAYS; ++i)
    {
        const int32_t n = today - BATTERY_TODAY + i;
        const battery_day_record_t *record = n > 0 ? &a->days[n % BATTERY_DAYS] : &empty;
        const bool present = n > 0 && record->day == n;
        _history_report_day(&usage->days[i], present ? record : &empty, dated ? n : 0);
        if (present && (day == BATTERY_ALL_DAYS || day == i))
        {
            _history_combine(&aggregate, record);
            for (int j = 0; j < BATTERY_APPS; ++j)
            {
                app_ms[j] = _history_add(app_ms[j], a->apps[j].ms[n % BATTERY_DAYS]);
            }
        }
    }
    _history_report_day(&usage->selected, &aggregate, dated && day >= 0 ? today - BATTERY_TODAY + day : 0);
    for (int i = 0; i < BATTERY_APPS; ++i)
    {
        if (!app_ms[i] || !a->apps[i].id[0])
        {
            continue;
        }
        unsigned pos = usage->app_count++;
        while (pos && usage->apps[pos - 1].milliseconds < app_ms[i])
        {
            usage->apps[pos] = usage->apps[pos - 1];
            --pos;
        }
        usage->apps[pos].milliseconds = app_ms[i];
        memcpy(usage->apps[pos].id, a->apps[i].id, BATTERY_ID_BYTES);
    }
}

void battery_history_usage(battery_history_t *h, int64_t now, int day, battery_usage_t *usage)
{
    battery_history_advance(h, now);
    _history_usage(_history_window(h), h->last_ms + h->offset_ms, h->dated, day, usage);
}

bool battery_offline_valid(const battery_offline_t *offline)
{
    return offline && offline->end_ms >= DAY_MS && offline->end_ms < INT32_MAX * BUCKET_MS &&
           battery_archive_valid(&offline->archive);
}

void battery_offline_usage(const battery_offline_t *offline, int day, battery_usage_t *usage)
{
    _history_usage(&offline->archive, offline->end_ms, false, day, usage);
}
