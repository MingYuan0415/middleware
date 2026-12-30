#define DBG_TAG "battery"
#include "mt_log.h"

#include "battery_service.h"
#include "battery_history.h"
#include "app_storage.h"
#include "chore_service.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nv_storage.h"
#include "nvs.h"
#include "time_service.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
    #include "esp_heap_caps.h"
#endif

#define BATTERY_KEY "battery_v1"
#define BATTERY_OWNER "battery"
#define BATTERY_HISTORY_KEY "usage"
#define BATTERY_FORMAT 0x01000000U
#define BATTERY_PURGE_APPS (1U << 5)
#define BATTERY_PURGE_ALL (1U << 6)
#define BATTERY_SAVE_MS (15 * 60 * 1000)
#define BATTERY_CHECK_MS 30000U

_Static_assert(sizeof(battery_checkpoint_t) <= 16384, "app_storage payload size");

typedef struct battery_context
{
    battery_history_t history;
    battery_checkpoint_t staging;
    battery_offline_t previous;
    battery_policy_t policy;
    SemaphoreHandle_t mutex;
    chore_service_handle_t periodic;
    /* One immediate job may still be writing as its successor is queued. */
    chore_service_handle_t immediate[2];
    unsigned next_job;
    bool submitting;
    bool policy_pending;
    bool load_pending;
    uint32_t purge;
    bool sampled;
    int64_t next_save_ms;
    uint32_t preference_generation;
    uint32_t archive_generation;
    bool prefs_pending;
    bool archive_pending;
    bool queued;
    bool prefs_error;
    bool archive_error;
    bool awaiting_sample;
} battery_context_t;

static _Atomic(battery_context_t *) s_battery;
static atomic_bool s_saving;

static int64_t _battery_now(void)
{
    return esp_timer_get_time() / 1000;
}

static uint32_t _battery_encode(const battery_preferences_t *prefs)
{
    return BATTERY_FORMAT | ((uint32_t)prefs->threshold << 8) |
           (prefs->manual ? 1U : 0U) | (prefs->automatic ? 2U : 0U) |
           (prefs->low_alert ? 4U : 0U) | (prefs->full_alert ? 8U : 0U) |
           (prefs->track_apps ? 16U : 0U);
}

/* Only a missing key means first use. A failed read might conceal an
 * opt-out or a pending deletion. Keep app tracking and archive I/O off
 * until startup or the single storage worker can read the preferences. */
static bool _battery_load_policy(battery_context_t *b)
{
    uint32_t bits = 0;
    const esp_err_t result = nv_storage_get_u32(BATTERY_KEY, &bits);
    battery_preferences_t prefs = battery_policy_defaults();
    if (result == ESP_OK)
    {
        prefs = (battery_preferences_t)
        {
            .threshold = (uint8_t)(bits >> 8),
            .manual = (bits & 1U) != 0,
            .automatic = (bits & 2U) != 0,
            .low_alert = (bits & 4U) != 0,
            .full_alert = (bits & 8U) != 0,
            .track_apps = (bits & 16U) != 0,
        };
    }
    else if (result != ESP_ERR_NVS_NOT_FOUND)
    {
        return false;
    }

    battery_policy_t policy;
    battery_policy_init(&policy, &prefs);
    const uint32_t purge_mask = BATTERY_PURGE_APPS | BATTERY_PURGE_ALL;
    if (result == ESP_OK && _battery_encode(&policy.prefs) != (bits & ~purge_mask))
    {
        return false;
    }
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    b->policy = policy;
    b->purge = result == ESP_OK ? bits & purge_mask : 0;
    b->archive_pending = b->purge != 0;
    b->load_pending = !(b->purge & BATTERY_PURGE_ALL);
    battery_history_track(&b->history, _battery_now(), policy.prefs.track_apps);
    b->policy_pending = false;
    xSemaphoreGive(b->mutex);
    return true;
}

/* Hold the history mutex only when the requested policy is available. */
static bool _battery_lock_policy(battery_context_t *b)
{
    if (!b)
    {
        return false;
    }
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    if (b->policy_pending)
    {
        xSemaphoreGive(b->mutex);
        return false;
    }
    return true;
}

esp_err_t battery_service_reset_preferences(void)
{
    const esp_err_t result = nv_storage_erase_key(BATTERY_KEY);
    return result == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : result;
}

/* Local civil time is used only to label buckets. Elapsed intervals always
 * use the monotonic clock, including before time sync or across corrections. */
static int64_t _battery_clock(void)
{
    struct tm local;
    if (time_service_get_quality() == TIME_SERVICE_QUALITY_INVALID ||
            time_service_get_local(&local) != ESP_OK || local.tm_year < 100 || local.tm_year >= 200)
    {
        return 0;
    }
    const int previous = local.tm_year + 1899;
    const int64_t days = (previous - 1969) * 365 + previous / 4 - previous / 100 +
                         previous / 400 - (1969 / 4 - 1969 / 100 + 1969 / 400) + local.tm_yday;
    return (((days * 24 + local.tm_hour) * 60 + local.tm_min) * 60 + local.tm_sec) * 1000;
}

/* Only startup and the single chore worker use staging. Keep new samples
 * relative during a read failure, so retrying cannot overwrite older days.
 * Only an explicit clear may replace an unreadable or newer archive. */
static void _battery_restore(battery_context_t *b)
{
    size_t size = 0;
    const esp_err_t result = app_storage_read(BATTERY_OWNER, BATTERY_HISTORY_KEY,
        &b->staging, sizeof(b->staging), &size);
    const bool extended = size == sizeof(b->staging);
    const bool valid = result == ESP_OK &&
                       (size == sizeof(b->staging.dated) ||
                        (extended && battery_offline_valid(&b->staging.offline))) &&
                       battery_archive_valid(&b->staging.dated);
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    if (b->load_pending && (valid || result == ESP_ERR_NOT_FOUND))
    {
        if (valid)
        {
            b->history.saved = b->staging.dated;
            if (extended)
            {
                b->previous = b->staging.offline;
            }
            if (!b->history.track_apps || (b->purge & BATTERY_PURGE_APPS))
            {
                /* An opt-out while a read was pending applies to the old
                 * checkpoint even if tracking was subsequently enabled. */
                memset(b->history.saved.apps, 0, sizeof(b->history.saved.apps));
                memset(b->previous.archive.apps, 0, sizeof(b->previous.archive.apps));
            }
        }
        b->load_pending = false;
    }
    xSemaphoreGive(b->mutex);
}

static void _battery_save(const chore_service_cancel_token_t *cancel, battery_context_t *b, bool immediate)
{
    if (chore_service_cancel_pending(cancel))
    {
        return;
    }
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    if (immediate)
    {
        b->queued = false;
    }
    const bool retry_policy = b->policy_pending;
    xSemaphoreGive(b->mutex);
    if (retry_policy && !_battery_load_policy(b))
    {
        return;
    }
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    const bool restore = b->load_pending;
    atomic_store(&s_saving, battery_policy_active(&b->policy));
    xSemaphoreGive(b->mutex);
    if (restore)
    {
        _battery_restore(b);
    }
    const int64_t clock = _battery_clock();
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    const int64_t now = _battery_now();
    if (clock && !b->load_pending)
    {
        battery_history_sync(&b->history, now, clock);
    }
    const bool prefs = b->prefs_pending;
    const uint32_t bits = _battery_encode(&b->policy.prefs);
    const uint32_t purge = b->purge;
    const uint32_t pref_generation = b->preference_generation;
    const uint32_t archive_generation = b->archive_generation;
    const bool archive = !b->load_pending && (b->archive_pending || now >= b->next_save_ms);
    size_t size = sizeof(b->staging.dated);
    if (archive)
    {
        battery_history_advance(&b->history, now);
        b->staging.dated = b->history.saved;
        if (!b->history.dated && b->sampled)
        {
            b->staging.offline.archive = b->history.relative;
            b->staging.offline.end_ms = b->history.last_ms + b->history.offset_ms;
            size = sizeof(b->staging);
        }
        else if (!b->history.dated && b->previous.end_ms)
        {
            b->staging.offline = b->previous;
            size = sizeof(b->staging);
        }
    }
    xSemaphoreGive(b->mutex);

    /* A single chore worker owns the staging copy. Neither storage API is
     * called under the history mutex or from a power/UI callback. */
    /* A durable deletion marker keeps old app identifiers hidden across
     * failed archive writes, rapid re-enabling and a reboot mid-save. */
    esp_err_t pref_result = prefs ? nv_storage_set_u32(BATTERY_KEY, bits | purge) : ESP_OK;
    const esp_err_t archive_result = archive ?
                                     app_storage_write(BATTERY_OWNER, BATTERY_HISTORY_KEY, &b->staging, size) : ESP_OK;
    const bool purged = purge && archive && archive_result == ESP_OK;
    if (purged)
    {
        pref_result = nv_storage_set_u32(BATTERY_KEY, bits);
    }
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    if ((prefs || purged) && pref_generation == b->preference_generation)
    {
        b->prefs_error = pref_result != ESP_OK;
        b->prefs_pending = b->prefs_error;
    }
    if (archive && archive_generation == b->archive_generation)
    {
        if (purged)
        {
            b->purge = 0;
        }
        b->archive_error = archive_result != ESP_OK;
        b->archive_pending = b->archive_error;
        b->next_save_ms = now + BATTERY_SAVE_MS;
    }
    xSemaphoreGive(b->mutex);
    if (pref_result != ESP_OK || archive_result != ESP_OK)
    {
        LOG_W("save deferred: preferences=%d history=%d", (int)pref_result, (int)archive_result);
    }
}

static void _battery_check(const chore_service_cancel_token_t *cancel, void *arg)
{
    _battery_save(cancel, arg, false);
}

static void _battery_store(const chore_service_cancel_token_t *cancel, void *arg)
{
    _battery_save(cancel, arg, true);
}

/* Called with the history mutex. Never submit under that mutex: submitting
 * may switch directly to the chore worker. A full queue is retried at the
 * next periodic check. */
static esp_err_t _battery_schedule(battery_context_t *b, bool archive)
{
    if (archive)
    {
        ++b->archive_generation;
        b->archive_pending = true;
    }
    if (b->queued || b->submitting)
    {
        return ESP_OK;
    }
    b->queued = true;
    b->submitting = true;
    xSemaphoreGive(b->mutex);
    const chore_service_job_t job = {.run = _battery_store, .arg = b};
    chore_service_handle_t handle = {0};
    const esp_err_t result = chore_service_submit(&job, &handle);
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    b->submitting = false;
    if (result == ESP_OK)
    {
        b->immediate[b->next_job] = handle;
        b->next_job ^= 1U;
    }
    else
    {
        b->queued = false;
    }
    return result;
}

esp_err_t battery_service_init(void)
{
    if (atomic_load(&s_battery))
    {
        return ESP_ERR_INVALID_STATE;
    }
#ifdef ESP_PLATFORM
    battery_context_t *b = heap_caps_calloc(1, sizeof(*b), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    battery_context_t *b = calloc(1, sizeof(*b));
#endif
    if (!b)
    {
        return ESP_ERR_NO_MEM;
    }
    b->mutex = xSemaphoreCreateMutex();
    if (!b->mutex)
    {
        free(b);
        return ESP_ERR_NO_MEM;
    }
    const int64_t now = _battery_now();
    battery_history_init(&b->history, now, false);
    b->policy_pending = true;
    if (!_battery_load_policy(b))
    {
        LOG_W("preferences unavailable, deferring app tracking and history restore");
    }
    if (b->load_pending)
    {
        _battery_restore(b);
    }
    if (b->load_pending)
    {
        LOG_W("history read pending, retaining stored archive");
    }
    else if (!b->policy_pending)
    {
        battery_history_sync(&b->history, _battery_now(), _battery_clock());
    }
    b->next_save_ms = now + BATTERY_SAVE_MS;
    const chore_service_job_t job =
    {
        .run = _battery_check,
        .arg = b,
        .delay_ms = BATTERY_CHECK_MS,
        .period_ms = BATTERY_CHECK_MS,
    };
    const esp_err_t result = chore_service_submit(&job, &b->periodic);
    if (result != ESP_OK)
    {
        vSemaphoreDelete(b->mutex);
        free(b);
        return result;
    }
    atomic_store(&s_saving, battery_policy_active(&b->policy));
    atomic_store(&s_battery, b);
    return ESP_OK;
}

esp_err_t battery_service_deinit(void)
{
    battery_context_t *b = s_battery;
    if (!b)
    {
        return ESP_OK;
    }
    esp_err_t result = chore_service_cancel(&b->periodic, CHORE_SERVICE_WAIT_FOREVER);
    for (unsigned i = 0; i < 2 && result == ESP_OK; ++i)
    {
        if (b->immediate[i].generation)
        {
            result = chore_service_cancel(&b->immediate[i], CHORE_SERVICE_WAIT_FOREVER);
        }
    }
    if (result == ESP_OK)
    {
        s_battery = NULL;
        atomic_store(&s_saving, false);
        vSemaphoreDelete(b->mutex);
        free(b);
    }
    return result;
}

void battery_service_observe(const power_service_snapshot_t *sample)
{
    battery_context_t *b = s_battery;
    if (!b || !sample)
    {
        return;
    }
    const battery_observation_t obs =
    {
        .valid = sample->valid,
        .percent = sample->info.battery_percent,
        .charging = sample->info.is_charging,
        .discharging = sample->info.is_discharging,
        .external = sample->info.is_vbus_connected,
        .full = sample->info.battery_full,
    };
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    if (!b->policy_pending)
    {
        battery_policy_sample(&b->policy, obs);
    }
    b->sampled |= sample->valid && obs.percent >= 0 && obs.percent <= 100;
    b->awaiting_sample = false;
    atomic_store(&s_saving, battery_policy_active(&b->policy));
    battery_history_sample(&b->history, _battery_now(), sample);
    xSemaphoreGive(b->mutex);
}

void battery_service_time_changed(void)
{
    battery_context_t *b = s_battery;
    if (b)
    {
        xSemaphoreTake(b->mutex, portMAX_DELAY);
        (void)_battery_schedule(b, false);
        xSemaphoreGive(b->mutex);
    }
}

void battery_service_foreground(const char *app_id)
{
    battery_context_t *b = s_battery;
    if (b)
    {
        xSemaphoreTake(b->mutex, portMAX_DELAY);
        battery_history_app(&b->history, _battery_now(), app_id);
        xSemaphoreGive(b->mutex);
    }
}

void battery_service_display(power_mode_t mode)
{
    battery_context_t *b = s_battery;
    if (b)
    {
        xSemaphoreTake(b->mutex, portMAX_DELAY);
        if (mode == POWER_MODE_ACTIVE && b->history.mode == POWER_MODE_SCREEN_OFF)
        {
            b->awaiting_sample = true;
        }
        battery_history_display(&b->history, _battery_now(), mode);
        xSemaphoreGive(b->mutex);
    }
}

void battery_service_sleep(int64_t sleep_us)
{
    battery_context_t *b = s_battery;
    if (b)
    {
        xSemaphoreTake(b->mutex, portMAX_DELAY);
        battery_history_sleep(&b->history, _battery_now(), sleep_us / 1000);
        xSemaphoreGive(b->mutex);
    }
}

bool battery_service_saving(void)
{
    return atomic_load(&s_saving);
}

esp_err_t battery_service_status(battery_status_t *status)
{
    battery_context_t *b = s_battery;
    if (!status || !_battery_lock_policy(b))
    {
        return !status ? ESP_ERR_INVALID_ARG : ESP_ERR_INVALID_STATE;
    }
    *status = (battery_status_t)
    {
        .prefs = b->policy.prefs,
        .saving = battery_policy_active(&b->policy),
        .automatic = b->policy.automatic_active && !b->policy.prefs.manual,
        .suppressed = b->policy.suppressed,
        .dated = b->history.dated,
        .previous_available = b->previous.end_ms != 0,
        .history_unavailable = b->load_pending,
        .save_pending = b->prefs_pending || b->archive_pending,
        .save_failed = b->prefs_error || b->archive_error,
        .alert = b->awaiting_sample ? BATTERY_ALERT_NONE : b->policy.pending,
        .condition = b->awaiting_sample ? BATTERY_ALERT_NONE : b->policy.condition,
        .percent = b->policy.last.valid ? b->policy.last.percent : -1,
    };
    xSemaphoreGive(b->mutex);
    return ESP_OK;
}

esp_err_t battery_service_configure(const battery_preferences_t *prefs, bool manual_off)
{
    battery_context_t *b = s_battery;
    if (!prefs || !_battery_lock_policy(b))
    {
        return !prefs ? ESP_ERR_INVALID_ARG : ESP_ERR_INVALID_STATE;
    }
    const uint32_t before = _battery_encode(&b->policy.prefs);
    const bool changed = prefs->track_apps != b->policy.prefs.track_apps;
    if (!battery_policy_configure(&b->policy, prefs, manual_off))
    {
        xSemaphoreGive(b->mutex);
        return ESP_ERR_INVALID_ARG;
    }
    atomic_store(&s_saving, battery_policy_active(&b->policy));
    if (changed)
    {
        battery_history_track(&b->history, _battery_now(), prefs->track_apps);
        if (!prefs->track_apps)
        {
            b->purge |= BATTERY_PURGE_APPS;
            memset(b->previous.archive.apps, 0, sizeof(b->previous.archive.apps));
        }
    }
    if (before != _battery_encode(prefs))
    {
        ++b->preference_generation;
        b->prefs_pending = true;
        (void)_battery_schedule(b, changed && !prefs->track_apps);
    }
    xSemaphoreGive(b->mutex);
    return ESP_OK;
}

void battery_service_ack(battery_alert_t alert)
{
    battery_context_t *b = s_battery;
    if (b)
    {
        xSemaphoreTake(b->mutex, portMAX_DELAY);
        battery_policy_ack(&b->policy, alert);
        xSemaphoreGive(b->mutex);
    }
}

esp_err_t battery_service_usage(int day, battery_usage_t *usage)
{
    battery_context_t *b = s_battery;
    if (!usage || day < BATTERY_ALL_DAYS || day >= BATTERY_DAYS)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!b)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    battery_history_usage(&b->history, _battery_now(), day, usage);
    xSemaphoreGive(b->mutex);
    return ESP_OK;
}

esp_err_t battery_service_previous_usage(int day, battery_usage_t *usage)
{
    battery_context_t *b = s_battery;
    if (!usage || day < BATTERY_ALL_DAYS || day >= BATTERY_DAYS)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!b)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(b->mutex, portMAX_DELAY);
    const bool available = b->previous.end_ms != 0;
    if (available)
    {
        battery_offline_usage(&b->previous, day, usage);
    }
    xSemaphoreGive(b->mutex);
    return available ? ESP_OK : ESP_ERR_NOT_FOUND;
}

esp_err_t battery_service_clear(void)
{
    battery_context_t *b = s_battery;
    if (!_battery_lock_policy(b))
    {
        return ESP_ERR_INVALID_STATE;
    }
    b->load_pending = false;
    b->purge = BATTERY_PURGE_ALL;
    ++b->preference_generation;
    b->prefs_pending = true;
    b->sampled = false;
    memset(&b->previous, 0, sizeof(b->previous));
    battery_history_clear(&b->history, _battery_now());
    (void)_battery_schedule(b, true);
    xSemaphoreGive(b->mutex);
    return ESP_OK;
}

esp_err_t battery_service_flush(uint32_t timeout_ms)
{
    battery_context_t *b = s_battery;
    if (!_battery_lock_policy(b))
    {
        return ESP_ERR_INVALID_STATE;
    }
    const int64_t deadline = _battery_now() + timeout_ms;
    esp_err_t result = _battery_schedule(b, true);
    while (result == ESP_OK && (b->archive_pending || b->prefs_pending))
    {
        xSemaphoreGive(b->mutex);
        if (_battery_now() >= deadline)
        {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
        xSemaphoreTake(b->mutex, portMAX_DELAY);
        if (!b->queued && (b->archive_error || b->prefs_error || b->load_pending))
        {
            result = ESP_FAIL;
        }
    }
    xSemaphoreGive(b->mutex);
    return result;
}
