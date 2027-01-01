#define DBG_TAG "weather_service"
#include "mt_log.h"

#include "weather_service.h"
#include "weather_service_internal.h"
#include "network_service.h"
#include "nv_storage.h"
#include "nvs.h"

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef WEATHER_SERVICE_TESTING
    #include "weather_service_test_hooks.h"
#endif

EVENT_BUS_DEFINE_ID(WEATHER_SERVICE_MSG);

#define WEATHER_PHONE_KEY "weather.point"
#define WEATHER_PHONE_VERSION 1U
#define WEATHER_PHONE_INTERVAL_MS INT64_C(300000)
#define WEATHER_CMD_LOCATION (UINT32_C(1) << 6)
#define WEATHER_CMD_NETWORK (UINT32_C(1) << 0)
#define WEATHER_CMD_REFRESH (UINT32_C(1) << 1)
#define WEATHER_CMD_SUSPEND (UINT32_C(1) << 2)
#define WEATHER_CMD_RESUME  (UINT32_C(1) << 3)
#define WEATHER_CMD_STOP    (UINT32_C(1) << 4)
#define WEATHER_CMD_TIME    (UINT32_C(1) << 5)

#define WEATHER_EVENT_PAUSED  (UINT32_C(1) << 0)
#define WEATHER_EVENT_STOPPED (UINT32_C(1) << 1)

#define WEATHER_LOCATION_MAX_AGE_SECONDS (30 * 24 * 60 * 60)
#define WEATHER_CACHE_WRITE_MIN_MS        (INT64_C(5) * 60 * 1000)
#define WEATHER_HTTP_TIMEOUT_MS           12000U
#define WEATHER_LOCATION_RESPONSE_LIMIT   (8U * 1024U)
#define WEATHER_LOCATION_STABILIZE_MIN_MS 2400U
#define WEATHER_LOCATION_STABILIZE_RANGE_MS 1200U
#define WEATHER_STACK_WARNING_BYTES       2048U

#define WEATHER_CURRENT_MAX_STALE_SECONDS (6 * 60 * 60)
#define WEATHER_ALERTS_MAX_STALE_SECONDS  (1 * 60 * 60)
#define WEATHER_HOURLY_MAX_STALE_SECONDS  (12 * 60 * 60)
#define WEATHER_DAILY_MAX_STALE_SECONDS   (48 * 60 * 60)

typedef struct weather_snapshot_node
{
    atomic_uint references;
    bool phone_source;
    weather_service_snapshot_t snapshot;
} weather_snapshot_node_t;

typedef struct weather_runtime_config
{
    char server_base_url[192];
    char device_token[256];
    char cache_directory[128];
    uint32_t task_priority;
    uint32_t refresh_seconds[WEATHER_SERVICE_KIND_COUNT];
    uint32_t manual_refresh_min_seconds;
    bool allow_private_http;
    bool configured;
} weather_runtime_config_t;

typedef struct weather_service_context
{
    weather_runtime_config_t config;
    SemaphoreHandle_t mutex;
    EventGroupHandle_t events;
    TaskHandle_t worker;
    weather_snapshot_node_t *current;
    /* Owned only while switching between phone points. Never staged or cached. */
    weather_snapshot_node_t *previous_phone;
    weather_service_status_snapshot_t status;
    uint64_t network_session;
    uint64_t location_state_session;
    uint64_t located_session;
    uint64_t pending_scope_session;
    weather_service_location_t session_location;
    weather_phone_location_t phone;
    int64_t next_phone_change_ms;
    int64_t phone_due_ms;
    uint64_t cache_sequence;
    bool cache_sequence_known;
    int64_t next_due_ms[WEATHER_SERVICE_KIND_COUNT];
    int64_t retry_due_ms[WEATHER_SERVICE_KIND_COUNT];
    int64_t account_retry_due_ms;
    int64_t location_retry_due_ms;
    int64_t internal_retry_due_ms;
    int64_t location_stabilize_due_ms;
    uint8_t retry_attempt[WEATHER_SERVICE_KIND_COUNT];
    uint8_t location_retry_attempt;
    uint8_t internal_retry_attempt;
    int64_t last_manual_refresh_ms;
    int64_t last_cache_write_ms;
    uint32_t route_generation;
    uint32_t minimum_stack_remaining;
    atomic_bool initialized;
    uint64_t lifecycle_epoch;
    bool worker_stop_requested;
    bool network_ready;
    bool suspended;
    bool stopping;
    bool force_refresh;
    bool cache_dirty;
    bool location_auth_error;
    bool pending_scope_attempted;
    uint8_t drift_attempt;
    int64_t status_retry_due_ms;
#ifdef WEATHER_SERVICE_TESTING
    uint32_t worker_wait_ms;
    unsigned worker_wait_count;
#endif
} weather_service_context_t;

static weather_service_context_t s_weather;
static SemaphoreHandle_t s_lifecycle_mutex;
static atomic_uint s_lifecycle_mutex_state;
static atomic_uint s_lifecycle_users;
static atomic_uint s_lifecycle_state;

#define WEATHER_LIFECYCLE_OFFLINE       0U
#define WEATHER_LIFECYCLE_READY         1U
#define WEATHER_LIFECYCLE_STOPPING      2U
#define WEATHER_LIFECYCLE_CLEANUP_PENDING 3U

#define WEATHER_LIFECYCLE_MUTEX_UNINIT      0U
#define WEATHER_LIFECYCLE_MUTEX_INITIALIZING 1U
#define WEATHER_LIFECYCLE_MUTEX_READY       2U
#define WEATHER_LIFECYCLE_MUTEX_FAILED      3U

static bool _weather_is_initialized(void)
{
    return atomic_load_explicit(&s_weather.initialized, memory_order_acquire);
}

static SemaphoreHandle_t _weather_lifecycle_mutex_get(void)
{
    for (;;)
    {
        unsigned state = atomic_load_explicit(&s_lifecycle_mutex_state,
                                              memory_order_acquire);
        if (state == WEATHER_LIFECYCLE_MUTEX_READY)
        {
            return s_lifecycle_mutex;
        }
        if (state == WEATHER_LIFECYCLE_MUTEX_FAILED)
        {
            return NULL;
        }
        if (state == WEATHER_LIFECYCLE_MUTEX_UNINIT &&
                atomic_compare_exchange_strong_explicit(
                    &s_lifecycle_mutex_state, &state,
                    WEATHER_LIFECYCLE_MUTEX_INITIALIZING,
                    memory_order_acq_rel, memory_order_acquire))
        {
            SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
            s_lifecycle_mutex = mutex;
            atomic_store_explicit(
                &s_lifecycle_mutex_state,
                mutex == NULL ? WEATHER_LIFECYCLE_MUTEX_FAILED :
                WEATHER_LIFECYCLE_MUTEX_READY,
                memory_order_release);
            return mutex;
        }
        vTaskDelay(1);
    }
}

static uint8_t _weather_lifecycle_state_get(void)
{
    return (uint8_t)atomic_load_explicit(&s_lifecycle_state,
                                         memory_order_acquire);
}

static void _weather_lifecycle_state_set(uint8_t state)
{
    atomic_store_explicit(&s_lifecycle_state, state, memory_order_release);
}

static bool _weather_lifecycle_lock(bool require_initialized)
{
    SemaphoreHandle_t mutex = _weather_lifecycle_mutex_get();
    if (mutex == NULL || xSemaphoreTake(mutex, portMAX_DELAY) != pdTRUE)
    {
        return false;
    }
    const bool admitted = !require_initialized ||
                          (_weather_is_initialized() &&
                           _weather_lifecycle_state_get() ==
                           WEATHER_LIFECYCLE_READY);
    if (admitted)
    {
        atomic_fetch_add_explicit(&s_lifecycle_users, 1U, memory_order_acq_rel);
    }
    (void)xSemaphoreGive(mutex);
    return admitted;
}

static bool _weather_lifecycle_enter(void)
{
    return _weather_lifecycle_lock(true);
}

static void _weather_lifecycle_leave(void)
{
    (void)atomic_fetch_sub_explicit(&s_lifecycle_users, 1U,
                                    memory_order_acq_rel);
}

static bool _weather_lifecycle_quiescent(void)
{
    return atomic_load_explicit(&s_lifecycle_users, memory_order_acquire) == 0U;
}

static bool _weather_lifecycle_wait(uint32_t timeout_ms,
                                    TickType_t started)
{
    while (!_weather_lifecycle_quiescent())
    {
        const uint64_t elapsed_ms =
            (uint64_t)(uint32_t)(xTaskGetTickCount() - started) * 1000U /
            configTICK_RATE_HZ;
        if (timeout_ms != WEATHER_SERVICE_WAIT_FOREVER &&
                elapsed_ms >= timeout_ms)
        {
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

static uint32_t _weather_timeout_remaining(uint32_t timeout_ms,
        TickType_t started)
{
    if (timeout_ms == WEATHER_SERVICE_WAIT_FOREVER)
    {
        return WEATHER_SERVICE_WAIT_FOREVER;
    }
    const uint64_t elapsed_ms =
        (uint64_t)(uint32_t)(xTaskGetTickCount() - started) * 1000U /
        configTICK_RATE_HZ;
    return elapsed_ms >= timeout_ms ? 0U :
           (uint32_t)(timeout_ms - elapsed_ms);
}

static TickType_t _weather_timeout_ticks(uint32_t timeout_ms)
{
    if (timeout_ms == WEATHER_SERVICE_WAIT_FOREVER)
    {
        return portMAX_DELAY;
    }
    uint64_t ticks = ((uint64_t)timeout_ms * configTICK_RATE_HZ + 999U) /
                     1000U;
    if (timeout_ms > 0U && ticks == 0U)
    {
        ticks = 1U;
    }
    if (ticks >= portMAX_DELAY)
    {
        ticks = portMAX_DELAY - 1U;
    }
    return (TickType_t)ticks;
}

static weather_snapshot_node_t *_weather_node_new(
    const weather_service_snapshot_t *source)
{
    weather_snapshot_node_t *node = heap_caps_calloc(
                                        1U, sizeof(*node),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (node != NULL)
    {
        atomic_init(&node->references, 1U);
        if (source != NULL)
        {
            node->snapshot = *source;
        }
    }
    return node;
}

static void _weather_node_release(weather_snapshot_node_t *node)
{
    if (node != NULL &&
            atomic_fetch_sub_explicit(&node->references, 1U,
                                      memory_order_acq_rel) == 1U)
    {
        heap_caps_free(node);
    }
}

static weather_snapshot_node_t *_weather_node_from_snapshot(
    const weather_service_snapshot_t *snapshot)
{
    return (weather_snapshot_node_t *)((uint8_t *)snapshot -
                                       offsetof(weather_snapshot_node_t,
                                               snapshot));
}

static bool _weather_status_set(weather_service_state_t state,
                                weather_service_failure_t failure,
                                int64_t retry_due_ms)
{
    if (s_weather.mutex == NULL)
    {
        return false;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (s_weather.stopping)
    {
        xSemaphoreGive(s_weather.mutex);
        return false;
    }
    /* retry_after_seconds is a live countdown, not a new UI state. Publishing
     * every decrement makes every subscribed page rebuild once per second
     * while an account limit is active. Keep the status copy current for
     * synchronous callers, but notify only when the semantic state changes. */
    bool changed = s_weather.status.state != state ||
                   s_weather.status.failure != failure;
    s_weather.status.state = state;
    s_weather.status.failure = failure;
    s_weather.status_retry_due_ms = retry_due_ms;
    s_weather.status.network_ready = s_weather.network_ready;
    if (s_weather.current != NULL)
    {
        s_weather.status.generation =
            s_weather.current->snapshot.generation;
        s_weather.status.available_mask =
            s_weather.current->snapshot.available_mask;
        s_weather.status.location_reused =
            s_weather.current->snapshot.location.reused;
    }
    xSemaphoreGive(s_weather.mutex);
    return changed;
}

static void _weather_publish(uint32_t changed_mask)
{
    weather_service_event_t event;
    if (s_weather.mutex == NULL)
    {
        return;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (s_weather.stopping)
    {
        xSemaphoreGive(s_weather.mutex);
        return;
    }
    event = (weather_service_event_t)
    {
        .generation = s_weather.status.generation,
        .changed_mask = changed_mask,
        .state = s_weather.status.state,
        .failure = s_weather.status.failure,
    };
    xSemaphoreGive(s_weather.mutex);
    _Static_assert(sizeof(event) <= EVENT_BUS_MAX_UI_PAYLOAD_SIZE,
                   "weather snapshot exceeds the UI payload capacity");
    esp_err_t result = event_bus_publish(
                           WEATHER_SERVICE_MSG,
                           WEATHER_SERVICE_MSG_SUB_TYPE_SNAPSHOT,
                           &event, sizeof(event),
                           EVENT_BUS_PUBLISH_FLAG_UI_LATEST);
    if (result != ESP_OK)
    {
        LOG_W("snapshot event failed: %s", esp_err_to_name(result));
    }
}

static esp_err_t _weather_swap(weather_snapshot_node_t *node,
                               uint32_t changed_mask, uint64_t session,
                               uint64_t epoch)
{
    weather_snapshot_node_t *previous = NULL;
    bool swapped = false;
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    const bool session_matches = session == 0U ||
                                 (s_weather.network_ready &&
                                  s_weather.network_session == session);
    if (session_matches && s_weather.lifecycle_epoch == epoch &&
            !s_weather.suspended && !s_weather.stopping)
    {
        previous = s_weather.current ? s_weather.current : s_weather.previous_phone;
        s_weather.previous_phone = NULL;
        node->snapshot.generation = s_weather.status.generation + 1U;
        node->phone_source = s_weather.phone.version != 0U;
        s_weather.current = node;
        s_weather.status.generation = node->snapshot.generation;
        s_weather.status.available_mask = node->snapshot.available_mask;
        s_weather.status.location_reused = node->snapshot.location.reused;
        s_weather.cache_dirty = session != 0U && !node->phone_source;
        swapped = true;
    }
    xSemaphoreGive(s_weather.mutex);
    if (!swapped)
    {
        _weather_node_release(node);
        return ESP_ERR_INVALID_STATE;
    }
    _weather_node_release(previous);
    _weather_publish(changed_mask);
    return ESP_OK;
}

static esp_err_t _weather_commit_snapshot(
    const weather_service_snapshot_t *snapshot, uint32_t changed_mask,
    uint64_t session, uint64_t epoch)
{
    weather_snapshot_node_t *node = _weather_node_new(snapshot);
    if (node == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    return _weather_swap(node, changed_mask, session, epoch);
}

static weather_snapshot_node_t *_weather_clone_current(void)
{
    weather_snapshot_node_t *node = NULL;
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (s_weather.current != NULL)
    {
        node = _weather_node_new(&s_weather.current->snapshot);
    }
    else
    {
        node = _weather_node_new(NULL);
    }
    xSemaphoreGive(s_weather.mutex);
    return node;
}

static bool _weather_private_ipv4_url(const char *url)
{
    unsigned first = 0U;
    unsigned second = 0U;
    unsigned third = 0U;
    unsigned fourth = 0U;
    int consumed = 0;
    if (sscanf(url, "http://%u.%u.%u.%u%n", &first, &second, &third,
               &fourth, &consumed) != 4 || first > 255U || second > 255U ||
            third > 255U || fourth > 255U)
    {
        return false;
    }
    if (!(first == 10U || (first == 172U && second >= 16U &&
                           second <= 31U) ||
            (first == 192U && second == 168U)))
    {
        return false;
    }
    if (url[consumed] == '\0')
    {
        return true;
    }
    if (url[consumed] != ':')
    {
        return false;
    }
    unsigned long port = 0UL;
    const char *digits = url + consumed + 1U;
    if (digits[0] == '\0')
    {
        return false;
    }
    for (const char *position = digits; *position != '\0'; ++position)
    {
        if (*position < '0' || *position > '9')
        {
            return false;
        }
        port = port * 10UL + (unsigned long)(*position - '0');
        if (port > 65535UL)
        {
            return false;
        }
    }
    return port != 0UL;
}

static bool _weather_url_has_valid_authority(const char *authority,
        bool allow_path)
{
    if (authority == NULL || authority[0] == '\0' ||
            strchr(authority, '@') != NULL)
    {
        return false;
    }
    const char *path = strchr(authority, '/');
    if (path != NULL && (!allow_path || path == authority))
    {
        return false;
    }
    size_t authority_length = path == NULL ? strlen(authority) :
                              (size_t)(path - authority);
    if (authority_length == 0U)
    {
        return false;
    }
    for (const char *position = authority; *position != '\0'; ++position)
    {
        unsigned char value = (unsigned char) * position;
        if (value <= 0x20U || value == 0x7FU || value == '\\')
        {
            return false;
        }
    }
    return true;
}

static bool _weather_valid_base_url(const char *url, bool allow_private_http)
{
    size_t length = strlen(url);
    if (length == 0U || length >= sizeof(s_weather.config.server_base_url) ||
            strchr(url, '?') != NULL || strchr(url, '#') != NULL)
    {
        return false;
    }
    if (strncmp(url, "https://", 8U) == 0)
    {
        const char *authority = url + 8U;
        const char *path = strchr(authority, '/');
        return _weather_url_has_valid_authority(authority, true) &&
               (path == NULL || strcmp(path, "/") == 0);
    }
    return allow_private_http && _weather_private_ipv4_url(url);
}

static esp_err_t _weather_copy_config(const weather_service_config_t *source,
                                      weather_runtime_config_t *target)
{
    if (source == NULL || target == NULL || source->cache_directory == NULL ||
            source->task_priority == 0U ||
            source->current_refresh_seconds == 0U ||
            source->alerts_refresh_seconds == 0U ||
            source->hourly_refresh_seconds == 0U ||
            source->daily_refresh_seconds == 0U ||
            source->manual_refresh_min_seconds == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    memset(target, 0, sizeof(*target));
    if (strlen(source->cache_directory) >= sizeof(target->cache_directory))
    {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(target->cache_directory, source->cache_directory,
           strlen(source->cache_directory) + 1U);
    target->task_priority = source->task_priority;
    target->refresh_seconds[WEATHER_SERVICE_KIND_CURRENT] =
        source->current_refresh_seconds;
    target->refresh_seconds[WEATHER_SERVICE_KIND_ALERTS] =
        source->alerts_refresh_seconds;
    target->refresh_seconds[WEATHER_SERVICE_KIND_HOURLY] =
        source->hourly_refresh_seconds;
    target->refresh_seconds[WEATHER_SERVICE_KIND_DAILY] =
        source->daily_refresh_seconds;
    target->manual_refresh_min_seconds = source->manual_refresh_min_seconds;
    target->allow_private_http = source->allow_private_http;
    if (source->server_base_url == NULL || source->device_token == NULL ||
            source->server_base_url[0] == '\0' ||
            source->device_token[0] == '\0')
    {
        target->configured = false;
        return ESP_OK;
    }
    if (!_weather_valid_base_url(source->server_base_url,
                                 source->allow_private_http) ||
            strlen(source->device_token) >= sizeof(target->device_token))
    {
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(target->server_base_url, source->server_base_url,
           strlen(source->server_base_url) + 1U);
    memcpy(target->device_token, source->device_token,
           strlen(source->device_token) + 1U);
    target->configured = true;
    return ESP_OK;
}

static const char *_weather_kind_path(weather_service_kind_t kind)
{
    static const char *const paths[WEATHER_SERVICE_KIND_COUNT] =
    {
        "/api/v1/weather/current",
        "/api/v1/weather/alerts",
        "/api/v1/weather/hourly",
        "/api/v1/weather/daily",
    };
    return paths[kind];
}

static esp_err_t _weather_endpoint_url(char *url, size_t url_size,
                                       const char *path)
{
    size_t base_length = strlen(s_weather.config.server_base_url);
    const char *separator = base_length > 0U &&
                            s_weather.config.server_base_url[base_length - 1U] ==
                            '/' ? "" : "/";
    int count = snprintf(url, url_size, "%s%s%s",
                         s_weather.config.server_base_url, separator,
                         path[0] == '/' ? path + 1 : path);
    return count < 0 || (size_t)count >= url_size ? ESP_ERR_INVALID_SIZE :
           ESP_OK;
}

static const char *_weather_kind_name(weather_service_kind_t kind)
{
    static const char *const names[WEATHER_SERVICE_KIND_COUNT] =
    {
        "current",
        "alerts",
        "hourly",
        "daily",
    };
    return names[kind];
}

static size_t _weather_kind_limit(weather_service_kind_t kind)
{
    static const size_t limits[WEATHER_SERVICE_KIND_COUNT] =
    {
        16U * 1024U,
        256U * 1024U,
        64U * 1024U,
        64U * 1024U,
    };
    return limits[kind] < CONFIG_WEATHER_SERVICE_MAX_RESPONSE_BYTES ?
           limits[kind] : CONFIG_WEATHER_SERVICE_MAX_RESPONSE_BYTES;
}

static uint32_t _weather_retry_delay(uint8_t attempt)
{
    static const uint32_t seconds[] = {5U, 15U, 60U, 300U};
    size_t index = attempt < sizeof(seconds) / sizeof(seconds[0]) ? attempt :
                   sizeof(seconds) / sizeof(seconds[0]) - 1U;
    uint32_t base = seconds[index];
    uint32_t spread = base / 5U;
    uint32_t random = weather_service_port_random_u32();
    return base - spread + (spread == 0U ? 0U :
                            random % (spread * 2U + 1U));
}

static int64_t _weather_deadline_after(int64_t now_ms, uint32_t seconds)
{
    int64_t delay_ms = (int64_t)seconds * 1000;
    return now_ms > INT64_MAX - delay_ms ? INT64_MAX : now_ms + delay_ms;
}

static uint32_t _weather_deadline_remaining(int64_t deadline_ms,
        int64_t now_ms)
{
    if (deadline_ms <= now_ms)
    {
        return 0U;
    }
    uint64_t remaining_ms = (uint64_t)(deadline_ms - now_ms);
    uint64_t seconds = (remaining_ms + 999U) / 1000U;
    return seconds > UINT32_MAX ? UINT32_MAX : (uint32_t)seconds;
}

static uint32_t _weather_location_stabilize_delay_ms(void)
{
    return WEATHER_LOCATION_STABILIZE_MIN_MS +
           weather_service_port_random_u32() %
           (WEATHER_LOCATION_STABILIZE_RANGE_MS + 1U);
}

static void _weather_record_stack(const char *checkpoint)
{
#ifdef ESP_PLATFORM
    uint32_t remaining = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
    if (remaining >= s_weather.minimum_stack_remaining)
    {
        return;
    }
    s_weather.minimum_stack_remaining = remaining;
    if (remaining < WEATHER_STACK_WARNING_BYTES)
    {
        LOG_W("worker stack low after %s: %u bytes remaining",
              checkpoint, (unsigned)remaining);
    }
    else
    {
        LOG_D("worker stack minimum after %s: %u bytes remaining",
              checkpoint, (unsigned)remaining);
    }
#else
    (void)checkpoint;
#endif
}

static void _weather_schedule_failure(weather_service_kind_t kind,
                                      int64_t now_ms, uint32_t retry_after)
{
    uint32_t delay = retry_after;
    if (delay == 0U)
    {
        delay = _weather_retry_delay(s_weather.retry_attempt[kind]);
        if (s_weather.retry_attempt[kind] < UINT8_MAX)
        {
            ++s_weather.retry_attempt[kind];
        }
    }
    s_weather.retry_due_ms[kind] = _weather_deadline_after(now_ms, delay);
}

static void _weather_schedule_internal_failure(int64_t now_ms)
{
    uint32_t delay = _weather_retry_delay(s_weather.internal_retry_attempt);
    if (s_weather.internal_retry_attempt < UINT8_MAX)
    {
        ++s_weather.internal_retry_attempt;
    }
    s_weather.internal_retry_due_ms = _weather_deadline_after(now_ms, delay);
    if (_weather_status_set(WEATHER_SERVICE_STATE_ERROR,
                            WEATHER_SERVICE_FAILURE_INTERNAL, s_weather.internal_retry_due_ms))
    {
        _weather_publish(0U);
    }
    LOG_W("internal weather failure; retry in %u seconds", (unsigned)delay);
}

static void _weather_clear_internal_failure(void)
{
    s_weather.internal_retry_due_ms = 0;
    s_weather.internal_retry_attempt = 0U;
}

static bool _weather_should_stop_cycle(void)
{
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    bool stop = s_weather.suspended || s_weather.stopping;
    xSemaphoreGive(s_weather.mutex);
    return stop;
}

static const int64_t s_weather_maximum_age[WEATHER_SERVICE_KIND_COUNT] =
{
    WEATHER_CURRENT_MAX_STALE_SECONDS,
    WEATHER_ALERTS_MAX_STALE_SECONDS,
    WEATHER_HOURLY_MAX_STALE_SECONDS,
    WEATHER_DAILY_MAX_STALE_SECONDS,
};

static const uint32_t s_weather_kind_masks[WEATHER_SERVICE_KIND_COUNT] =
{
    WEATHER_SERVICE_DATA_CURRENT,
    WEATHER_SERVICE_DATA_ALERTS,
    WEATHER_SERVICE_DATA_HOURLY,
    WEATHER_SERVICE_DATA_DAILY,
};

static bool _weather_expired(const weather_service_dataset_meta_t *meta,
                             weather_service_kind_t kind, int64_t now)
{
    const int64_t fetched = meta->fetched_at.epoch_seconds;
    return meta->available && (fetched <= 0 || now < fetched ||
                               now - fetched > s_weather_maximum_age[kind]);
}

static int64_t _weather_expiry_wait_seconds_locked(int64_t now)
{
    const bool previous = s_weather.previous_phone != NULL;
    const weather_snapshot_node_t *node = previous ? s_weather.previous_phone : s_weather.current;
    if (node == NULL)
    {
        return INT64_MAX;
    }
    const weather_service_snapshot_t *snapshot = &node->snapshot;
    const weather_service_dataset_meta_t
    *metadata[WEATHER_SERVICE_KIND_COUNT] =
    {
        &snapshot->current.meta,
        &snapshot->alerts.meta,
        &snapshot->hourly.meta,
        &snapshot->daily.meta,
    };
    int64_t wait = INT64_MAX;
    const unsigned count = previous ? 1U : WEATHER_SERVICE_KIND_COUNT;
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < count; ++kind)
    {
        const weather_service_dataset_meta_t *meta = metadata[kind];
        const bool expired = _weather_expired(meta, kind, now);
        if (previous ? expired : expired != meta->expired)
        {
            return 0;
        }
        const int64_t fetched = meta->fetched_at.epoch_seconds;
        if (!meta->available || fetched <= 0 || now <= 0)
        {
            continue;
        }
        const int64_t remaining = now < fetched ? fetched - now :
                                  s_weather_maximum_age[kind] + 1 - (now - fetched);
        if (remaining > 0 && remaining < wait)
        {
            wait = remaining;
        }
    }
    return wait;
}

static uint32_t _weather_mark_expired(weather_service_snapshot_t *snapshot,
                                      int64_t now)
{
    weather_service_dataset_meta_t *metadata[WEATHER_SERVICE_KIND_COUNT] =
    {
        &snapshot->current.meta,
        &snapshot->alerts.meta,
        &snapshot->hourly.meta,
        &snapshot->daily.meta,
    };
    uint32_t changed_mask = 0U;
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        weather_service_dataset_meta_t *meta = metadata[kind];
        bool expired = _weather_expired(meta, kind, now);
        if (meta->expired != expired)
        {
            meta->expired = expired;
            changed_mask |= s_weather_kind_masks[kind];
        }
    }
    return changed_mask;
}

static bool _weather_transport_retryable(esp_err_t error)
{
    return error != ESP_OK && error != ESP_ERR_INVALID_ARG &&
           error != ESP_ERR_INVALID_SIZE &&
           error != ESP_ERR_INVALID_RESPONSE && error != ESP_ERR_NO_MEM &&
           error != ESP_ERR_INVALID_STATE;
}

static esp_err_t _weather_http_admit(uint64_t session, uint64_t epoch,
                                     weather_phone_location_t *phone,
                                     uint64_t *cancel_generation)
{
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    bool admitted = s_weather.network_ready &&
                    s_weather.network_session == session &&
                    s_weather.lifecycle_epoch == epoch &&
                    !s_weather.suspended && !s_weather.stopping;
    if (admitted)
    {
        *phone = s_weather.phone;
        *cancel_generation = weather_service_port_cancel_generation();
    }
    xSemaphoreGive(s_weather.mutex);
    return admitted ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t _weather_locate(uint64_t session, uint64_t epoch,
                                 weather_service_location_t *location,
                                 weather_service_failure_t *failure)
{
    *failure = WEATHER_SERVICE_FAILURE_LOCATION;
    char url[256];
    esp_err_t result = _weather_endpoint_url(url, sizeof(url),
        "/api/v1/location");
    if (result != ESP_OK)
    {
        return result;
    }
    for (unsigned attempt = 0U; attempt < 2U; ++attempt)
    {
        uint64_t cancel_generation = 0U;
        weather_phone_location_t phone;
        result = _weather_http_admit(session, epoch, &phone, &cancel_generation);
        if (result != ESP_OK)
        {
            break;
        }
        weather_service_http_result_t response = {0};
        LOG_D("location HTTP attempt %u/2", attempt + 1U);
        result = weather_service_port_http_get(
                     url, s_weather.config.device_token,
                     WEATHER_LOCATION_RESPONSE_LIMIT,
                     WEATHER_HTTP_TIMEOUT_MS, cancel_generation,
                     phone.version ? &phone : NULL, NULL,
                     &response);
        bool retryable = _weather_transport_retryable(result) ||
                         (result == ESP_OK && response.status_code >= 500);
        if (result == ESP_OK)
        {
            LOG_D("location HTTP response: status=%d bytes=%u",
                  response.status_code, (unsigned)response.body_size);
            if (response.status_code == 200)
            {
                result = weather_service_parse_location(
                             response.body, response.body_size,
                             weather_service_port_now_seconds(), location);
            }
            else
            {
                if (response.status_code == 401 ||
                        response.status_code == 403)
                {
                    *failure = WEATHER_SERVICE_FAILURE_AUTHENTICATION;
                }
                result = ESP_ERR_INVALID_RESPONSE;
            }
            weather_service_port_http_result_release(&response);
        }
        else
        {
            LOG_W("location HTTP attempt %u failed: %s",
                  attempt + 1U, esp_err_to_name(result));
        }
        if (retryable && attempt == 0U)
        {
            LOG_D("location HTTP immediate retry admitted");
        }
        if (!retryable || attempt != 0U || _weather_should_stop_cycle())
        {
            break;
        }
    }
    return result;
}

static bool _weather_location_usable(const weather_service_location_t *location,
                                     int64_t now)
{
    return location->available && location->acquired_at > 0 && now > 0 &&
           now >= location->acquired_at &&
           now - location->acquired_at <= WEATHER_LOCATION_MAX_AGE_SECONDS;
}

static bool _weather_location_same_identity(
    const weather_service_location_t *left,
    const weather_service_location_t *right)
{
    if (left->location_key[0] != '\0' && right->location_key[0] != '\0')
    {
        return strcmp(left->location_key, right->location_key) == 0;
    }
    /* The district field is a localization artifact the server may add or
       drop independently of the grid, so it must not drive the display
       fallback comparison. */
    return strcmp(left->city, right->city) == 0 &&
           strcmp(left->region, right->region) == 0 &&
           strcmp(left->country, right->country) == 0 &&
           strcmp(left->timezone, right->timezone) == 0 &&
           strcmp(left->provider, right->provider) == 0;
}

static bool _weather_location_equal(const weather_service_location_t *left,
                                    const weather_service_location_t *right)
{
    return _weather_location_same_identity(left, right) &&
           strcmp(left->city, right->city) == 0 &&
           strcmp(left->district, right->district) == 0 &&
           strcmp(left->region, right->region) == 0 &&
           left->acquired_at == right->acquired_at &&
           left->available == right->available &&
           left->reused == right->reused;
}

static bool _weather_session_active(uint64_t session, uint64_t epoch)
{
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    bool active = s_weather.network_ready &&
                  s_weather.network_session == session &&
                  s_weather.lifecycle_epoch == epoch &&
                  !s_weather.suspended && !s_weather.stopping;
    xSemaphoreGive(s_weather.mutex);
    return active;
}

static esp_err_t _weather_stage_location(weather_snapshot_node_t **staging,
        const weather_service_location_t *location, bool fresh_session_scope)
{
    bool different = fresh_session_scope ||
                     !(*staging)->snapshot.location.available ||
                     !_weather_location_same_identity(
                         &(*staging)->snapshot.location, location);
    if (different)
    {
        weather_snapshot_node_t *replacement = _weather_node_new(NULL);
        if (replacement == NULL)
        {
            return ESP_ERR_NO_MEM;
        }
        replacement->snapshot.location = *location;
        replacement->snapshot.available_mask = WEATHER_SERVICE_DATA_LOCATION;
        _weather_node_release(*staging);
        *staging = replacement;
    }
    else
    {
        (*staging)->snapshot.location = *location;
        (*staging)->snapshot.available_mask |= WEATHER_SERVICE_DATA_LOCATION;
    }
    return ESP_OK;
}

static esp_err_t _weather_use_location_fallback(
    weather_snapshot_node_t *staging, int64_t now, int64_t retry_due_ms,
    weather_service_failure_t failure)
{
    weather_service_state_t state = WEATHER_SERVICE_STATE_ERROR;
    if (_weather_location_usable(&staging->snapshot.location, now))
    {
        staging->snapshot.location.reused = true;
        state = WEATHER_SERVICE_STATE_DEGRADED;
    }
    if (_weather_status_set(state, failure, retry_due_ms))
    {
        _weather_publish(0U);
    }
    return state == WEATHER_SERVICE_STATE_DEGRADED ? ESP_OK :
           ESP_ERR_NOT_FOUND;
}

static void _weather_start_session_locked(uint64_t session, int64_t monotonic_now_ms)
{
    if (s_weather.location_state_session != session)
    {
        s_weather.location_state_session = session;
        s_weather.located_session = 0U;
        s_weather.pending_scope_session = 0U;
        s_weather.pending_scope_attempted = false;
        memset(&s_weather.session_location, 0,
               sizeof(s_weather.session_location));
        s_weather.location_retry_due_ms = 0;
        s_weather.location_retry_attempt = 0U;
        s_weather.location_stabilize_due_ms = monotonic_now_ms +
                                              _weather_location_stabilize_delay_ms();
        s_weather.drift_attempt = 0U;
        LOG_D("network location session started");
    }
}

static esp_err_t _weather_prepare_location(weather_snapshot_node_t **staging,
        uint64_t session, uint64_t epoch, bool *location_scope_changed)
{
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    const bool located = s_weather.located_session == session;
    const bool reused_scope = s_weather.pending_scope_session == session;
    const weather_service_location_t session_location = s_weather.session_location;
    xSemaphoreGive(s_weather.mutex);
    if (located)
    {
        return _weather_stage_location(staging, &session_location,
                                       reused_scope);
    }
    _weather_status_set(WEATHER_SERVICE_STATE_LOCATING,
                        WEATHER_SERVICE_FAILURE_NONE, 0U);
    _weather_publish(0U);
    LOG_D("location attempt started");
    weather_service_location_t location = {0};
    weather_service_failure_t failure = WEATHER_SERVICE_FAILURE_LOCATION;
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (session == s_weather.network_session && epoch == s_weather.lifecycle_epoch)
    {
        s_weather.location_auth_error = false;
        s_weather.location_stabilize_due_ms = 0;
        s_weather.phone_due_ms = 0;
        if (s_weather.phone.version != 0U)
        {
            s_weather.next_phone_change_ms = weather_service_port_now_milliseconds() +
                                             WEATHER_PHONE_INTERVAL_MS;
        }
    }
    xSemaphoreGive(s_weather.mutex);
    esp_err_t result = _weather_locate(session, epoch, &location, &failure);
    _weather_record_stack("location");
    const int64_t now = weather_service_port_now_seconds();
    const int64_t monotonic_now_ms = weather_service_port_now_milliseconds();
    if (!_weather_session_active(session, epoch))
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (result != ESP_OK)
    {
        if (result == ESP_ERR_NO_MEM || result == ESP_ERR_INVALID_ARG ||
                result == ESP_ERR_INVALID_STATE)
        {
            return result;
        }
        if (failure == WEATHER_SERVICE_FAILURE_AUTHENTICATION)
        {
            xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
            const bool active = s_weather.lifecycle_epoch == epoch &&
                                s_weather.network_session == session &&
                                s_weather.network_ready &&
                                !s_weather.suspended &&
                                !s_weather.stopping;
            if (active)
            {
                s_weather.location_auth_error = true;
            }
            xSemaphoreGive(s_weather.mutex);
            if (!active)
            {
                return ESP_ERR_INVALID_STATE;
            }
            LOG_W("location authentication rejected");
            if (_weather_status_set(WEATHER_SERVICE_STATE_AUTH_ERROR,
                                    WEATHER_SERVICE_FAILURE_AUTHENTICATION,
                                    0U))
            {
                _weather_publish(0U);
            }
            return ESP_ERR_NOT_FOUND;
        }
        xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
        const bool active = s_weather.lifecycle_epoch == epoch &&
                            s_weather.network_session == session &&
                            s_weather.network_ready &&
                            !s_weather.suspended &&
                            !s_weather.stopping;
        uint32_t delay = 0U;
        if (active)
        {
            delay = _weather_retry_delay(s_weather.location_retry_attempt);
            if (s_weather.location_retry_attempt < UINT8_MAX)
            {
                ++s_weather.location_retry_attempt;
            }
            s_weather.location_retry_due_ms = _weather_deadline_after(
                                                  monotonic_now_ms, delay);
        }
        xSemaphoreGive(s_weather.mutex);
        if (!active)
        {
            return ESP_ERR_INVALID_STATE;
        }
        LOG_W("location attempt failed: %s; retry in %u seconds",
              esp_err_to_name(result), (unsigned)delay);
        return _weather_use_location_fallback(*staging, now, s_weather.location_retry_due_ms, failure);
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    const bool active = s_weather.lifecycle_epoch == epoch &&
                        s_weather.network_session == session &&
                        s_weather.network_ready &&
                        !s_weather.suspended &&
                        !s_weather.stopping;
    if (active)
    {
        s_weather.session_location = location;
        s_weather.located_session = session;
        s_weather.pending_scope_session = session;
        s_weather.pending_scope_attempted = false;
        s_weather.drift_attempt = 0U;
        s_weather.location_retry_due_ms = 0;
        s_weather.location_retry_attempt = 0U;
        s_weather.location_stabilize_due_ms = 0;
    }
    xSemaphoreGive(s_weather.mutex);
    if (!active)
    {
        return ESP_ERR_INVALID_STATE;
    }
    LOG_D("location attempt succeeded");
    *location_scope_changed = true;
    return _weather_stage_location(staging, &location, true);
}

static weather_service_failure_t _weather_http_failure(int status)
{
    if (status == 401 || status == 403)
    {
        return WEATHER_SERVICE_FAILURE_AUTHENTICATION;
    }
    if (status == 429)
    {
        return WEATHER_SERVICE_FAILURE_RATE_LIMITED;
    }
    if (status >= 500)
    {
        return WEATHER_SERVICE_FAILURE_UPSTREAM;
    }
    return WEATHER_SERVICE_FAILURE_RESPONSE;
}

static weather_service_fetch_result_t _weather_fetch_once(
    weather_service_kind_t kind, weather_snapshot_node_t *node,
    uint32_t *changed_mask, uint64_t session, uint64_t epoch)
{
    weather_service_fetch_result_t fetch = {0};
    char url[256];
    esp_err_t result = _weather_endpoint_url(url, sizeof(url),
        _weather_kind_path(kind));
    if (result != ESP_OK)
    {
        fetch.error = result;
        return fetch;
    }
    uint64_t cancel_generation = 0U;
    weather_phone_location_t phone;
    result = _weather_http_admit(session, epoch, &phone, &cancel_generation);
    if (result != ESP_OK)
    {
        fetch.error = result;
        return fetch;
    }
    weather_service_http_result_t response = {0};
    /* Skip reverse geocoding only for a named phone location. The server
       checks the key against the independently resolved request point. */
    const weather_service_location_t *location = &node->snapshot.location;
    const char *known_key = phone.version && location->available &&
                            location->city[0] && location->location_key[0]
                            ? location->location_key : NULL;
    result = weather_service_port_http_get(
                 url, s_weather.config.device_token,
                 _weather_kind_limit(kind), WEATHER_HTTP_TIMEOUT_MS,
                 cancel_generation, phone.version ? &phone : NULL,
                 known_key, &response);
    fetch.status_code = response.status_code;
    fetch.retry_after_seconds = response.retry_after_seconds;
    if (result != ESP_OK)
    {
        fetch.error = result;
        weather_service_port_http_result_release(&response);
        return fetch;
    }
    if (!_weather_session_active(session, epoch))
    {
        fetch.error = ESP_ERR_INVALID_STATE;
        weather_service_port_http_result_release(&response);
        return fetch;
    }
    if (response.status_code == 200)
    {
        fetch.error = weather_service_parse_weather(
                          kind, response.body, response.body_size,
                          weather_service_port_now_seconds(),
                          &node->snapshot, changed_mask);
        bool scope_drifted = false;
        if (fetch.error == ESP_OK)
        {
            xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
            const bool cycle_active = s_weather.network_ready &&
                                      s_weather.network_session == session &&
                                      s_weather.lifecycle_epoch == epoch &&
                                      !s_weather.suspended &&
                                      !s_weather.stopping;
            if (!cycle_active)
            {
                xSemaphoreGive(s_weather.mutex);
                weather_service_port_http_result_release(&response);
                fetch.error = ESP_ERR_INVALID_STATE;
                return fetch;
            }
            scope_drifted = s_weather.located_session == session &&
                            !_weather_location_same_identity(
                                &node->snapshot.location,
                                &s_weather.session_location);
            if (s_weather.located_session == session)
            {
                s_weather.session_location = node->snapshot.location;
            }
            if (scope_drifted)
            {
                ++s_weather.drift_attempt;
                if (s_weather.drift_attempt <= 1U)
                {
                    /* The first consecutive drift may re-anchor on the next
                       tick to converge quickly. */
                    s_weather.pending_scope_session = session;
                    s_weather.pending_scope_attempted = false;
                }
                else
                {
                    /* Consecutive drifts (e.g. a resolver alternating between
                       two scopes) must back off instead of polling every tick:
                       re-anchoring is throttled by the current retry deadline
                       until one anchor succeeds. */
                    s_weather.pending_scope_attempted = true;
                    s_weather.retry_due_ms[WEATHER_SERVICE_KIND_CURRENT] =
                        _weather_deadline_after(
                            weather_service_port_now_milliseconds(),
                            _weather_retry_delay(s_weather.drift_attempt - 1U));
                }
            }
            xSemaphoreGive(s_weather.mutex);
        }
        if (scope_drifted)
        {
            fetch.scope_drifted = true;
            LOG_W("weather scope differs from located scope: kind=%u",
                  (unsigned)kind);
            fetch.error = ESP_ERR_INVALID_RESPONSE;
        }
    }
    weather_service_port_http_result_release(&response);
    return fetch;
}

static weather_service_fetch_result_t _weather_fetch(
    weather_service_kind_t kind, weather_snapshot_node_t *node,
    uint32_t *changed_mask, uint64_t session, uint64_t epoch)
{
    weather_service_fetch_result_t fetch = {0};
    for (unsigned attempt = 0U; attempt < 2U; ++attempt)
    {
        fetch = _weather_fetch_once(kind, node, changed_mask, session, epoch);
        bool retryable = _weather_transport_retryable(fetch.error) ||
                         (fetch.error == ESP_OK && fetch.status_code >= 500);
        if (!retryable || attempt != 0U || _weather_should_stop_cycle())
        {
            break;
        }
    }
    return fetch;
}

static int64_t _weather_kind_due_ms(weather_service_kind_t kind, bool anchor, bool force)
{
    if (force)
    {
        return s_weather.account_retry_due_ms;
    }
    int64_t due = s_weather.next_due_ms[kind];
    if (anchor && due != INT64_MAX)
    {
        due = s_weather.pending_scope_attempted ? s_weather.retry_due_ms[kind] : 0;
    }
    else if (s_weather.retry_due_ms[kind] > due)
    {
        due = s_weather.retry_due_ms[kind];
    }
    return due > s_weather.account_retry_due_ms ? due : s_weather.account_retry_due_ms;
}

static int64_t _weather_network_due_locked(bool force)
{
    if (!s_weather.network_ready && !network_service_wifi_parked())
    {
        return INT64_MAX;
    }
    if (s_weather.location_state_session != s_weather.network_session)
    {
        return 0;
    }
    if (s_weather.located_session != s_weather.network_session)
    {
        if (force)
        {
            return 0;
        }
        if (s_weather.location_auth_error)
        {
            return INT64_MAX;
        }
        const int64_t due = s_weather.phone_due_ms > s_weather.location_stabilize_due_ms ?
                            s_weather.phone_due_ms : s_weather.location_stabilize_due_ms;
        return due > s_weather.location_retry_due_ms ? due : s_weather.location_retry_due_ms;
    }
    if (s_weather.pending_scope_session == s_weather.network_session)
    {
        return _weather_kind_due_ms(WEATHER_SERVICE_KIND_CURRENT, true, force);
    }
    int64_t due = INT64_MAX;
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        const int64_t next = _weather_kind_due_ms(kind, false, force);
        if (next < due)
        {
            due = next;
        }
    }
    return due;
}

static void _weather_idle_status(int64_t now_ms, int64_t due_ms)
{
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    weather_service_state_t state = s_weather.status.state;
    weather_service_failure_t failure = s_weather.status.failure;
    int64_t retry_due_ms = 0;
    const bool located = s_weather.located_session == s_weather.network_session;
    if (!located && !s_weather.location_auth_error && s_weather.location_retry_due_ms == 0)
    {
        state = WEATHER_SERVICE_STATE_LOCATING;
        failure = WEATHER_SERVICE_FAILURE_NONE;
        retry_due_ms = due_ms;
    }
    else if (s_weather.account_retry_due_ms > now_ms)
    {
        state = WEATHER_SERVICE_STATE_RATE_LIMITED;
        failure = WEATHER_SERVICE_FAILURE_RATE_LIMITED;
        retry_due_ms = s_weather.account_retry_due_ms;
    }
    else if (s_weather.location_auth_error ||
             s_weather.next_due_ms[WEATHER_SERVICE_KIND_CURRENT] == INT64_MAX)
    {
        state = WEATHER_SERVICE_STATE_AUTH_ERROR;
        failure = WEATHER_SERVICE_FAILURE_AUTHENTICATION;
    }
    else if (!located)
    {
        state = s_weather.current != NULL && s_weather.current->snapshot.location.reused ?
                WEATHER_SERVICE_STATE_DEGRADED : WEATHER_SERVICE_STATE_ERROR;
        failure = WEATHER_SERVICE_FAILURE_LOCATION;
        retry_due_ms = s_weather.location_retry_due_ms;
    }
    else if (state != WEATHER_SERVICE_STATE_DEGRADED)
    {
        state = WEATHER_SERVICE_STATE_READY;
        failure = WEATHER_SERVICE_FAILURE_NONE;
        for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
                kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
        {
            if (s_weather.retry_due_ms[kind] > now_ms)
            {
                state = WEATHER_SERVICE_STATE_DEGRADED;
                break;
            }
        }
    }
    xSemaphoreGive(s_weather.mutex);
    if (_weather_status_set(state, failure, retry_due_ms))
    {
        _weather_publish(0U);
    }
}

static void _weather_store_cache_if_due(int64_t now_ms, bool force)
{
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    bool due = s_weather.cache_dirty && s_weather.current != NULL &&
               !s_weather.current->phone_source &&
               (force || s_weather.last_cache_write_ms == 0 ||
                now_ms - s_weather.last_cache_write_ms >=
                WEATHER_CACHE_WRITE_MIN_MS);
    weather_snapshot_node_t *node = s_weather.current;
    if (due && node != NULL)
    {
        atomic_fetch_add_explicit(&node->references, 1U, memory_order_relaxed);
    }
    uint64_t sequence = s_weather.cache_sequence;
    const bool sequence_known = s_weather.cache_sequence_known;
    xSemaphoreGive(s_weather.mutex);
    if (!due || node == NULL)
    {
        return;
    }
    /* Phone boots skip IP cache I/O. Recover ordering before the first IP
       write after CLEAR or an optional cache failure at startup. */
    esp_err_t result = ESP_OK;
    if (!sequence_known)
    {
        result = weather_service_cache_load(s_weather.config.cache_directory, NULL, &sequence);
    }
    if (result == ESP_OK || result == ESP_ERR_NOT_FOUND)
    {
        result = weather_service_cache_store(s_weather.config.cache_directory,
                                             &node->snapshot, ++sequence);
    }
    if (result == ESP_OK)
    {
        xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
        s_weather.cache_sequence = sequence;
        s_weather.cache_sequence_known = true;
        if (s_weather.current == node)
        {
            s_weather.last_cache_write_ms = now_ms;
            s_weather.cache_dirty = false;
        }
        xSemaphoreGive(s_weather.mutex);
    }
    else
    {
        LOG_W("cache write failed: %s", esp_err_to_name(result));
    }
    _weather_node_release(node);
}

static void _weather_force_consume(bool force)
{
    if (!force)
    {
        return;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    s_weather.force_refresh = false;
    xSemaphoreGive(s_weather.mutex);
}

static esp_err_t _weather_publish_expired_metadata(uint64_t session,
        uint64_t epoch, uint32_t *changed_mask)
{
    int64_t now = weather_service_port_now_seconds();
    weather_snapshot_node_t *node = NULL;
    weather_snapshot_node_t *previous = NULL;
    *changed_mask = 0U;
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (s_weather.lifecycle_epoch == epoch && !s_weather.suspended && !s_weather.stopping &&
            _weather_expiry_wait_seconds_locked(now) == 0)
    {
        previous = s_weather.previous_phone;
        if (previous != NULL)
        {
            s_weather.previous_phone = NULL;
            ++s_weather.status.generation;
            *changed_mask = WEATHER_SERVICE_DATA_LOCATION | WEATHER_SERVICE_DATA_CURRENT;
        }
        else
        {
            node = _weather_node_new(&s_weather.current->snapshot);
        }
    }
    else
    {
        xSemaphoreGive(s_weather.mutex);
        return ESP_OK;
    }
    xSemaphoreGive(s_weather.mutex);
    if (previous != NULL)
    {
        _weather_node_release(previous);
        _weather_publish(*changed_mask);
        return ESP_OK;
    }
    if (node == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    *changed_mask = _weather_mark_expired(&node->snapshot, now);
    return _weather_swap(node, *changed_mask, session, epoch);
}

static uint32_t _weather_worker_wait_ms(void)
{
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    int64_t wait_ms = INT64_MAX;
    if (s_weather.config.configured && !s_weather.suspended && !s_weather.stopping)
    {
        const int64_t now_ms = weather_service_port_now_milliseconds();
        const int64_t expiry = _weather_expiry_wait_seconds_locked(weather_service_port_now_seconds());
        const int64_t due = _weather_network_due_locked(s_weather.force_refresh);
        const bool backing_off = s_weather.internal_retry_due_ms > now_ms && !s_weather.force_refresh;
        if (!s_weather.network_ready && due <= now_ms && !backing_off)
        {
            /* Keep the old session's refresh deadline across a radio pause.
             * Wait for a usable route before attempting HTTP. */
            (void)network_service_request_wifi(now_ms);
        }
        else if (due != INT64_MAX)
        {
            wait_ms = due - now_ms;
        }
        if (s_weather.status.state == WEATHER_SERVICE_STATE_RATE_LIMITED &&
                s_weather.account_retry_due_ms - now_ms < wait_ms)
        {
            wait_ms = s_weather.account_retry_due_ms - now_ms;
        }
        if (backing_off)
        {
            wait_ms = s_weather.internal_retry_due_ms - now_ms;
        }
        if ((!backing_off || s_weather.previous_phone != NULL) &&
                expiry <= INT64_MAX / 1000 && expiry * 1000 < wait_ms)
        {
            wait_ms = expiry * 1000;
        }
    }
    xSemaphoreGive(s_weather.mutex);
    if (wait_ms == INT64_MAX)
    {
        return WEATHER_SERVICE_WAIT_FOREVER;
    }
    if (wait_ms >= WEATHER_SERVICE_WAIT_FOREVER)
    {
        return WEATHER_SERVICE_WAIT_FOREVER - 1U;
    }
    return wait_ms > 0 ? (uint32_t)wait_ms : 1U;
}

static void _weather_force_restore(bool force)
{
    if (!force)
    {
        return;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (!s_weather.stopping)
    {
        s_weather.force_refresh = true;
    }
    xSemaphoreGive(s_weather.mutex);
}

static void _weather_run_cycle(bool force, uint64_t epoch)
{
    int64_t wall_now = weather_service_port_now_seconds();
    int64_t monotonic_now_ms = weather_service_port_now_milliseconds();
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    const bool active = s_weather.network_ready && !s_weather.suspended && !s_weather.stopping &&
                        s_weather.lifecycle_epoch == epoch;
    const uint64_t cycle_session = s_weather.network_session;
    if (active)
    {
        _weather_start_session_locked(cycle_session, monotonic_now_ms);
    }
    const int64_t due_ms = _weather_network_due_locked(force);
    xSemaphoreGive(s_weather.mutex);
    if (!active)
    {
        return;
    }
    if (!force && s_weather.internal_retry_due_ms > monotonic_now_ms)
    {
        if (_weather_status_set(WEATHER_SERVICE_STATE_ERROR,
                                WEATHER_SERVICE_FAILURE_INTERNAL, s_weather.internal_retry_due_ms))
        {
            _weather_publish(0U);
        }
        return;
    }
    if (due_ms > monotonic_now_ms)
    {
        _weather_force_consume(force);
        _weather_idle_status(monotonic_now_ms, due_ms);
        return;
    }
    weather_snapshot_node_t *staging = _weather_clone_current();
    if (staging == NULL)
    {
        _weather_force_consume(force);
        _weather_schedule_internal_failure(monotonic_now_ms);
        return;
    }
    bool location_scope_changed = false;
    esp_err_t location_result = _weather_prepare_location(
                                    &staging, cycle_session, epoch,
                                    &location_scope_changed);
    if (location_result != ESP_OK)
    {
        _weather_node_release(staging);
        if (location_result == ESP_ERR_INVALID_STATE)
        {
            _weather_force_restore(force);
        }
        else if (location_result == ESP_ERR_NO_MEM ||
                 location_result == ESP_ERR_INVALID_ARG)
        {
            _weather_force_consume(force);
            _weather_schedule_internal_failure(monotonic_now_ms);
        }
        else if (force)
        {
            _weather_force_consume(true);
        }
        return;
    }
    if (!_weather_session_active(cycle_session, epoch))
    {
        _weather_node_release(staging);
        _weather_force_restore(force);
        return;
    }
    uint32_t metadata_changed = _weather_mark_expired(&staging->snapshot,
        wall_now);
    bool new_location = false;
    bool location_changed = false;
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (s_weather.current != NULL &&
            s_weather.current->snapshot.location.available)
    {
        new_location = location_scope_changed ||
                       s_weather.pending_scope_session == cycle_session ||
                       !_weather_location_same_identity(
                           &s_weather.current->snapshot.location,
                           &staging->snapshot.location);
        location_changed = !_weather_location_equal(
                               &s_weather.current->snapshot.location,
                               &staging->snapshot.location);
    }
    else
    {
        new_location = true;
        location_changed = true;
    }
    xSemaphoreGive(s_weather.mutex);
    if (!new_location && (location_changed || metadata_changed != 0U))
    {
        uint32_t changed_mask = metadata_changed;
        if (location_changed)
        {
            changed_mask |= WEATHER_SERVICE_DATA_LOCATION;
        }
        esp_err_t commit_result = _weather_commit_snapshot(
                                      &staging->snapshot, changed_mask,
                                      cycle_session, epoch);
        if (commit_result != ESP_OK)
        {
            _weather_node_release(staging);
            if (commit_result == ESP_ERR_NO_MEM)
            {
                _weather_force_consume(force);
                _weather_schedule_internal_failure(monotonic_now_ms);
            }
            else
            {
                _weather_force_restore(force);
            }
            return;
        }
        _weather_clear_internal_failure();
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    const bool location_resolved = s_weather.located_session == cycle_session;
    const bool location_auth_error = s_weather.location_auth_error;
    const int64_t current_due = s_weather.next_due_ms[
                                    WEATHER_SERVICE_KIND_CURRENT];
    xSemaphoreGive(s_weather.mutex);
    if (!location_resolved)
    {
        /* Location scope unresolved: keep the retained snapshot and do not
           fetch weather. The server attributes every request to its own
           inferred scope, so without a located anchor the echoed datasets
           could not be kept consistent with the retained location. */
        _weather_force_consume(force);
        if (location_auth_error || current_due == INT64_MAX)
        {
            /* The bearer-wide authentication freeze outranks the location
               degradation, so a revoked token stays visible. */
            if (_weather_status_set(WEATHER_SERVICE_STATE_AUTH_ERROR,
                                    WEATHER_SERVICE_FAILURE_AUTHENTICATION,
                                    0U))
            {
                _weather_publish(0U);
            }
        }
        _weather_node_release(staging);
        return;
    }
    bool refresh_all_for_location = new_location;
    monotonic_now_ms = weather_service_port_now_milliseconds();
    if (new_location && _weather_kind_due_ms(WEATHER_SERVICE_KIND_CURRENT, true, force) >
            monotonic_now_ms)
    {
        _weather_force_consume(force);
        _weather_node_release(staging);
        _weather_idle_status(monotonic_now_ms, 0);
        return;
    }
    _weather_force_consume(force);
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    const bool session_active = s_weather.network_ready &&
                                s_weather.network_session == cycle_session &&
                                s_weather.lifecycle_epoch == epoch &&
                                !s_weather.suspended &&
                                !s_weather.stopping;
    xSemaphoreGive(s_weather.mutex);
    if (!session_active)
    {
        _weather_node_release(staging);
        _weather_force_restore(force);
        return;
    }
    _weather_status_set(WEATHER_SERVICE_STATE_UPDATING,
                        staging->snapshot.location.reused ?
                        WEATHER_SERVICE_FAILURE_LOCATION :
                        WEATHER_SERVICE_FAILURE_NONE, 0U);
    _weather_publish(0U);
    bool any_success = false;
    bool cycle_failed = false;
    bool attempted_fetch = false;
    uint32_t successful_kinds = 0U;
    weather_service_state_t final_state =
        staging->snapshot.location.reused ? WEATHER_SERVICE_STATE_DEGRADED :
        WEATHER_SERVICE_STATE_READY;
    weather_service_failure_t final_failure =
        staging->snapshot.location.reused ? WEATHER_SERVICE_FAILURE_LOCATION :
        WEATHER_SERVICE_FAILURE_NONE;
    int64_t final_retry_due_ms = 0;
    if (staging->snapshot.location.reused &&
            s_weather.location_retry_due_ms > monotonic_now_ms)
    {
        final_retry_due_ms = s_weather.location_retry_due_ms;
    }
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        if (_weather_should_stop_cycle())
        {
            _weather_force_restore(force);
            break;
        }
        if (new_location && kind != WEATHER_SERVICE_KIND_CURRENT)
        {
            continue;
        }
        monotonic_now_ms = weather_service_port_now_milliseconds();
        if (!refresh_all_for_location && _weather_kind_due_ms(kind, false, force) > monotonic_now_ms)
        {
            continue;
        }
        attempted_fetch = true;
        weather_snapshot_node_t *candidate = _weather_node_new(
                &staging->snapshot);
        if (candidate == NULL)
        {
            cycle_failed = true;
            final_state = WEATHER_SERVICE_STATE_ERROR;
            final_failure = WEATHER_SERVICE_FAILURE_INTERNAL;
            _weather_schedule_internal_failure(monotonic_now_ms);
            break;
        }
        uint32_t changed_mask = 0U;
        if (refresh_all_for_location &&
                kind == WEATHER_SERVICE_KIND_CURRENT)
        {
            xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
            s_weather.pending_scope_attempted = true;
            xSemaphoreGive(s_weather.mutex);
        }
        weather_service_fetch_result_t fetch = _weather_fetch(
                kind, candidate, &changed_mask, cycle_session, epoch);
        _weather_record_stack(_weather_kind_name(kind));
        if (!_weather_session_active(cycle_session, epoch))
        {
            _weather_node_release(candidate);
            _weather_node_release(staging);
            _weather_force_restore(force);
            return;
        }
        if (fetch.error == ESP_OK && fetch.status_code == 200)
        {
            bool publishable = !new_location ||
                               kind == WEATHER_SERVICE_KIND_CURRENT ||
                               (candidate->snapshot.available_mask &
                                WEATHER_SERVICE_DATA_CURRENT) != 0U;
            esp_err_t commit_result = publishable ?
                                      _weather_commit_snapshot(
                                          &candidate->snapshot,
                                          changed_mask, cycle_session,
                                          epoch) :
                                      ESP_ERR_INVALID_STATE;
            if (commit_result == ESP_OK)
            {
                _weather_node_release(staging);
                staging = candidate;
                candidate = NULL;
                new_location = false;
                xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
                if (kind == WEATHER_SERVICE_KIND_CURRENT)
                {
                    s_weather.pending_scope_session = 0U;
                    s_weather.pending_scope_attempted = false;
                    s_weather.drift_attempt = 0U;
                }
                s_weather.retry_attempt[kind] = 0U;
                s_weather.retry_due_ms[kind] = 0;
                monotonic_now_ms = weather_service_port_now_milliseconds();
                s_weather.next_due_ms[kind] = _weather_deadline_after(
                                                  monotonic_now_ms,
                                                  s_weather.config.refresh_seconds[kind]);
                xSemaphoreGive(s_weather.mutex);
                _weather_clear_internal_failure();
                any_success = true;
                successful_kinds |= UINT32_C(1) << kind;
            }
            else
            {
                cycle_failed = true;
                final_state = WEATHER_SERVICE_STATE_ERROR;
                final_failure = WEATHER_SERVICE_FAILURE_INTERNAL;
                if (commit_result == ESP_ERR_NO_MEM)
                {
                    _weather_schedule_internal_failure(monotonic_now_ms);
                }
                else
                {
                    _weather_force_restore(force);
                }
            }
            _weather_node_release(candidate);
            if (commit_result != ESP_OK)
            {
                break;
            }
            continue;
        }
        _weather_node_release(candidate);
        if (fetch.error == ESP_ERR_INVALID_STATE)
        {
            _weather_node_release(staging);
            _weather_force_restore(force);
            return;
        }
        cycle_failed = true;
        int status = fetch.status_code;
        weather_service_failure_t failure;
        if (fetch.error == ESP_ERR_NO_MEM ||
                fetch.error == ESP_ERR_INVALID_ARG)
        {
            failure = WEATHER_SERVICE_FAILURE_INTERNAL;
        }
        else if (fetch.error == ESP_ERR_INVALID_SIZE ||
                 fetch.error == ESP_ERR_INVALID_RESPONSE)
        {
            failure = WEATHER_SERVICE_FAILURE_RESPONSE;
        }
        else
        {
            failure = status == 0 ? WEATHER_SERVICE_FAILURE_NETWORK :
                      _weather_http_failure(status);
        }
        if (fetch.error == ESP_OK)
        {
            LOG_W("weather dataset %u failed: HTTP %d",
                  (unsigned)kind, status);
        }
        else
        {
            LOG_W("weather dataset %u failed: %s",
                  (unsigned)kind, esp_err_to_name(fetch.error));
        }
        if (failure == WEATHER_SERVICE_FAILURE_AUTHENTICATION)
        {
            final_state = WEATHER_SERVICE_STATE_AUTH_ERROR;
            final_failure = failure;
            xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
            for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
                    kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
            {
                /* All weather datasets share the same bearer identity, so
                   one rejected kind freezes the whole weather scope. Only
                   a manual force bypasses the freeze; a new location
                   session keeps it. */
                s_weather.next_due_ms[kind] = INT64_MAX;
            }
            xSemaphoreGive(s_weather.mutex);
            break;
        }
        if (failure == WEATHER_SERVICE_FAILURE_RATE_LIMITED)
        {
            fetch.retry_after_seconds = fetch.retry_after_seconds == 0U ?
                                        60U : fetch.retry_after_seconds;
            final_state = WEATHER_SERVICE_STATE_RATE_LIMITED;
            final_failure = failure;
            xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
            s_weather.account_retry_due_ms = _weather_deadline_after(
                                                 monotonic_now_ms,
                                                 fetch.retry_after_seconds);
            final_retry_due_ms = s_weather.account_retry_due_ms;
            xSemaphoreGive(s_weather.mutex);
        }
        else
        {
            final_state = WEATHER_SERVICE_STATE_DEGRADED;
            final_failure = failure;
            final_retry_due_ms = 0;
        }
        if (failure == WEATHER_SERVICE_FAILURE_INTERNAL)
        {
            _weather_schedule_internal_failure(monotonic_now_ms);
        }
        else if (!fetch.scope_drifted)
        {
            /* A drifted echo restarts the scope from current; it must not
               advance the retry backoff of the dataset that observed it. */
            _weather_schedule_failure(kind, monotonic_now_ms,
                                      fetch.retry_after_seconds);
        }
        if (failure == WEATHER_SERVICE_FAILURE_INTERNAL ||
                failure == WEATHER_SERVICE_FAILURE_RATE_LIMITED ||
                fetch.scope_drifted ||
                (new_location && kind == WEATHER_SERVICE_KIND_CURRENT))
        {
            /* A drifted echo adopts a new scope: stop this cycle so no
               dataset from the old scope is committed alongside it; the
               next cycle restarts the scope from current. */
            break;
        }
    }
    _weather_node_release(staging);
    if (!_weather_session_active(cycle_session, epoch))
    {
        return;
    }
    if (any_success)
    {
        _weather_store_cache_if_due(
            weather_service_port_now_milliseconds(), force);
    }
    if (final_failure == WEATHER_SERVICE_FAILURE_INTERNAL)
    {
        return;
    }
    uint32_t expired_changed = 0U;
    if (s_weather.pending_scope_session == cycle_session &&
            (successful_kinds & (UINT32_C(1) <<
                                 WEATHER_SERVICE_KIND_CURRENT)) == 0U)
    {
        /* The scope staging was cleared, so the retained public snapshot
           never sees mark_expired otherwise; keep its staleness metadata
           current without touching the location or the datasets. The mask
           is advisory: consumers must re-acquire by generation. */
        esp_err_t expired_result = _weather_publish_expired_metadata(
                                       cycle_session, epoch,
                                       &expired_changed);
        if (expired_result == ESP_ERR_NO_MEM)
        {
            _weather_schedule_internal_failure(monotonic_now_ms);
            return;
        }
        if (expired_result != ESP_OK)
        {
            _weather_force_restore(force);
            return;
        }
    }
    if (!cycle_failed && attempted_fetch)
    {
        final_state = final_failure == WEATHER_SERVICE_FAILURE_LOCATION ?
                      WEATHER_SERVICE_STATE_DEGRADED :
                      WEATHER_SERVICE_STATE_READY;
        if (successful_kinds ==
                ((UINT32_C(1) << WEATHER_SERVICE_KIND_COUNT) - 1U))
        {
            LOG_I("weather update completed");
        }
    }
    if (_weather_status_set(final_state, final_failure, final_retry_due_ms))
    {
        _weather_publish(expired_changed);
    }
}

static void _weather_worker(void *context)
{
    (void)context;
    uint32_t command = 0U;
    while (true)
    {
        const uint32_t wait_ms = _weather_worker_wait_ms();
#ifdef WEATHER_SERVICE_TESTING
        xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
        s_weather.worker_wait_ms = wait_ms;
        ++s_weather.worker_wait_count;
        xSemaphoreGive(s_weather.mutex);
#endif
        (void)xTaskNotifyWait(0U, UINT32_MAX, &command, _weather_timeout_ticks(wait_ms));
        if ((command & WEATHER_CMD_STOP) != 0U)
        {
            break;
        }
        if ((command & WEATHER_CMD_SUSPEND) != 0U)
        {
            xEventGroupSetBits(s_weather.events, WEATHER_EVENT_PAUSED);
        }
        xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
        const uint64_t epoch = s_weather.lifecycle_epoch;
        bool suspended = s_weather.suspended;
        const bool configured = s_weather.config.configured;
        const bool network_ready = s_weather.network_ready;
        const bool force = s_weather.force_refresh;
        const bool defer_expiry = !force && s_weather.previous_phone == NULL &&
                                  s_weather.internal_retry_due_ms > weather_service_port_now_milliseconds();
        xSemaphoreGive(s_weather.mutex);
        if (suspended)
        {
            command = 0U;
            continue;
        }
        if ((command & WEATHER_CMD_LOCATION) != 0U)
        {
            _weather_publish(WEATHER_SERVICE_DATA_LOCATION | WEATHER_SERVICE_DATA_CURRENT |
                             WEATHER_SERVICE_DATA_ALERTS | WEATHER_SERVICE_DATA_HOURLY |
                             WEATHER_SERVICE_DATA_DAILY);
        }
        uint32_t expired_changed = 0U;
        const esp_err_t expired_result = defer_expiry ? ESP_OK : _weather_publish_expired_metadata(
                                             0U, epoch, &expired_changed);
        if (expired_result == ESP_ERR_NO_MEM)
        {
            _weather_force_consume(force);
            _weather_schedule_internal_failure(
                weather_service_port_now_milliseconds());
            command = 0U;
            continue;
        }
        if (expired_result != ESP_OK)
        {
            command = 0U;
            continue;
        }
        if (!configured)
        {
            if (_weather_status_set(WEATHER_SERVICE_STATE_UNCONFIGURED,
                                    WEATHER_SERVICE_FAILURE_NOT_CONFIGURED, 0U))
            {
                _weather_publish(expired_changed);
            }
        }
        else if (!network_ready)
        {
            if (_weather_status_set(WEATHER_SERVICE_STATE_WAITING_NETWORK,
                                    WEATHER_SERVICE_FAILURE_NETWORK, 0U))
            {
                _weather_publish(expired_changed);
            }
        }
        else
        {
            _weather_run_cycle(force, epoch);
        }
        command = 0U;
    }
    _weather_store_cache_if_due(weather_service_port_now_milliseconds(), true);
    xEventGroupSetBits(s_weather.events, WEATHER_EVENT_STOPPED);
    vTaskDeleteWithCaps(NULL);
}

static bool _weather_phone_valid(const weather_phone_location_t *phone)
{
    return phone->version == WEATHER_PHONE_VERSION &&
           phone->latitude_e2 >= -9000 && phone->latitude_e2 <= 9000 &&
           phone->longitude_e2 >= -18000 && phone->longitude_e2 <= 18000;
}

static esp_err_t _weather_phone_load(weather_phone_location_t *phone)
{
    size_t size = sizeof(*phone);
    esp_err_t result = nv_storage_get_blob(WEATHER_PHONE_KEY, phone, &size);
    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        *phone = (weather_phone_location_t)
        {
            0
        };
        return ESP_OK;
    }
    if (result == ESP_OK && (size != sizeof(*phone) || !_weather_phone_valid(phone)))
    {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return result;
}

esp_err_t weather_service_set_phone_location(bool set, int16_t latitude_e2,
        int16_t longitude_e2)
{
    const weather_phone_location_t point = set ? (weather_phone_location_t)
    {
        .version = WEATHER_PHONE_VERSION,
        .latitude_e2 = latitude_e2,
        .longitude_e2 = longitude_e2,
} :
    (weather_phone_location_t)
    {
        0
    };
    if (set && !_weather_phone_valid(&point))
    {
        return ESP_ERR_INVALID_ARG;
    }
    /* One lifecycle lock orders pre-start writes, restore, live changes and teardown. */
    SemaphoreHandle_t lock = _weather_lifecycle_mutex_get();
    if (lock == NULL || xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    weather_phone_location_t saved = {0};
    esp_err_t result = ESP_OK;
    if (!set)
    {
        result = nv_storage_erase_key(WEATHER_PHONE_KEY);
        if (result == ESP_ERR_NVS_NOT_FOUND)
        {
            result = ESP_OK;
        }
    }
    else
    {
        result = _weather_phone_load(&saved);
        if (result == ESP_ERR_INVALID_RESPONSE || result == ESP_ERR_NVS_INVALID_LENGTH ||
                (result == ESP_OK && memcmp(&point, &saved, sizeof(point)) != 0))
        {
            result = nv_storage_set_blob(WEATHER_PHONE_KEY, &point, sizeof(point));
        }
    }
    weather_snapshot_node_t *previous = NULL;
    if (result == ESP_OK && _weather_lifecycle_state_get() == WEATHER_LIFECYCLE_READY)
    {
        xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
        bool changed = memcmp(&s_weather.phone, &point, sizeof(point)) != 0;
        if (changed)
        {
            s_weather.phone_due_ms = set && s_weather.phone.version ?
                                     s_weather.next_phone_change_ms : 0;
            s_weather.phone = point;
            ++s_weather.network_session;
            ++s_weather.lifecycle_epoch;
            if (set && s_weather.current != NULL && s_weather.current->phone_source &&
                    s_weather.current->snapshot.current.meta.available &&
                    !_weather_expired(&s_weather.current->snapshot.current.meta,
                                      WEATHER_SERVICE_KIND_CURRENT, weather_service_port_now_seconds()))
            {
                s_weather.previous_phone = s_weather.current;
            }
            else if (!set || s_weather.current != NULL)
            {
                previous = s_weather.current ? s_weather.current : s_weather.previous_phone;
                s_weather.previous_phone = NULL;
            }
            s_weather.current = NULL;
            s_weather.cache_dirty = false;
            ++s_weather.status.generation;
            s_weather.status.available_mask = 0U;
            s_weather.status.location_reused = false;
            s_weather.session_location = (weather_service_location_t)
            {
                0
            };
        }
        xSemaphoreGive(s_weather.mutex);
        if (changed)
        {
            weather_service_port_cancel();
            xTaskNotify(s_weather.worker, WEATHER_CMD_LOCATION, eSetBits);
        }
    }
    xSemaphoreGive(lock);
    _weather_node_release(previous);
    return result;
}

esp_err_t weather_service_init(const weather_service_config_t *config)
{
    if (config == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    SemaphoreHandle_t lifecycle_mutex = _weather_lifecycle_mutex_get();
    if (lifecycle_mutex == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(lifecycle_mutex, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (_weather_lifecycle_state_get() == WEATHER_LIFECYCLE_READY)
    {
        (void)xSemaphoreGive(lifecycle_mutex);
        return ESP_OK;
    }
    if (_weather_lifecycle_state_get() == WEATHER_LIFECYCLE_STOPPING ||
            _weather_lifecycle_state_get() == WEATHER_LIFECYCLE_CLEANUP_PENDING)
    {
        (void)xSemaphoreGive(lifecycle_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    weather_runtime_config_t copied;
    esp_err_t result = _weather_copy_config(config, &copied);
    if (result != ESP_OK)
    {
        (void)xSemaphoreGive(lifecycle_mutex);
        return result;
    }
    _weather_lifecycle_state_set(WEATHER_LIFECYCLE_STOPPING);
    memset(&s_weather, 0, sizeof(s_weather));
    atomic_init(&s_weather.initialized, false);
    s_weather.config = copied;
    s_weather.minimum_stack_remaining = UINT32_MAX;
    weather_service_parse_init();
    s_weather.mutex = xSemaphoreCreateMutex();
    s_weather.events = xEventGroupCreate();
    if (s_weather.mutex == NULL || s_weather.events == NULL)
    {
        result = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    s_weather.status = (weather_service_status_snapshot_t)
    {
        .state = copied.configured ? WEATHER_SERVICE_STATE_WAITING_NETWORK :
                 WEATHER_SERVICE_STATE_UNCONFIGURED,
                 .failure = copied.configured ? WEATHER_SERVICE_FAILURE_NETWORK :
                            WEATHER_SERVICE_FAILURE_NOT_CONFIGURED,
                            .initialized = true,
                            .configured = copied.configured,
    };
    weather_phone_location_t restored = {0};
    const esp_err_t restore_result = _weather_phone_load(&restored);
    if (restore_result == ESP_OK)
    {
        s_weather.phone = restored;
    }
    else
    {
        LOG_W("weather point unavailable: %s", esp_err_to_name(restore_result));
    }
    if (copied.configured && !s_weather.phone.version)
    {
        weather_snapshot_node_t *cached = _weather_node_new(NULL);
        const esp_err_t load = cached == NULL ? ESP_ERR_NO_MEM :
                               weather_service_cache_load(copied.cache_directory, &cached->snapshot,
                                   &s_weather.cache_sequence);
        s_weather.cache_sequence_known = load == ESP_OK || load == ESP_ERR_NOT_FOUND;
        if (load == ESP_OK)
        {
            _weather_mark_expired(&cached->snapshot, weather_service_port_now_seconds());
            cached->snapshot.location.reused = true;
            s_weather.current = cached;
            s_weather.status.generation = cached->snapshot.generation;
            s_weather.status.available_mask = cached->snapshot.available_mask;
            s_weather.status.location_reused = true;
        }
        else
        {
            _weather_node_release(cached);
            if (load != ESP_ERR_NOT_FOUND)
            {
                LOG_W("IP cache unavailable: %s", esp_err_to_name(load));
            }
        }
    }
    atomic_store_explicit(&s_weather.initialized, true, memory_order_release);
    s_weather.lifecycle_epoch = 1U;
    /* The worker writes the /data cache, so its stack stays in internal RAM:
       flash writes disable the cache and assert on a PSRAM stack. */
    if (xTaskCreatePinnedToCoreWithCaps(
                _weather_worker, "weather_worker",
                CONFIG_WEATHER_SERVICE_TASK_STACK_SIZE, NULL,
                copied.task_priority, &s_weather.worker,
                CONFIG_MAIN_PROJECT_TASK_CORE_ID,
                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS)
    {
        atomic_store_explicit(&s_weather.initialized, false,
                              memory_order_release);
        s_weather.worker = NULL;
        result = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    _weather_lifecycle_state_set(WEATHER_LIFECYCLE_READY);
    (void)xSemaphoreGive(lifecycle_mutex);
    LOG_I("worker started, configured=%s", copied.configured ? "yes" : "no");
    return ESP_OK;

cleanup:
    _weather_node_release(s_weather.current);
    if (s_weather.events != NULL)
    {
        vEventGroupDelete(s_weather.events);
    }
    if (s_weather.mutex != NULL)
    {
        vSemaphoreDelete(s_weather.mutex);
    }
    memset(&s_weather, 0, sizeof(s_weather));
    atomic_init(&s_weather.initialized, false);
    _weather_lifecycle_state_set(WEATHER_LIFECYCLE_OFFLINE);
    (void)xSemaphoreGive(lifecycle_mutex);
    return result;
}

esp_err_t weather_service_deinit(uint32_t timeout_ms)
{
    const TickType_t started = xTaskGetTickCount();
    SemaphoreHandle_t lifecycle_mutex = _weather_lifecycle_mutex_get();
    if (lifecycle_mutex == NULL)
    {
        return ESP_OK;
    }
    if (xSemaphoreTake(lifecycle_mutex, _weather_timeout_ticks(timeout_ms)) !=
            pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    if (_weather_lifecycle_state_get() == WEATHER_LIFECYCLE_OFFLINE)
    {
        (void)xSemaphoreGive(lifecycle_mutex);
        return ESP_OK;
    }
    _weather_lifecycle_state_set(WEATHER_LIFECYCLE_STOPPING);
    atomic_store_explicit(&s_weather.initialized, false, memory_order_release);
    const uint32_t mutex_timeout = _weather_timeout_remaining(timeout_ms,
        started);
    if (xSemaphoreTake(s_weather.mutex,
                       _weather_timeout_ticks(mutex_timeout)) != pdTRUE)
    {
        _weather_lifecycle_state_set(WEATHER_LIFECYCLE_CLEANUP_PENDING);
        (void)xSemaphoreGive(lifecycle_mutex);
        return ESP_ERR_TIMEOUT;
    }
    s_weather.stopping = true;
    ++s_weather.lifecycle_epoch;
    const bool request_stop = !s_weather.worker_stop_requested;
    s_weather.worker_stop_requested = true;
    xSemaphoreGive(s_weather.mutex);
    weather_service_port_cancel();
    if (request_stop)
    {
        xTaskNotify(s_weather.worker, WEATHER_CMD_STOP, eSetBits);
    }
    if (!_weather_lifecycle_wait(timeout_ms, started))
    {
        _weather_lifecycle_state_set(WEATHER_LIFECYCLE_CLEANUP_PENDING);
        (void)xSemaphoreGive(lifecycle_mutex);
        return ESP_ERR_TIMEOUT;
    }
    const uint32_t worker_timeout = _weather_timeout_remaining(timeout_ms,
        started);
    EventBits_t bits = xEventGroupWaitBits(
                           s_weather.events, WEATHER_EVENT_STOPPED,
                           pdFALSE, pdTRUE,
                           _weather_timeout_ticks(worker_timeout));
    if ((bits & WEATHER_EVENT_STOPPED) == 0U)
    {
        _weather_lifecycle_state_set(WEATHER_LIFECYCLE_CLEANUP_PENDING);
        (void)xSemaphoreGive(lifecycle_mutex);
        return ESP_ERR_TIMEOUT;
    }
    weather_snapshot_node_t *current = s_weather.current;
    s_weather.current = NULL;
    _weather_node_release(current);
    _weather_node_release(s_weather.previous_phone);
    s_weather.previous_phone = NULL;
    vEventGroupDelete(s_weather.events);
    vSemaphoreDelete(s_weather.mutex);
    memset(s_weather.config.device_token, 0,
           sizeof(s_weather.config.device_token));
    memset(&s_weather, 0, sizeof(s_weather));
    atomic_init(&s_weather.initialized, false);
    _weather_lifecycle_state_set(WEATHER_LIFECYCLE_OFFLINE);
    (void)xSemaphoreGive(lifecycle_mutex);
    return ESP_OK;
}

esp_err_t weather_service_suspend(uint32_t timeout_ms)
{
    if (!_weather_lifecycle_enter())
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    s_weather.suspended = true;
    ++s_weather.lifecycle_epoch;
    xSemaphoreGive(s_weather.mutex);
    weather_service_port_cancel();
    xEventGroupClearBits(s_weather.events, WEATHER_EVENT_PAUSED);
    xTaskNotify(s_weather.worker, WEATHER_CMD_SUSPEND, eSetBits);
    const EventBits_t bits = xEventGroupWaitBits(
                                 s_weather.events, WEATHER_EVENT_PAUSED,
                                 pdFALSE, pdTRUE,
                                 _weather_timeout_ticks(timeout_ms));
    esp_err_t result = (bits & WEATHER_EVENT_PAUSED) != 0U ?
                       ESP_OK : ESP_ERR_TIMEOUT;
    if (result == ESP_OK &&
            _weather_status_set(WEATHER_SERVICE_STATE_SUSPENDED,
                                WEATHER_SERVICE_FAILURE_NONE, 0U))
    {
        _weather_publish(0U);
    }
    _weather_lifecycle_leave();
    return result;
}

esp_err_t weather_service_resume(uint32_t timeout_ms)
{
    (void)timeout_ms;
    if (!_weather_lifecycle_enter())
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    s_weather.suspended = false;
    ++s_weather.lifecycle_epoch;
    xSemaphoreGive(s_weather.mutex);
    xEventGroupClearBits(s_weather.events, WEATHER_EVENT_PAUSED);
    xTaskNotify(s_weather.worker, WEATHER_CMD_RESUME, eSetBits);
    _weather_lifecycle_leave();
    return ESP_OK;
}

esp_err_t weather_service_notify_time_changed(void)
{
    if (!_weather_lifecycle_enter())
    {
        return ESP_ERR_INVALID_STATE;
    }
    xTaskNotify(s_weather.worker, WEATHER_CMD_TIME, eSetBits);
    _weather_lifecycle_leave();
    return ESP_OK;
}

esp_err_t weather_service_set_network_ready(bool ready,
        uint32_t route_generation)
{
    if (!_weather_lifecycle_enter())
    {
        return ESP_ERR_INVALID_STATE;
    }
    bool notify = false;
    bool cancel = false;
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (ready && (!s_weather.network_ready ||
                  s_weather.route_generation != route_generation))
    {
        ++s_weather.network_session;
        s_weather.location_auth_error = false;
        notify = true;
        cancel = s_weather.network_ready;
    }
    else if (!ready && s_weather.network_ready)
    {
        notify = true;
        cancel = true;
    }
    s_weather.network_ready = ready;
    s_weather.route_generation = ready ? route_generation : 0U;
    s_weather.status.network_ready = ready;
    xSemaphoreGive(s_weather.mutex);
    if (cancel)
    {
        weather_service_port_cancel();
    }
    if (notify)
    {
        LOG_I("network state changed: %s",
              ready ? "new route session" : "unavailable");
        xTaskNotify(s_weather.worker, WEATHER_CMD_NETWORK, eSetBits);
    }
    _weather_lifecycle_leave();
    return ESP_OK;
}

esp_err_t weather_service_request_refresh(void)
{
    if (!_weather_lifecycle_enter())
    {
        return ESP_ERR_INVALID_STATE;
    }
    int64_t now_ms = weather_service_port_now_milliseconds();
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    if (!s_weather.config.configured || s_weather.suspended || s_weather.stopping ||
            (!s_weather.network_ready && !network_service_wifi_parked()))
    {
        xSemaphoreGive(s_weather.mutex);
        _weather_lifecycle_leave();
        return ESP_ERR_INVALID_STATE;
    }
    if (s_weather.account_retry_due_ms > now_ms ||
            (s_weather.last_manual_refresh_ms != 0 &&
             now_ms - s_weather.last_manual_refresh_ms <
             (int64_t)s_weather.config.manual_refresh_min_seconds * 1000))
    {
        xSemaphoreGive(s_weather.mutex);
        _weather_lifecycle_leave();
        return ESP_ERR_TIMEOUT;
    }
    if (!s_weather.network_ready && !network_service_request_wifi(now_ms))
    {
        xSemaphoreGive(s_weather.mutex);
        _weather_lifecycle_leave();
        return ESP_ERR_INVALID_STATE;
    }
    s_weather.last_manual_refresh_ms = now_ms;
    s_weather.force_refresh = true;
    xSemaphoreGive(s_weather.mutex);
    xTaskNotify(s_weather.worker, WEATHER_CMD_REFRESH, eSetBits);
    _weather_lifecycle_leave();
    return ESP_OK;
}

esp_err_t weather_service_get_status(
    weather_service_status_snapshot_t *status)
{
    if (status == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!_weather_lifecycle_enter())
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    *status = s_weather.status;
    status->retry_after_seconds = _weather_deadline_remaining(
                                      s_weather.status_retry_due_ms, weather_service_port_now_milliseconds());
    xSemaphoreGive(s_weather.mutex);
    _weather_lifecycle_leave();
    return ESP_OK;
}

esp_err_t weather_service_snapshot_acquire(
    const weather_service_snapshot_t **snapshot)
{
    return weather_service_display_acquire(snapshot, NULL);
}

esp_err_t weather_service_display_acquire(
    const weather_service_snapshot_t **snapshot, bool *previous_location)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!_weather_lifecycle_enter())
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    weather_snapshot_node_t *node = s_weather.current;
    if (previous_location != NULL)
    {
        *previous_location = s_weather.previous_phone != NULL &&
                             !_weather_expired(&s_weather.previous_phone->snapshot.current.meta,
                                               WEATHER_SERVICE_KIND_CURRENT, weather_service_port_now_seconds());
        if (*previous_location)
        {
            node = s_weather.previous_phone;
        }
    }
    if (node != NULL)
    {
        atomic_fetch_add_explicit(&node->references, 1U, memory_order_relaxed);
        *snapshot = &node->snapshot;
    }
    xSemaphoreGive(s_weather.mutex);
    _weather_lifecycle_leave();
    return node == NULL ? ESP_ERR_NOT_FOUND : ESP_OK;
}

void weather_service_snapshot_release(
    const weather_service_snapshot_t *snapshot)
{
    if (snapshot != NULL)
    {
        _weather_node_release(_weather_node_from_snapshot(snapshot));
    }
}

bool weather_service_is_available(void)
{
    return atomic_load_explicit(&s_lifecycle_mutex_state,
                                memory_order_acquire) ==
           WEATHER_LIFECYCLE_MUTEX_READY &&
           _weather_lifecycle_state_get() == WEATHER_LIFECYCLE_READY &&
           _weather_is_initialized();
}

#ifdef WEATHER_SERVICE_TESTING
bool weather_service_test_lock_state(void)
{
    if (!_weather_is_initialized() || s_weather.mutex == NULL)
    {
        return false;
    }
    return xSemaphoreTake(s_weather.mutex, portMAX_DELAY) == pdTRUE;
}

void weather_service_test_unlock_state(void)
{
    if (s_weather.mutex != NULL)
    {
        (void)xSemaphoreGive(s_weather.mutex);
    }
}

bool weather_service_test_get_cycle_state(
    weather_service_test_cycle_state_t *state)
{
    if (state == NULL ||
            atomic_load_explicit(&s_lifecycle_mutex_state,
                                 memory_order_acquire) !=
            WEATHER_LIFECYCLE_MUTEX_READY ||
            !_weather_is_initialized() || s_weather.mutex == NULL)
    {
        return false;
    }
    xSemaphoreTake(s_weather.mutex, portMAX_DELAY);
    const int64_t retry_due_ms =
        s_weather.retry_due_ms[WEATHER_SERVICE_KIND_CURRENT];
    *state = (weather_service_test_cycle_state_t)
    {
        .lifecycle_epoch = s_weather.lifecycle_epoch,
        .pending_scope_session = s_weather.pending_scope_session,
        .pending_scope_attempted = s_weather.pending_scope_attempted,
        .drift_attempt = s_weather.drift_attempt,
        .retry_due_ms = retry_due_ms,
        .cache_dirty = s_weather.cache_dirty,
        .last_cache_write_ms = s_weather.last_cache_write_ms,
        .worker_wait_ms = s_weather.worker_wait_ms,
        .worker_wait_count = s_weather.worker_wait_count,
    };
    xSemaphoreGive(s_weather.mutex);
    return true;
}
#endif
