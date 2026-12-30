#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "app_storage.h"
#include "battery_service.h"
#include "chore_service.h"
#include "nv_storage.h"
#include "time_service.h"

#define MAX_JOBS 8
#define MAX_FILES 8

typedef struct slot
{
    bool active;
    uint32_t generation;
    chore_service_job_t job;
} slot_t;
typedef struct nv
{
    char key[16];
    uint32_t value;
} nv_t;
typedef struct file
{
    char app[16], key[33];
    size_t length;
    unsigned char data[16384];
} file_t;

static slot_t s_jobs[MAX_JOBS];
static nv_t s_nvs[16];
static file_t s_files[MAX_FILES];
static uint32_t s_next_gen = 1;
static int64_t s_now_us;
static unsigned s_writes, s_fail_writes, s_fail_reads, s_app_reads, s_nvs_fail_reads;
static bool s_full_once;
static time_service_quality_t s_quality;

static void _test_drop_jobs(void)
{
    for (int i = 0; i < MAX_JOBS; ++i)
    {
        if (s_jobs[i].active && s_jobs[i].job.release)
        {
            s_jobs[i].job.release(s_jobs[i].job.arg);
        }
    }
    memset(s_jobs, 0, sizeof(s_jobs));
}

static void _test_reset(void)
{
    _test_drop_jobs();
    memset(s_nvs, 0, sizeof(s_nvs));
    memset(s_files, 0, sizeof(s_files));
    s_now_us = 1000000;
    s_writes = s_fail_writes = s_fail_reads = s_app_reads = s_nvs_fail_reads = 0;
    s_full_once = false;
    s_quality = TIME_SERVICE_QUALITY_MANUAL;
}

int64_t esp_timer_get_time(void)
{
    return s_now_us;
}
time_service_quality_t time_service_get_quality(void)
{
    return s_quality;
}

esp_err_t time_service_get_local(struct tm *out)
{
    memset(out, 0, sizeof(*out));
    out->tm_year = 126;
    out->tm_yday = 240;
    out->tm_hour = s_now_us / 3600000000LL;
    out->tm_min = s_now_us / 60000000 % 60;
    out->tm_sec = s_now_us / 1000000 % 60;
    return ESP_OK;
}

esp_err_t nv_storage_get_u32(const char *key, uint32_t *value)
{
    if (s_nvs_fail_reads)
    {
        --s_nvs_fail_reads;
        return ESP_FAIL;
    }
    for (int i = 0; i < 16; ++i)
    {
        if (s_nvs[i].key[0] && !strcmp(s_nvs[i].key, key))
        {
            *value = s_nvs[i].value;
            return ESP_OK;
        }
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nv_storage_set_u32(const char *key, uint32_t value)
{
    int slot = -1;
    for (int i = 0; i < 16; ++i)
    {
        if (s_nvs[i].key[0] && !strcmp(s_nvs[i].key, key))
        {
            slot = i;
            break;
        }
        if (!s_nvs[i].key[0] && slot < 0)
        {
            slot = i;
        }
    }
    assert(slot >= 0);
    assert(strlen(key) < sizeof(s_nvs[slot].key));
    memcpy(s_nvs[slot].key, key, strlen(key) + 1);
    s_nvs[slot].value = value;
    return ESP_OK;
}

esp_err_t nv_storage_erase_key(const char *key)
{
    for (int i = 0; i < 16; ++i)
    {
        if (s_nvs[i].key[0] && !strcmp(s_nvs[i].key, key))
        {
            memset(&s_nvs[i], 0, sizeof(s_nvs[i]));
            return ESP_OK;
        }
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

static file_t *_test_file(const char *app, const char *key, bool create)
{
    int empty = -1;
    for (int i = 0; i < MAX_FILES; ++i)
    {
        if (s_files[i].key[0] && !strcmp(s_files[i].app, app) && !strcmp(s_files[i].key, key))
        {
            return &s_files[i];
        }
        if (!s_files[i].key[0] && empty < 0)
        {
            empty = i;
        }
    }
    if (!create || empty < 0)
    {
        return NULL;
    }
    snprintf(s_files[empty].app, 16, "%s", app);
    snprintf(s_files[empty].key, 33, "%s", key);
    return &s_files[empty];
}

esp_err_t app_storage_read(const char *app, const char *key, void *data, size_t cap, size_t *len)
{
    ++s_app_reads;
    if (s_fail_reads)
    {
        --s_fail_reads;
        return ESP_FAIL;
    }
    file_t *f = _test_file(app, key, false);
    if (!f)
    {
        return ESP_ERR_NOT_FOUND;
    }
    *len = f->length;
    if (cap < f->length)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (data)
    {
        memcpy(data, f->data, f->length);
    }
    return ESP_OK;
}

esp_err_t app_storage_write(const char *app, const char *key, const void *data, size_t len)
{
    assert(len <= 16384);
    if (s_fail_writes)
    {
        --s_fail_writes;
        return ESP_FAIL;
    }
    file_t *f = _test_file(app, key, true);
    assert(f);
    memcpy(f->data, data, len);
    f->length = len;
    ++s_writes;
    return ESP_OK;
}

esp_err_t chore_service_submit(const chore_service_job_t *job, chore_service_handle_t *handle)
{
    if (job->period_ms == 0)
    {
        if (s_full_once)
        {
            s_full_once = false;
            return ESP_ERR_NO_MEM;
        }

    }
    for (int i = 0; i < MAX_JOBS; ++i)
    {
        if (!s_jobs[i].active)
        {
            s_jobs[i].active = true;
            s_jobs[i].generation = s_next_gen++;
            if (!s_jobs[i].generation)
            {
                s_jobs[i].generation = s_next_gen++;
            }
            s_jobs[i].job = *job;
            *handle = (chore_service_handle_t)
            {
                (uint32_t)i, s_jobs[i].generation
            };
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t chore_service_cancel(chore_service_handle_t *handle, uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (handle->slot >= MAX_JOBS || !s_jobs[handle->slot].active || s_jobs[handle->slot].generation != handle->generation)
    {
        return ESP_OK;
    }
    if (s_jobs[handle->slot].job.release)
    {
        s_jobs[handle->slot].job.release(s_jobs[handle->slot].job.arg);
    }
    s_jobs[handle->slot].active = false;
    return ESP_OK;
}

bool chore_service_cancel_pending(const chore_service_cancel_token_t *cancel)
{
    return cancel && atomic_load(cancel->requested);
}

static void _test_run_job(uint32_t period)
{
    atomic_bool cancel = false;
    chore_service_cancel_token_t token = {&cancel};
    for (int i = 0; i < MAX_JOBS; ++i)
    {
        if (s_jobs[i].active && s_jobs[i].job.period_ms == period)
        {
            slot_t s = s_jobs[i];
            if (!period)
            {
                s_jobs[i].active = false;
            }
            s.job.run(&token, s.job.arg);
            if (!period && s.job.release)
            {
                s.job.release(s.job.arg);
            }
            return;
        }
    }
    assert(false);
}

static void _test_observe(int8_t percent)
{
    power_service_snapshot_t s = {0};
    s.valid = true;
    s.info.battery_percent = percent;
    s.info.is_discharging = true;
    battery_service_observe(&s);
}

static void test_failed_startup_read_retry(void)
{
    battery_status_t st;
    battery_usage_t usage;
    unsigned char saved[16384];
    size_t saved_len = 0;

    _test_reset();
    assert(battery_service_init() == ESP_OK);
    _test_observe(64);
    s_now_us += 15LL * 60 * 1000000;
    _test_run_job(30000);
    file_t *f = _test_file("battery", "usage", false);
    assert(f && f->length <= sizeof(saved));
    memcpy(saved, f->data, f->length);
    saved_len = f->length;
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();

    s_fail_reads = 2;
    assert(battery_service_init() == ESP_OK);
    _test_observe(60);
    assert(battery_service_status(&st) == ESP_OK && st.history_unavailable);

    unsigned writes = s_writes;
    s_now_us += 15LL * 60 * 1000000;
    _test_run_job(30000);
    f = _test_file("battery", "usage", false);
    assert(f && s_writes == writes && f->length == saved_len);
    assert(memcmp(f->data, saved, saved_len) == 0);

    battery_service_time_changed();
    _test_run_job(0);
    assert(battery_service_status(&st) == ESP_OK && !st.history_unavailable);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(usage.selected.samples == 2 && usage.selected.minimum == 60 && usage.selected.maximum == 64);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    _test_reset();
}

static void test_unreadable_archive_clear(void)
{
    static const unsigned char bad[] = {0x01, 0x02, 0x03, 0x04};
    battery_status_t st;
    battery_usage_t usage;

    _test_reset();
    assert(app_storage_write("battery", "usage", bad, sizeof(bad)) == ESP_OK);
    assert(battery_service_init() == ESP_OK);
    assert(battery_service_status(&st) == ESP_OK && st.history_unavailable);

    unsigned writes = s_writes;
    s_now_us += 60LL * 60 * 1000000;
    _test_run_job(30000);
    file_t *f = _test_file("battery", "usage", false);
    assert(f && s_writes == writes && f->length == sizeof(bad));
    assert(memcmp(f->data, bad, sizeof(bad)) == 0);

    assert(battery_service_clear() == ESP_OK);
    _test_run_job(0);
    assert(battery_service_status(&st) == ESP_OK && !st.history_unavailable);
    f = _test_file("battery", "usage", false);
    assert(f && f->length > sizeof(bad));
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();

    assert(battery_service_init() == ESP_OK);
    assert(battery_service_status(&st) == ESP_OK && !st.history_unavailable);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(usage.selected.samples == 0);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    _test_reset();
}

static uint32_t _test_app_ms(const battery_usage_t *usage, const char *id)
{
    for (unsigned i = 0; i < usage->app_count; ++i)
    {
        if (!strcmp(usage->apps[i].id, id))
        {
            return usage->apps[i].milliseconds;
        }
    }
    return 0;
}

static void _test_seed_old_app(void)
{
    _test_reset();
    assert(battery_service_init() == ESP_OK);
    battery_service_display(POWER_MODE_ACTIVE);
    battery_service_foreground("old");
    s_now_us += 60LL * 1000000;
    battery_service_foreground(NULL);
    _test_observe(55);
    s_now_us += 15LL * 60 * 1000000;
    _test_run_job(30000);
    battery_usage_t usage;
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(_test_app_ms(&usage, "old") == 60000);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
}

static void test_app_tracking_privacy_unavailable_archive(void)
{
    battery_preferences_t prefs = battery_policy_defaults();
    battery_status_t st;
    battery_usage_t usage;

    _test_seed_old_app();
    s_fail_reads = 2;
    assert(battery_service_init() == ESP_OK);

    prefs.track_apps = false;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    _test_run_job(0);
    assert(battery_service_status(&st) == ESP_OK && st.history_unavailable);

    prefs.track_apps = true;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    _test_run_job(0);
    assert(battery_service_status(&st) == ESP_OK && !st.history_unavailable);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(_test_app_ms(&usage, "old") == 0);
    assert(usage.selected.samples >= 1);

    battery_service_display(POWER_MODE_ACTIVE);
    battery_service_foreground("new");
    s_now_us += 60LL * 1000000;
    battery_service_foreground(NULL);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(_test_app_ms(&usage, "new") >= 50000);
    assert(_test_app_ms(&usage, "old") == 0);

    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    assert(battery_service_init() == ESP_OK);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(_test_app_ms(&usage, "old") == 0);
    assert(usage.selected.samples >= 1);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    _test_reset();
}

static void test_app_tracking_privacy_failed_disable_save(void)
{
    battery_preferences_t prefs = battery_policy_defaults();
    battery_status_t st;
    battery_usage_t usage;

    _test_seed_old_app();
    assert(battery_service_init() == ESP_OK);

    prefs.track_apps = false;
    s_fail_writes = 1;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    _test_run_job(0);

    prefs.track_apps = true;
    s_fail_writes = 1;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    _test_run_job(0);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();

    assert(battery_service_init() == ESP_OK);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(_test_app_ms(&usage, "old") == 0);

    assert(battery_service_status(&st) == ESP_OK);
    assert(st.prefs.track_apps);
    _test_run_job(30000);
    battery_service_display(POWER_MODE_ACTIVE);
    battery_service_foreground("new");
    s_now_us += 60LL * 1000000;
    battery_service_foreground(NULL);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(_test_app_ms(&usage, "new") >= 50000);
    assert(_test_app_ms(&usage, "old") == 0);

    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    _test_reset();
}

static void test_undated_previous_window_and_time_change(void)
{
    battery_status_t st;
    battery_usage_t usage;
    battery_preferences_t prefs = battery_policy_defaults();

    _test_reset();
    s_quality = TIME_SERVICE_QUALITY_INVALID;
    assert(battery_service_init() == ESP_OK);
    _test_observe(64);
    battery_service_display(POWER_MODE_ACTIVE);
    battery_service_foreground("offline");
    s_now_us += 60LL * 1000000;
    battery_service_foreground(NULL);
    s_now_us += 15LL * 60 * 1000000;
    _test_run_job(30000);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();

    s_now_us = 1000000;
    assert(battery_service_init() == ESP_OK);
    assert(battery_service_status(&st) == ESP_OK && st.previous_available);
    assert(battery_service_previous_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(!usage.dated && usage.selected.samples == 1);
    assert(usage.selected.minimum == 64 && usage.selected.maximum == 64);
    assert(_test_app_ms(&usage, "offline") == 60000);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(!usage.dated && usage.selected.samples == 0 && usage.app_count == 0);

    _test_observe(58);
    s_quality = TIME_SERVICE_QUALITY_MANUAL;
    battery_service_time_changed();
    _test_run_job(0);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(usage.dated && usage.selected.samples == 1);
    assert(usage.selected.minimum == 58 && usage.selected.maximum == 58);
    assert(_test_app_ms(&usage, "offline") == 0);

    prefs.track_apps = false;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    assert(battery_service_previous_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(usage.app_count == 0 && _test_app_ms(&usage, "offline") == 0);
    assert(battery_service_clear() == ESP_OK);
    assert(battery_service_previous_usage(BATTERY_TODAY, &usage) == ESP_ERR_NOT_FOUND);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    _test_reset();
}

static void test_clear_failed_write_restart_keeps_empty_and_prefs(void)
{
    battery_preferences_t prefs = battery_policy_defaults();
    battery_status_t st;
    battery_usage_t usage;

    _test_reset();
    assert(battery_service_init() == ESP_OK);
    prefs.manual = true;
    prefs.automatic = false;
    prefs.threshold = 30;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    _test_observe(70);
    s_now_us += 15LL * 60 * 1000000;
    _test_run_job(30000);
    assert(s_writes == 1);
    assert(battery_service_clear() == ESP_OK);
    s_fail_writes = 1;
    _test_run_job(0);
    assert(s_fail_writes == 0);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();

    assert(battery_service_init() == ESP_OK);
    assert(battery_service_status(&st) == ESP_OK);
    assert(st.prefs.manual && !st.prefs.automatic && st.prefs.threshold == 30);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(usage.selected.samples == 0);
    assert(battery_service_previous_usage(BATTERY_TODAY, &usage) == ESP_ERR_NOT_FOUND);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    _test_reset();
}

static void test_prefs_read_failure_pending_recovery(void)
{
    battery_preferences_t prefs = battery_policy_defaults();
    battery_status_t st;
    battery_usage_t usage;

    _test_seed_old_app();
    assert(battery_service_init() == ESP_OK);
    prefs.track_apps = false;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    s_fail_writes = 1;
    _test_run_job(0);
    assert(s_fail_writes == 0);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();

    const unsigned reads = s_app_reads;
    const unsigned writes = s_writes;
    s_nvs_fail_reads = 2;
    assert(battery_service_init() == ESP_OK);
    assert(battery_service_status(&st) == ESP_ERR_INVALID_STATE);
    assert(battery_service_configure(&prefs, false) == ESP_ERR_INVALID_STATE);
    assert(battery_service_clear() == ESP_ERR_INVALID_STATE);
    assert(battery_service_flush(0) == ESP_ERR_INVALID_STATE);
    battery_service_foreground("during");
    s_now_us += 11LL * 1000000;
    _test_observe(54);
    battery_service_foreground(NULL);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(usage.app_count == 0 && usage.selected.samples == 1);
    _test_run_job(30000);
    assert(s_app_reads == reads && s_writes == writes);
    assert(battery_service_status(&st) == ESP_ERR_INVALID_STATE);

    assert(s_nvs_fail_reads == 0);
    _test_run_job(30000);
    assert(s_app_reads == reads + 1 && s_writes == writes + 1);
    assert(battery_service_status(&st) == ESP_OK && !st.prefs.track_apps);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(_test_app_ms(&usage, "old") == 0 && _test_app_ms(&usage, "during") == 0);
    assert(usage.selected.samples == 2);

    battery_service_display(POWER_MODE_ACTIVE);
    battery_service_foreground("after");
    s_now_us += 60LL * 1000000;
    battery_service_foreground(NULL);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    assert(_test_app_ms(&usage, "after") == 0 && _test_app_ms(&usage, "old") == 0);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    _test_reset();
}

static void test_invalid_stored_prefs_pending_until_fixed(void)
{
    for (int mode = 0; mode < 2; ++mode)
    {
        battery_preferences_t prefs = battery_policy_defaults();
        battery_status_t st;
        battery_usage_t usage;
        _test_seed_old_app();
        assert(battery_service_init() == ESP_OK);
        prefs.manual = true;
        assert(battery_service_configure(&prefs, false) == ESP_OK);
        _test_run_job(0);
        assert(battery_service_deinit() == ESP_OK);
        _test_drop_jobs();
        uint32_t saved;
        assert(nv_storage_get_u32("battery_v1", &saved) == ESP_OK);
        const uint32_t bad = mode == 0 ? (saved & 0x00ffffffU) | 0x02000000U :
                             (saved & ~0x0000ff00U) | (12U << 8);
        assert(nv_storage_set_u32("battery_v1", bad) == ESP_OK);

        assert(battery_service_init() == ESP_OK);
        assert(battery_service_status(&st) == ESP_ERR_INVALID_STATE);
        assert(battery_service_clear() == ESP_ERR_INVALID_STATE);
        assert(!battery_service_saving());
        battery_service_foreground("during");
        s_now_us += 10LL * 1000000;
        assert(nv_storage_set_u32("battery_v1", saved) == ESP_OK);
        _test_run_job(30000);
        assert(battery_service_status(&st) == ESP_OK && st.prefs.track_apps);
        assert(battery_service_saving());
        assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
        assert(_test_app_ms(&usage, "old") == 60000 && _test_app_ms(&usage, "during") == 0);
        s_now_us += 7LL * 1000000;
        assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
        assert(_test_app_ms(&usage, "during") == 7000);
        assert(battery_service_deinit() == ESP_OK);
        _test_drop_jobs();
        _test_reset();
    }
}

int main(void)
{
    battery_preferences_t prefs = battery_policy_defaults();
    battery_status_t st;
    battery_usage_t usage;
    _test_reset();
    assert(battery_service_init() == ESP_OK);
    assert(battery_service_status(&st) == ESP_OK && st.prefs.automatic && !st.saving);
    _test_observe(72);
    battery_service_display(POWER_MODE_ACTIVE);
    battery_service_foreground("demo_app");
    s_now_us += 60LL * 1000000;
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK);
    unsigned apps = 0;
    for (unsigned i = 0; i < usage.app_count; ++i)
    {
        if (!strcmp(usage.apps[i].id, "demo_app"))
        {
            ++apps;
            assert(usage.apps[i].milliseconds >= 50000);
        }
    }
    assert(apps == 1);
    for (int i = 0; i < 3; ++i)
    {
        _test_observe(10);
    }
    assert(battery_service_saving());
    assert(battery_service_status(&st) == ESP_OK && st.automatic);
    prefs.automatic = false;
    prefs.manual = true;
    unsigned before = s_writes;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    assert(battery_service_saving() && s_writes == before);
    _test_run_job(0);
    assert(s_writes == before && battery_service_status(&st) == ESP_OK && !st.save_pending);
    s_now_us += 15LL * 60 * 1000000;
    _test_run_job(30000);
    assert(s_writes > before && battery_service_status(&st) == ESP_OK && !st.save_pending);

    s_fail_writes = 1;
    prefs.threshold = 30;
    s_full_once = true;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    assert(battery_service_status(&st) == ESP_OK && st.save_pending);
    assert(!s_full_once);
    before = s_writes;
    s_now_us += 15LL * 60 * 1000000;
    _test_run_job(30000);
    assert(s_writes == before && battery_service_status(&st) == ESP_OK && st.save_failed && st.save_pending);
    s_now_us += 30000000;
    _test_run_job(30000);
    assert(s_writes == before + 1 && battery_service_status(&st) == ESP_OK && !st.save_failed && !st.save_pending);

    prefs.track_apps = false;
    assert(battery_service_configure(&prefs, false) == ESP_OK);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK && usage.app_count == 0);
    _test_run_job(0);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    assert(battery_service_init() == ESP_OK);
    assert(battery_service_status(&st) == ESP_OK && st.prefs.manual);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK && usage.app_count == 0);
    assert(usage.selected.samples == 4 && st.prefs.threshold == 30 && !st.prefs.track_apps);
    assert(battery_service_clear() == ESP_OK);
    _test_run_job(0);
    assert(battery_service_deinit() == ESP_OK);
    _test_drop_jobs();
    assert(battery_service_init() == ESP_OK);
    assert(battery_service_usage(BATTERY_TODAY, &usage) == ESP_OK && usage.selected.samples == 0);
    assert(battery_service_status(&st) == ESP_OK && st.prefs.manual);
    assert(battery_service_deinit() == ESP_OK);
    assert(battery_service_reset_preferences() == ESP_OK);
    assert(battery_service_reset_preferences() == ESP_OK);
    assert(battery_service_init() == ESP_OK && !battery_service_saving());
    assert(battery_service_deinit() == ESP_OK);
    _test_reset();
    test_failed_startup_read_retry();
    test_unreadable_archive_clear();
    test_app_tracking_privacy_unavailable_archive();
    test_app_tracking_privacy_failed_disable_save();
    test_undated_previous_window_and_time_change();
    test_clear_failed_write_restart_keeps_empty_and_prefs();
    test_prefs_read_failure_pending_recovery();
    test_invalid_stored_prefs_pending_until_fixed();
    puts("ok");
    return 0;
}
