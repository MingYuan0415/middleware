#define DBG_TAG "connectivity"
#include "mt_log.h"

#include "connectivity_manager.h"
#include "connectivity_manager_internal.h"

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#if CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU0 || \
    CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU1
    #include "freertos/idf_additions.h"
#endif
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "wifi_service.h"

#ifdef ESP_PLATFORM
    #include "esp_attr.h"
#endif

#define CONNECTIVITY_MANAGER_TERMINAL_OUTBOX_CAPACITY \
    (CONFIG_CONNECTIVITY_MANAGER_QUEUE_DEPTH + 2U)
#define CONNECTIVITY_MANAGER_COMMAND_POOL_CAPACITY \
    (CONFIG_CONNECTIVITY_MANAGER_QUEUE_DEPTH + 1U)

EVENT_BUS_DEFINE_ID(CONNECTIVITY_MANAGER_MSG);

_Static_assert(sizeof(connectivity_manager_status_snapshot_t)
               <= EVENT_BUS_MAX_UI_PAYLOAD_SIZE,
               "connectivity status exceeds the UI payload capacity");
_Static_assert(sizeof(connectivity_manager_scan_snapshot_t)
               <= EVENT_BUS_MAX_UI_PAYLOAD_SIZE,
               "connectivity scan exceeds the UI payload capacity");
_Static_assert(sizeof(connectivity_manager_profile_snapshot_t)
               <= EVENT_BUS_MAX_UI_PAYLOAD_SIZE,
               "connectivity profile exceeds the UI payload capacity");

typedef enum
{
    MANAGER_LIFECYCLE_OFFLINE = 0,
    MANAGER_LIFECYCLE_STORAGE_RESETTING,
    MANAGER_LIFECYCLE_INITIALIZING,
    MANAGER_LIFECYCLE_RUNNING,
    MANAGER_LIFECYCLE_STOPPING,
} manager_lifecycle_t;

typedef struct manager_deadline
{
    TickType_t started_at;
    TickType_t duration;
    bool wait_forever;
} manager_deadline_t;

typedef enum
{
    MANAGER_TERMINAL_STATUS = 0,
    MANAGER_TERMINAL_SCAN,
} manager_terminal_type_t;

typedef struct manager_terminal_event
{
    manager_terminal_type_t type;
    union
    {
        connectivity_manager_status_snapshot_t status;
        connectivity_manager_scan_snapshot_t scan;
    } payload;
} manager_terminal_event_t;

typedef struct manager_shared
{
    SemaphoreHandle_t mutex;
    SemaphoreHandle_t control_mutex;
    SemaphoreHandle_t control_done;
    QueueHandle_t queue;
    StaticSemaphore_t mutex_control;
    StaticSemaphore_t control_mutex_control;
    StaticSemaphore_t control_done_control;
    StaticQueue_t queue_control;
    union manager_queue_bytes
    {
        uint8_t bytes[CONFIG_CONNECTIVITY_MANAGER_QUEUE_DEPTH *
                      sizeof(manager_command_t *)];
        uintptr_t alignment;
    } queue_storage;
    bool command_pool_used[CONNECTIVITY_MANAGER_COMMAND_POOL_CAPACITY];
    TaskHandle_t worker;
    StaticTask_t worker_control;
    StackType_t worker_stack[CONFIG_CONNECTIVITY_MANAGER_TASK_STACK];
    connectivity_manager_config_t config;
    TickType_t cached_next_scan;
    bool control_inflight;
    manager_command_type_t control_type;
    uint64_t control_generation;
    atomic_uint_fast64_t control_completed_generation;
    atomic_int control_result;
    atomic_bool worker_stopping;
    atomic_bool idle_requested;
    bool idle_suspended; /**< Worker-owned, distinct from explicit standby. */
    atomic_uint_fast64_t rollback_generation;
    event_bus_sub_handle_t wifi_status_subscription;
    event_bus_sub_handle_t wifi_scan_subscription;
    size_t terminal_outbox_head;
    size_t terminal_outbox_count;
    atomic_uint outstanding;
} manager_shared_t;

/* Only tasks access these payloads. The queue carries pointers and the
 * worker uses its internal stack for NVS and Device Link callbacks. */
typedef struct manager_payloads
{
    manager_worker_t worker;
    manager_command_t command_pool[CONNECTIVITY_MANAGER_COMMAND_POOL_CAPACITY];
    manager_terminal_event_t terminal_outbox[CONNECTIVITY_MANAGER_TERMINAL_OUTBOX_CAPACITY];
    connectivity_manager_status_snapshot_t status_cache;
    connectivity_manager_scan_snapshot_t scan_cache;
    connectivity_manager_profile_snapshot_t profile_cache;
} manager_payloads_t;

static manager_shared_t s_manager;
static atomic_uint_fast64_t s_manager_generation;
#ifdef ESP_PLATFORM
    static EXT_RAM_BSS_ATTR manager_payloads_t s_payloads;
#else
    static manager_payloads_t s_payloads;
#endif
static atomic_int s_manager_lifecycle = MANAGER_LIFECYCLE_OFFLINE;
static atomic_uint s_manager_api_users = 0U;
static atomic_bool s_manager_deinit_active = false;

static esp_err_t _manager_subscribe_wifi_events(void);
static void _manager_unsubscribe_wifi_events(void);

_Static_assert(CONNECTIVITY_MANAGER_SSID_MAX_BYTES ==
               WIFI_SERVICE_SSID_MAX_BYTES, "SSID limits must match");
_Static_assert(CONNECTIVITY_MANAGER_PASSWORD_MAX_BYTES ==
               WIFI_SERVICE_PASSWORD_MAX_BYTES, "password limits must match");
_Static_assert(CONNECTIVITY_MANAGER_MAX_SCAN_RECORDS ==
               WIFI_SERVICE_MAX_SCAN_RECORDS, "scan limits must match");

static manager_command_t *_manager_command_pool_acquire(
    const manager_command_t *command)
{
    manager_command_t *slot = NULL;
    xSemaphoreTake(s_manager.mutex, portMAX_DELAY);
    for (size_t index = 0U;
            index < CONNECTIVITY_MANAGER_COMMAND_POOL_CAPACITY; ++index)
    {
        if (!s_manager.command_pool_used[index])
        {
            s_manager.command_pool_used[index] = true;
            slot = &s_payloads.command_pool[index];
            *slot = *command;
            break;
        }
    }
    xSemaphoreGive(s_manager.mutex);
    return slot;
}

static void _manager_command_pool_release(manager_command_t *command)
{
    xSemaphoreTake(s_manager.mutex, portMAX_DELAY);
    for (size_t index = 0U;
            index < CONNECTIVITY_MANAGER_COMMAND_POOL_CAPACITY; ++index)
    {
        if (command == &s_payloads.command_pool[index])
        {
            _manager_secure_zero(command, sizeof(*command));
            s_manager.command_pool_used[index] = false;
            break;
        }
    }
    xSemaphoreGive(s_manager.mutex);
}

static uint64_t _manager_next_generation(void)
{
    uint64_t generation = atomic_fetch_add_explicit(
                              &s_manager_generation, 1U,
                              memory_order_relaxed) + 1U;
    if (generation == 0U)
    {
        generation = atomic_fetch_add_explicit(
                         &s_manager_generation, 1U,
                         memory_order_relaxed) + 1U;
    }
    return generation;
}

static manager_deadline_t _manager_deadline(uint32_t timeout_ms)
{
    manager_deadline_t deadline =
    {
        .started_at = xTaskGetTickCount(),
        .wait_forever = timeout_ms == CONNECTIVITY_MANAGER_WAIT_FOREVER,
    };
    if (!deadline.wait_forever)
    {
        deadline.duration = pdMS_TO_TICKS(timeout_ms);
        if (timeout_ms > 0U && deadline.duration == 0U)
        {
            deadline.duration = 1U;
        }
    }
    return deadline;
}

static TickType_t _manager_deadline_remaining(
    const manager_deadline_t *deadline)
{
    if (deadline->wait_forever)
    {
        return portMAX_DELAY;
    }
    const TickType_t elapsed = xTaskGetTickCount() - deadline->started_at;
    return elapsed >= deadline->duration ? 0U : deadline->duration - elapsed;
}

static uint32_t _manager_deadline_remaining_ms(
    const manager_deadline_t *deadline)
{
    if (deadline->wait_forever)
    {
        return CONNECTIVITY_MANAGER_WAIT_FOREVER;
    }
    const TickType_t remaining = _manager_deadline_remaining(deadline);
    if (remaining == 0U)
    {
        return 0U;
    }
    uint64_t remaining_ms = ((uint64_t)remaining * 1000U +
                             configTICK_RATE_HZ - 1U) /
                            configTICK_RATE_HZ;
    if (remaining_ms >= CONNECTIVITY_MANAGER_WAIT_FOREVER)
    {
        remaining_ms = CONNECTIVITY_MANAGER_WAIT_FOREVER - 1U;
    }
    return (uint32_t)remaining_ms;
}

static esp_err_t _manager_wait_worker_suspended(
    const manager_deadline_t *deadline)
{
    while (s_manager.worker != NULL &&
            eTaskGetState(s_manager.worker) != eSuspended)
    {
        if (_manager_deadline_remaining(deadline) == 0U)
        {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1U);
    }
    return ESP_OK;
}

static bool _manager_tick_reached(TickType_t now, TickType_t deadline)
{
    return (int32_t)(now - deadline) >= 0;
}

static bool _manager_api_acquire(void)
{
    if (atomic_load_explicit(&s_manager_lifecycle,
                             memory_order_acquire) !=
            MANAGER_LIFECYCLE_RUNNING)
    {
        return false;
    }
    atomic_fetch_add_explicit(&s_manager_api_users, 1U,
                              memory_order_acq_rel);
    if (atomic_load_explicit(&s_manager_lifecycle,
                             memory_order_acquire) ==
            MANAGER_LIFECYCLE_RUNNING)
    {
        return true;
    }
    atomic_fetch_sub_explicit(&s_manager_api_users, 1U,
                              memory_order_acq_rel);
    return false;
}

static void _manager_api_release(void)
{
    atomic_fetch_sub_explicit(&s_manager_api_users, 1U,
                              memory_order_release);
}

static void _manager_cache_status_snapshot(
    manager_worker_t *worker,
    const connectivity_manager_status_snapshot_t *snapshot)
{
    worker->status.generation = snapshot->generation;
    xSemaphoreTake(s_manager.mutex, portMAX_DELAY);
    s_payloads.status_cache = *snapshot;
    s_manager.cached_next_scan = worker->recovery_next_scan;
    xSemaphoreGive(s_manager.mutex);
}

static void _manager_cache_scan_snapshot(
    manager_worker_t *worker,
    const connectivity_manager_scan_snapshot_t *snapshot)
{
    worker->scan.generation = snapshot->generation;
    xSemaphoreTake(s_manager.mutex, portMAX_DELAY);
    s_payloads.scan_cache = *snapshot;
    xSemaphoreGive(s_manager.mutex);
}

static void _manager_publish_profiles(manager_worker_t *worker)
{
    connectivity_manager_profile_snapshot_t published;
    manager_build_profile_snapshot(worker, &published);
    published.generation = _manager_next_generation();
    worker->profile_generation = published.generation;
    xSemaphoreTake(s_manager.mutex, portMAX_DELAY);
    s_payloads.profile_cache = published;
    xSemaphoreGive(s_manager.mutex);
    const esp_err_t result = event_bus_publish(
                                 CONNECTIVITY_MANAGER_MSG,
                                 CONNECTIVITY_MANAGER_MSG_SUB_TYPE_PROFILE_SNAPSHOT,
                                 &published, sizeof(published),
                                 EVENT_BUS_PUBLISH_FLAG_UI_LATEST);
    if (result != ESP_OK)
    {
        LOG_W("profile publish failed: %d", (int)result);
    }
}

static esp_err_t _manager_dispatch_terminal(
    const manager_terminal_event_t *event)
{
    switch (event->type)
    {
    case MANAGER_TERMINAL_STATUS:
        return event_bus_publish(
                   CONNECTIVITY_MANAGER_MSG,
                   CONNECTIVITY_MANAGER_MSG_SUB_TYPE_STATUS_SNAPSHOT,
                   &event->payload.status, sizeof(event->payload.status),
                   EVENT_BUS_PUBLISH_FLAG_ATOMIC);
    case MANAGER_TERMINAL_SCAN:
        return event_bus_publish(
                   CONNECTIVITY_MANAGER_MSG,
                   CONNECTIVITY_MANAGER_MSG_SUB_TYPE_SCAN_SNAPSHOT,
                   &event->payload.scan, sizeof(event->payload.scan),
                   EVENT_BUS_PUBLISH_FLAG_ATOMIC);
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

static bool _manager_flush_terminal_outbox(void)
{
    while (s_manager.terminal_outbox_count > 0U)
    {
        manager_terminal_event_t *event =
            &s_payloads.terminal_outbox[s_manager.terminal_outbox_head];
        const esp_err_t result = _manager_dispatch_terminal(event);
        if (result != ESP_OK)
        {
            return false;
        }
        _manager_secure_zero(event, sizeof(*event));
        atomic_fetch_sub(&s_manager.outstanding, 1U);
        s_manager.terminal_outbox_head =
            (s_manager.terminal_outbox_head + 1U) %
            CONNECTIVITY_MANAGER_TERMINAL_OUTBOX_CAPACITY;
        --s_manager.terminal_outbox_count;
    }
    return true;
}

static void _manager_queue_terminal(const manager_terminal_event_t *event)
{
    if (!s_manager.terminal_outbox_count && _manager_dispatch_terminal(event) == ESP_OK)
    {
        atomic_fetch_sub(&s_manager.outstanding, 1U);
        return;
    }
    /* Admission reserves one slot through the final successful dispatch. */
    const size_t tail = (s_manager.terminal_outbox_head +
                         s_manager.terminal_outbox_count) %
                        CONNECTIVITY_MANAGER_TERMINAL_OUTBOX_CAPACITY;
    s_payloads.terminal_outbox[tail] = *event;
    ++s_manager.terminal_outbox_count;
}

static void _manager_report_stack_minimum_free(manager_worker_t *worker)
{
    const UBaseType_t minimum_free = uxTaskGetStackHighWaterMark(NULL);
    if (!worker->stack_minimum_reported ||
            minimum_free < worker->reported_stack_minimum_free)
    {
        worker->reported_stack_minimum_free = minimum_free;
        worker->stack_minimum_reported = true;
        LOG_I("stack minimum free=%u bytes", (unsigned)minimum_free);
    }
}

static void _manager_publish_status(
    manager_worker_t *worker,
    const connectivity_manager_status_snapshot_t *snapshot, uint32_t flags)
{
    connectivity_manager_status_snapshot_t published = *snapshot;
    published.generation = _manager_next_generation();
    _manager_cache_status_snapshot(worker, &published);
    const esp_err_t result = event_bus_publish(
                                 CONNECTIVITY_MANAGER_MSG,
                                 CONNECTIVITY_MANAGER_MSG_SUB_TYPE_STATUS_SNAPSHOT,
                                 &published, sizeof(published), flags);
    if (result != ESP_OK)
    {
        LOG_W("status publish failed: %d", (int)result);
    }
}

static void _manager_cache_status(manager_worker_t *worker)
{
    manager_project_status(worker);
    const connectivity_manager_operation_id_t owner = worker->mode != MANAGER_MODE_NONE ?
        worker->cycle_operation_id : worker->operation_kind == MANAGER_OPERATION_DISCONNECT ?
        worker->operation_id : 0U;
    if (owner == 0U && worker->status.operation_complete)
    {
        /* Keep the last terminal in the polling cache, but do not publish it
         * again as a second terminal during an unrelated status refresh. */
        connectivity_manager_status_snapshot_t terminal = worker->status;
        connectivity_manager_status_snapshot_t published = worker->status;
        published.operation_id = 0U;
        published.operation_complete = false;
        published.operation_canceled = false;
        _manager_publish_status(worker, &published,
                                EVENT_BUS_PUBLISH_FLAG_UI_LATEST);
        terminal.generation = _manager_next_generation();
        _manager_cache_status_snapshot(worker, &terminal);
        return;
    }
    worker->status.operation_id = owner;
    worker->status.operation_complete = false;
    worker->status.operation_canceled = false;
    _manager_publish_status(worker, &worker->status,
                            EVENT_BUS_PUBLISH_FLAG_UI_LATEST);
}

static void _manager_publish_status_terminal(
    manager_worker_t *worker,
    connectivity_manager_operation_id_t operation_id, esp_err_t result,
    connectivity_manager_failure_t failure)
{
    if (operation_id == 0U)
    {
        return;
    }
    manager_project_status(worker);
    connectivity_manager_status_snapshot_t terminal = worker->status;
    terminal.operation_id = operation_id;
    terminal.operation_complete = true;
    terminal.operation_canceled = result == ESP_ERR_NOT_FINISHED;
    terminal.last_error = result;
    terminal.failure = failure;
    terminal.generation = _manager_next_generation();
    _manager_cache_status_snapshot(worker, &terminal);
    manager_terminal_event_t event =
    {
        .type = MANAGER_TERMINAL_STATUS,
        .payload.status = terminal,
    };
    _manager_queue_terminal(&event);
    /* Keep the worker-side status in sync with the cached terminal. Without
     * this, the next non-terminal cache update clears operation_complete and
     * polling callers never observe the terminal. */
    worker->status.operation_id = operation_id;
    worker->status.operation_complete = true;
    worker->status.operation_canceled = terminal.operation_canceled;
    worker->status.last_error = result;
    worker->status.failure = terminal.failure;
    _manager_report_stack_minimum_free(worker);
}

static void _manager_publish_scan(
    manager_worker_t *worker,
    const connectivity_manager_scan_snapshot_t *snapshot, uint32_t flags)
{
    connectivity_manager_scan_snapshot_t published = *snapshot;
    if (published.running)
    {
        published.operation_canceled = false;
    }
    published.generation = _manager_next_generation();
    _manager_cache_scan_snapshot(worker, &published);
    const esp_err_t result = event_bus_publish(
                                 CONNECTIVITY_MANAGER_MSG,
                                 CONNECTIVITY_MANAGER_MSG_SUB_TYPE_SCAN_SNAPSHOT,
                                 &published, sizeof(published), flags);
    if (result != ESP_OK)
    {
        LOG_W("scan publish failed: %d", (int)result);
    }
}

static void _manager_cache_scan(manager_worker_t *worker)
{
    if (!worker->scan.running && worker->scan.operation_id != 0U &&
            worker->scan.operation_id != worker->cycle_operation_id)
    {
        connectivity_manager_scan_snapshot_t terminal = worker->scan;
        terminal.operation_canceled =
            terminal.last_error == ESP_ERR_NOT_FINISHED;
        terminal.generation = _manager_next_generation();
        _manager_cache_scan_snapshot(worker, &terminal);
        manager_terminal_event_t event =
        {
            .type = MANAGER_TERMINAL_SCAN,
            .payload.scan = terminal,
        };
        _manager_queue_terminal(&event);
        _manager_report_stack_minimum_free(worker);
        return;
    }
    _manager_publish_scan(worker, &worker->scan,
                          worker->scan.running ?
                          EVENT_BUS_PUBLISH_FLAG_UI_LATEST : 0U);
    if (!worker->stack_minimum_reported)
    {
        _manager_report_stack_minimum_free(worker);
    }
}

static void _manager_publish_scan_terminal(
    manager_worker_t *worker,
    connectivity_manager_operation_id_t operation_id, esp_err_t result)
{
    connectivity_manager_scan_snapshot_t terminal;
    memset(&terminal, 0, sizeof(terminal));
    terminal.operation_id = operation_id;
    terminal.last_error = result;
    terminal.operation_canceled = result == ESP_ERR_NOT_FINISHED;
    terminal.generation = _manager_next_generation();
    _manager_cache_scan_snapshot(worker, &terminal);
    manager_terminal_event_t event =
    {
        .type = MANAGER_TERMINAL_SCAN,
        .payload.scan = terminal,
    };
    _manager_queue_terminal(&event);
    _manager_report_stack_minimum_free(worker);
}

static connectivity_manager_failure_t _manager_map_failure(
    wifi_service_failure_t failure)
{
    switch (failure)
    {
    case WIFI_SERVICE_FAILURE_AUTHENTICATION:
        return CONNECTIVITY_MANAGER_FAILURE_AUTHENTICATION;
    case WIFI_SERVICE_FAILURE_AP_NOT_FOUND:
        return CONNECTIVITY_MANAGER_FAILURE_AP_NOT_FOUND;
    case WIFI_SERVICE_FAILURE_ASSOCIATION_TIMEOUT:
        return CONNECTIVITY_MANAGER_FAILURE_ASSOCIATION_TIMEOUT;
    case WIFI_SERVICE_FAILURE_DHCP_TIMEOUT:
        return CONNECTIVITY_MANAGER_FAILURE_DHCP_TIMEOUT;
    case WIFI_SERVICE_FAILURE_LINK_LOST:
        return CONNECTIVITY_MANAGER_FAILURE_LINK_LOST;
    case WIFI_SERVICE_FAILURE_DRIVER:
        return CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE;
    case WIFI_SERVICE_FAILURE_NONE:
    default:
        return CONNECTIVITY_MANAGER_FAILURE_NONE;
    }
}

static void _manager_publish_command_terminal(
    manager_worker_t *worker, const manager_command_t *command,
    esp_err_t result, connectivity_manager_failure_t failure)
{
    if (command->type == MANAGER_COMMAND_SCAN)
    {
        _manager_publish_scan_terminal(worker, command->operation_id, result);
        return;
    }
    _manager_publish_status_terminal(worker, command->operation_id, result,
                                     failure);
}

static connectivity_manager_failure_t _manager_storage_failure(esp_err_t result)
{
    if (result == ESP_OK)
    {
        return CONNECTIVITY_MANAGER_FAILURE_NONE;
    }
    return result == ESP_ERR_INVALID_ARG || result == ESP_ERR_INVALID_STATE ?
           CONNECTIVITY_MANAGER_FAILURE_INTERNAL : CONNECTIVITY_MANAGER_FAILURE_STORAGE;
}

#define MANAGER_SAVED_RECHECK_MS (10U * 60U * 1000U)

static bool _manager_sharing(const manager_worker_t *worker)
{
    return worker->config->sharing_available && worker->config->sharing_available();
}

static esp_err_t _manager_power_off(manager_worker_t *worker, bool expired,
                                    connectivity_manager_failure_t *failure)
{
    manager_radio_use(worker, MANAGER_RADIO_OFF);
    worker->status.radio_idle_timeout = expired;
    manager_clear_target(worker);
    manager_clear_link(worker);
    const esp_err_t stop = manager_radio_stop(worker, CONNECTIVITY_MANAGER_RADIO_STOP_WAIT_MS);
    const esp_err_t store = manager_commit_policy(worker);
    if (stop != ESP_OK)
    {
        *failure = CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE;
        return stop;
    }
    if (store != ESP_OK)
    {
        *failure = CONNECTIVITY_MANAGER_FAILURE_STORAGE;
    }
    return store;
}

static void _manager_finish(manager_worker_t *worker, manager_end_t reason,
                            esp_err_t result, connectivity_manager_failure_t failure)
{
    const connectivity_manager_operation_id_t owner = worker->cycle_operation_id;
    const TickType_t now = xTaskGetTickCount();
    const bool sweep = manager_sweeping(worker);
    const bool expired = reason == MANAGER_END_EXPIRED ||
                         (manager_recovering(worker) && reason == MANAGER_END_FAILURE &&
                          _manager_tick_reached(now, worker->cycle_retry_deadline));
    /* Preserve the user's switch while parking the physical radio. A later
     * probe runs a single sweep and never opens another five-minute window. */
    const bool park = worker->desired_enabled && worker->profile_count &&
                      ((expired && manager_recovering(worker) && _manager_sharing(worker)) ||
                       (worker->mode == MANAGER_MODE_PROBE && reason == MANAGER_END_FAILURE));
    const manager_disposition_t disposition = manager_finish_cycle(worker, reason, failure, now);
    manager_clear_target(worker);
    if (worker->ipv4 && disposition == MANAGER_IDLE_RADIO)
    {
        manager_transition(worker, MANAGER_PHASE_CONNECTED);
        manager_radio_use(worker, MANAGER_RADIO_ACTIVE);
    }
    else if (park)
    {
        manager_radio_use(worker, MANAGER_RADIO_PARKED);
        worker->recovery_next_scan = now + pdMS_TO_TICKS(MANAGER_SAVED_RECHECK_MS);
        const esp_err_t stopped = manager_radio_stop(worker, CONNECTIVITY_MANAGER_RADIO_STOP_WAIT_MS);
        if (stopped != ESP_OK)
        {
            result = stopped;
            failure = CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE;
        }
    }
    else if (worker->radio_fault && reason == MANAGER_END_FAILURE)
    {
        manager_radio_use(worker, MANAGER_RADIO_OFF);
        if (sweep)
        {
            const esp_err_t store = manager_commit_policy(worker);
            if (store != ESP_OK)
            {
                LOG_W("failed to persist Wi-Fi shutdown: %d", (int)store);
            }
        }
    }
    else if (disposition == MANAGER_STOP_RADIO)
    {
        const esp_err_t shutdown = _manager_power_off(worker, expired, &failure);
        if (shutdown != ESP_OK)
        {
            result = shutdown;
        }
    }
    else if (disposition == MANAGER_IDLE_RADIO)
    {
        manager_radio_use(worker, MANAGER_RADIO_IDLE_WINDOW);
    }
    worker->status.last_error = result;
    worker->status.failure = failure;
    if (owner)
    {
        _manager_publish_status_terminal(worker, owner, result, failure);
    }
    else
    {
        worker->status.operation_complete = false;
        _manager_cache_status(worker);
    }
}

static void _manager_cancel_cycle(manager_worker_t *worker)
{
    if (worker->mode != MANAGER_MODE_NONE)
    {
        _manager_finish(worker, MANAGER_END_CANCELED, ESP_ERR_NOT_FINISHED,
                        CONNECTIVITY_MANAGER_FAILURE_NONE);
    }
}

static void _manager_start_attempt(manager_worker_t *worker)
{
    manager_transition(worker, MANAGER_PHASE_CONNECTING);
    worker->operation_kind = MANAGER_OPERATION_CONNECT;
    worker->operation_id = worker->cycle_operation_id;
    worker->status.last_error = ESP_OK;
    worker->status.failure = CONNECTIVITY_MANAGER_FAILURE_NONE;
    esp_err_t result = manager_radio_start(worker);
    if (result == ESP_OK)
    {
        result = manager_submit_connect(worker);
    }
    if (result != ESP_OK)
    {
        manager_operation_retire(worker);
        _manager_finish(worker, MANAGER_END_FAILURE, result, CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE);
        return;
    }
    _manager_cache_status(worker);
}

static void _manager_next_candidate(manager_worker_t *worker)
{
    const uint8_t index = manager_attempt_next(worker);
    if (index == CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE)
    {
        _manager_finish(worker, MANAGER_END_FAILURE, worker->cycle_result, worker->cycle_failure);
        return;
    }
    manager_set_saved_target_index(worker, index);
    worker->active_command = worker->cycle_operation_id ? MANAGER_COMMAND_RECONNECT : MANAGER_COMMAND_AUTO;
    _manager_start_attempt(worker);
}

static void _manager_scan_failed(manager_worker_t *worker, esp_err_t result)
{
    if (!manager_retry_scan(worker, xTaskGetTickCount()))
    {
        _manager_finish(worker, MANAGER_END_FAILURE, result, CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE);
        return;
    }
    worker->status.failure = CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE;
    worker->status.last_error = result;
    _manager_cache_status(worker);
}

static void _manager_scan_candidates(manager_worker_t *worker)
{
    manager_transition(worker, MANAGER_PHASE_SCANNING);
    worker->operation_kind = MANAGER_OPERATION_SCAN;
    worker->active_command = worker->cycle_operation_id ? MANAGER_COMMAND_RECONNECT : MANAGER_COMMAND_AUTO;
    worker->operation_id = worker->cycle_operation_id;
    worker->status.failure = CONNECTIVITY_MANAGER_FAILURE_NONE;
    worker->status.last_error = ESP_OK;
    ++worker->cycle_scan_attempts;
    const esp_err_t result = manager_submit_scan(worker);
    if (result != ESP_OK)
    {
        manager_operation_retire(worker);
        _manager_scan_failed(worker, result);
        return;
    }
    _manager_cache_status(worker);
}

static void _manager_start_sweep(manager_worker_t *worker,
                                 connectivity_manager_operation_id_t owner, uint8_t start)
{
    manager_clear_target(worker);
    manager_mode_t mode = owner ? MANAGER_MODE_FOREGROUND : MANAGER_MODE_AUTO;
    if (!owner && worker->radio_use == MANAGER_RADIO_PARKED)
    {
        mode = MANAGER_MODE_PROBE;
    }
    manager_begin_cycle(worker, mode, start, owner, xTaskGetTickCount());
    manager_radio_use(worker, MANAGER_RADIO_ACTIVE);
    worker->status.operation_complete = false;
    esp_err_t result = manager_commit_policy(worker);
    if (result != ESP_OK)
    {
        _manager_finish(worker, MANAGER_END_FAILURE, result, CONNECTIVITY_MANAGER_FAILURE_STORAGE);
        return;
    }
    result = manager_radio_start(worker);
    if (result != ESP_OK)
    {
        _manager_finish(worker, MANAGER_END_FAILURE, result, CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE);
        return;
    }
    _manager_scan_candidates(worker);
}

static void _manager_record_connection(manager_worker_t *worker,
                                       connectivity_manager_operation_id_t operation,
                                       const manager_profile_entry_t *requested)
{
    worker->status.link_operation_id = operation;
    memset(worker->status.requested_ssid, 0, sizeof(worker->status.requested_ssid));
    if (operation != 0U)
    {
        memcpy(worker->status.requested_ssid, requested->ssid, requested->ssid_length);
    }
}

static void _manager_connected(manager_worker_t *worker, uint32_t ipv4)
{
    const bool candidate = worker->target_kind == MANAGER_TARGET_CANDIDATE;
    bool changed;
    worker->link = worker->target;
    worker->ipv4 = ipv4;
    const esp_err_t result = candidate ? manager_save_profile(worker, &worker->link, &changed) :
                             manager_select_profile(worker, &changed);
    const manager_profile_entry_t *requested = worker->mode == MANAGER_MODE_FOREGROUND ?
        &worker->profiles[worker->cycle_start_index] : &worker->link;
    _manager_record_connection(worker, result == ESP_OK ? worker->cycle_operation_id : 0U, requested);
    if (changed && result == ESP_OK)
    {
        _manager_publish_profiles(worker);
    }
    _manager_finish(worker, MANAGER_END_CONNECTED, result, _manager_storage_failure(result));
}

static void _manager_connect_terminal(manager_worker_t *worker,
                                      const wifi_service_status_snapshot_t *status)
{
    const manager_cancel_intent_t intent = manager_operation_outcome(worker, status);
    manager_operation_retire(worker);
    if (intent == MANAGER_CANCEL_RESELECT)
    {
        manager_pause(worker, MANAGER_PHASE_RECOVERY_WAIT);
        return;
    }
    if (intent == MANAGER_CANCEL_END)
    {
        _manager_cancel_cycle(worker);
        return;
    }
    if (status->operation_result == ESP_OK && status->operation_failure == WIFI_SERVICE_FAILURE_NONE &&
            status->state == WIFI_SERVICE_STATE_IP_READY && status->ipv4_address)
    {
        _manager_connected(worker, status->ipv4_address);
        return;
    }
    const esp_err_t result = status->operation_result == ESP_OK ?
                             ESP_ERR_INVALID_STATE : status->operation_result;
    const connectivity_manager_failure_t failure = status->operation_failure == WIFI_SERVICE_FAILURE_NONE ?
        CONNECTIVITY_MANAGER_FAILURE_INTERNAL : _manager_map_failure(status->operation_failure);
    if (!manager_sweeping(worker) || failure == CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE ||
            failure == CONNECTIVITY_MANAGER_FAILURE_INTERNAL)
    {
        _manager_finish(worker, MANAGER_END_FAILURE, result, failure);
        return;
    }
    worker->cycle_result = result;
    worker->cycle_failure = failure;
    worker->status.failure = failure;
    worker->status.last_error = result;
    const bool retry = manager_retry_attempt(worker, failure, xTaskGetTickCount());
    if (worker->pending_command_valid && worker->pending_command.type == MANAGER_COMMAND_SCAN)
    {
        manager_pause(worker, retry ? MANAGER_PHASE_ATTEMPT_RETRY : MANAGER_PHASE_IDLE);
    }
    else if (!retry)
    {
        _manager_next_candidate(worker);
        return;
    }
    _manager_cache_status(worker);
}

static void _manager_remove(manager_worker_t *worker, uint8_t index, bool disconnected,
                            connectivity_manager_operation_id_t operation)
{
    const bool stop = disconnected || (worker->profile_count == 1U && !worker->ipv4);
    esp_err_t result = manager_delete_profile(worker, index, stop);
    connectivity_manager_failure_t failure = _manager_storage_failure(result);
    if (result == ESP_OK)
    {
        if (stop)
        {
            _manager_cancel_cycle(worker);
            result = _manager_power_off(worker, false, &failure);
        }
        _manager_publish_profiles(worker);
    }
    else if (disconnected)
    {
        manager_radio_use(worker, MANAGER_RADIO_IDLE_WINDOW);
    }
    _manager_publish_status_terminal(worker, operation, result, failure);
}

static void _manager_disconnect_terminal(manager_worker_t *worker, const wifi_service_status_snapshot_t *status)
{
    const connectivity_manager_operation_id_t operation = worker->operation_id;
    manager_operation_retire(worker);
    if (!status->ipv4_address)
    {
        manager_clear_link(worker);
        manager_transition(worker, MANAGER_PHASE_IDLE);
    }
    if (!status->operation_canceled && status->operation_result == ESP_OK && !worker->ipv4)
    {
        _manager_remove(worker, worker->pending_removal, true, operation);
        return;
    }
    if (!worker->ipv4 && !worker->radio_fault)
    {
        manager_radio_use(worker, MANAGER_RADIO_IDLE_WINDOW);
    }
    const esp_err_t result = status->operation_canceled ? ESP_ERR_NOT_FINISHED :
                             status->operation_result == ESP_OK ? ESP_ERR_INVALID_STATE : status->operation_result;
    _manager_publish_status_terminal(worker, operation, result, _manager_map_failure(status->operation_failure));
}

static void _manager_poll_status(manager_worker_t *worker)
{
    wifi_service_status_snapshot_t status;
    if (!worker->session_id || worker->lifecycle != MANAGER_RUNNING ||
            wifi_service_get_status(&status) != ESP_OK || status.generation == worker->service_status_generation)
    {
        return;
    }
    worker->service_status_generation = status.generation;
    manager_radio_observe(worker);
    worker->radio_fault = status.state == WIFI_SERVICE_STATE_OFFLINE;
    const bool matching = worker->service_operation_id != 0U &&
                          status.session_id == worker->session_id &&
                          status.operation_id == worker->service_operation_id;
    if (worker->operation_kind == MANAGER_OPERATION_CONNECT && matching)
    {
        if (!status.ipv4_address)
        {
            manager_clear_link(worker);
        }
        else if (worker->ipv4 && status.operation_canceled)
        {
            worker->ipv4 = status.ipv4_address;
        }
        if (status.operation_complete)
        {
            _manager_connect_terminal(worker, &status);
            return;
        }
        if (status.state == WIFI_SERVICE_STATE_WAITING_IP)
        {
            manager_transition(worker, MANAGER_PHASE_WAITING_IP);
        }
    }
    else if (worker->operation_kind == MANAGER_OPERATION_DISCONNECT)
    {
        if (matching && status.operation_complete)
        {
            _manager_disconnect_terminal(worker, &status);
        }
        return;
    }
    else if (worker->radio_fault && worker->mode != MANAGER_MODE_NONE &&
             worker->operation_kind == MANAGER_OPERATION_NONE)
    {
        _manager_finish(worker, MANAGER_END_FAILURE, status.last_error,
                        CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE);
        return;
    }
    else if (worker->ipv4)
    {
        if (status.ipv4_address)
        {
            worker->ipv4 = status.ipv4_address;
        }
        else if (status.state == WIFI_SERVICE_STATE_IDLE || worker->radio_fault ||
                 status.state == WIFI_SERVICE_STATE_SUSPENDED)
        {
            const uint8_t previous = manager_find_profile(worker, worker->link.ssid, worker->link.ssid_length);
            manager_clear_link(worker);
            if (worker->mode != MANAGER_MODE_NONE)
            {
                _manager_cache_status(worker);
                return;
            }
            manager_transition(worker, MANAGER_PHASE_IDLE);
            worker->status.operation_complete = false;
            worker->status.failure = _manager_map_failure(status.failure);
            worker->status.last_error = status.last_error;
            if (worker->profile_count && !worker->radio_fault)
            {
                const uint8_t start = previous < worker->profile_count ? previous : worker->active_index;
                if (worker->operation_kind == MANAGER_OPERATION_NONE)
                {
                    _manager_start_sweep(worker, 0U, start);
                    return;
                }
                worker->cycle_start_index = start;
                manager_pause(worker, MANAGER_PHASE_RECOVERY_WAIT);
            }
            else
            {
                manager_radio_use(worker, worker->radio_fault ? MANAGER_RADIO_OFF : MANAGER_RADIO_IDLE_WINDOW);
            }
        }
    }
    _manager_cache_status(worker);
}

static void _manager_poll_scan(manager_worker_t *worker)
{
    wifi_service_scan_snapshot_t scan;
    if (worker->operation_kind != MANAGER_OPERATION_SCAN ||
            wifi_service_get_scan_snapshot(&scan) != ESP_OK ||
            scan.session_id != worker->session_id ||
            scan.operation_id != worker->service_operation_id ||
            scan.generation == worker->service_scan_generation)
    {
        return;
    }
    worker->service_scan_generation = scan.generation;
    manager_project_scan(worker, &scan);
    const bool cycle = worker->active_command != MANAGER_COMMAND_SCAN;
    const manager_cancel_intent_t intent = worker->cancel_intent;
    if (worker->scan.running)
    {
        _manager_cache_scan(worker);
        return;
    }
    manager_operation_retire(worker);
    if (!cycle)
    {
        if (worker->radio_use == MANAGER_RADIO_TRANSIENT_SCAN || worker->radio_use == MANAGER_RADIO_PARKED)
        {
            if (worker->radio_use == MANAGER_RADIO_TRANSIENT_SCAN)
            {
                manager_radio_use(worker, MANAGER_RADIO_OFF);
            }
            if (worker->lifecycle == MANAGER_RUNNING)
            {
                const esp_err_t stop = manager_radio_stop(worker, CONNECTIVITY_MANAGER_RADIO_STOP_WAIT_MS);
                if (stop != ESP_OK)
                {
                    worker->scan.last_error = stop;
                }
            }
        }
        _manager_cache_status(worker);
        _manager_cache_scan(worker);
        return;
    }
    _manager_cache_scan(worker);
    if (worker->radio_fault)
    {
        _manager_finish(worker, MANAGER_END_FAILURE, scan.last_error != ESP_OK ? scan.last_error : ESP_FAIL,
                        CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE);
    }
    else if (intent == MANAGER_CANCEL_END)
    {
        _manager_cancel_cycle(worker);
    }
    else if (intent == MANAGER_CANCEL_RESELECT)
    {
        manager_pause(worker, MANAGER_PHASE_RECOVERY_WAIT);
    }
    else if (worker->lifecycle == MANAGER_SUSPENDED || scan.operation_canceled || intent == MANAGER_CANCEL_PAUSE)
    {
        manager_pause(worker, MANAGER_PHASE_SCANNING);
    }
    else if (scan.last_error != ESP_OK)
    {
        _manager_scan_failed(worker, scan.last_error);
    }
    else
    {
        worker->scan_matched_mask = scan.matched_mask & ~worker->rejected_profiles;
        worker->cycle_result = ESP_ERR_NOT_FOUND;
        worker->cycle_failure = (scan.matched_mask & worker->rejected_profiles) ?
                                CONNECTIVITY_MANAGER_FAILURE_AUTHENTICATION :
                                CONNECTIVITY_MANAGER_FAILURE_AP_NOT_FOUND;
        manager_attempt_begin(worker, worker->cycle_start_index);
        _manager_next_candidate(worker);
    }
}

static void _manager_cancel_pending(manager_worker_t *worker)
{
    if (worker->pending_command_valid)
    {
        _manager_publish_command_terminal(worker, &worker->pending_command, ESP_ERR_NOT_FINISHED,
                                          CONNECTIVITY_MANAGER_FAILURE_NONE);
        _manager_secure_zero(&worker->pending_command, sizeof(worker->pending_command));
        worker->pending_command_valid = false;
    }
}

static esp_err_t _manager_request_cancel(manager_worker_t *worker, manager_cancel_intent_t intent)
{
    if (worker->cancel_intent != MANAGER_CANCEL_NONE)
    {
        manager_operation_interrupt(worker, intent, xTaskGetTickCount());
        return ESP_OK;
    }
    wifi_service_cancel_disposition_t disposition = WIFI_SERVICE_CANCEL_FAILURE;
    const esp_err_t result = wifi_service_cancel(worker->session_id, worker->service_operation_id,
        &disposition);
    if (result != ESP_OK)
    {
        return result;
    }
    if (disposition == WIFI_SERVICE_CANCEL_FAILURE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    manager_operation_interrupt(worker, intent, xTaskGetTickCount());
    return ESP_OK;
}

static void _manager_command_cancel(manager_worker_t *worker, const manager_command_t *command)
{
    if (worker->pending_command_valid && worker->pending_command.operation_id == command->operation_id)
    {
        _manager_cancel_pending(worker);
    }
    else if (worker->operation_kind != MANAGER_OPERATION_NONE &&
             worker->operation_id == command->operation_id)
    {
        const esp_err_t result = _manager_request_cancel(worker, MANAGER_CANCEL_END);
        if (result != ESP_OK)
        {
            _manager_poll_status(worker);
            _manager_poll_scan(worker);
        }
    }
    else if (worker->cycle_operation_id == command->operation_id)
    {
        _manager_cancel_cycle(worker);
    }
}

static bool _manager_prepare_command(manager_worker_t *worker, const manager_command_t *command)
{
    const bool running = worker->operation_kind != MANAGER_OPERATION_NONE;
    manager_cancel_intent_t intent;
    if (!manager_operation_plan(worker, command->type, &intent))
    {
        _manager_publish_command_terminal(worker, command, ESP_ERR_INVALID_STATE,
                                          CONNECTIVITY_MANAGER_FAILURE_INTERNAL);
        return false;
    }
    if (running && intent != MANAGER_CANCEL_NONE)
    {
        const esp_err_t result = _manager_request_cancel(worker, intent);
        if (result != ESP_OK)
        {
            _manager_publish_command_terminal(worker, command, result, CONNECTIVITY_MANAGER_FAILURE_INTERNAL);
            return false;
        }
    }
    _manager_cancel_pending(worker);
    if (!running && worker->mode != MANAGER_MODE_NONE)
    {
        if (intent == MANAGER_CANCEL_PAUSE)
        {
            if (worker->phase != MANAGER_PHASE_PAUSED && worker->phase != MANAGER_PHASE_RECOVERY_WAIT)
            {
                manager_pause(worker, worker->phase);
            }
        }
        else if (intent == MANAGER_CANCEL_RESELECT)
        {
            if (worker->phase != MANAGER_PHASE_RECOVERY_WAIT)
            {
                manager_pause(worker, MANAGER_PHASE_RECOVERY_WAIT);
            }
        }
        else
        {
            _manager_cancel_cycle(worker);
        }
    }
    if (running || worker->lifecycle != MANAGER_RUNNING)
    {
        worker->pending_command = *command;
        worker->pending_command_valid = true;
        return false;
    }
    return true;
}

static void _manager_command_scan(manager_worker_t *worker, const manager_command_t *command)
{
    manager_refresh_idle_window(worker);
    if (!worker->desired_enabled)
    {
        manager_radio_use(worker, MANAGER_RADIO_TRANSIENT_SCAN);
    }
    esp_err_t result = manager_radio_start(worker);
    if (result == ESP_OK)
    {
        result = wifi_service_request_scan(worker->session_id, &worker->service_operation_id);
    }
    if (result != ESP_OK)
    {
        if (worker->radio_use == MANAGER_RADIO_TRANSIENT_SCAN || worker->radio_use == MANAGER_RADIO_PARKED)
        {
            if (worker->radio_use == MANAGER_RADIO_TRANSIENT_SCAN)
            {
                manager_radio_use(worker, MANAGER_RADIO_OFF);
            }
            manager_radio_stop(worker, CONNECTIVITY_MANAGER_RADIO_STOP_WAIT_MS);
        }
        _manager_cache_status(worker);
        _manager_publish_scan_terminal(worker, command->operation_id, result);
        return;
    }
    worker->operation_kind = MANAGER_OPERATION_SCAN;
    worker->active_command = MANAGER_COMMAND_SCAN;
    worker->operation_id = command->operation_id;
    worker->status.operation_complete = false;
    worker->scan.operation_id = command->operation_id;
    worker->scan.running = true;
    worker->scan.last_error = ESP_OK;
    _manager_cache_scan(worker);
}

static void _manager_command_connect(manager_worker_t *worker, const manager_command_t *command)
{
    manager_clear_target(worker);
    if (command->type == MANAGER_COMMAND_CONNECT_NETWORK)
    {
        manager_set_saved_target_index(worker, manager_find_profile(worker, command->credentials.ssid,
                command->credentials.ssid_length));
    }
    else
    {
        worker->target = command->credentials;
        worker->target_kind = MANAGER_TARGET_CANDIDATE;
    }
    manager_radio_use(worker, MANAGER_RADIO_ACTIVE);
    manager_begin_cycle(worker, MANAGER_MODE_MANUAL, 0U, command->operation_id, xTaskGetTickCount());
    worker->active_command = command->type;
    _manager_start_attempt(worker);
}

static void _manager_command_save_profile(manager_worker_t *worker, const manager_command_t *command)
{
    manager_refresh_idle_window(worker);
    bool changed;
    const esp_err_t result = manager_save_profile(worker, &command->credentials, &changed);
    if (changed)
    {
        _manager_publish_profiles(worker);
    }
    _manager_publish_status_terminal(worker, command->operation_id, result, _manager_storage_failure(result));
}

static void _manager_command_wifi_disable(manager_worker_t *worker, const manager_command_t *command)
{
    manager_finish_cycle(worker, MANAGER_END_DISABLED, CONNECTIVITY_MANAGER_FAILURE_NONE, xTaskGetTickCount());
    connectivity_manager_failure_t failure = CONNECTIVITY_MANAGER_FAILURE_NONE;
    const esp_err_t result = _manager_power_off(worker, false, &failure);
    _manager_publish_status_terminal(worker, command->operation_id, result, failure);
}

static void _manager_command_power(manager_worker_t *worker, const manager_command_t *command)
{
    const bool strict = command->type == MANAGER_COMMAND_RECONNECT;
    if (worker->ipv4 && (!strict ||
                         (manager_link_persisted(worker) && worker->active_index ==
                          manager_find_profile(worker, worker->link.ssid, worker->link.ssid_length))))
    {
        const esp_err_t result = manager_commit_policy(worker);
        if (strict && result == ESP_OK)
        {
            _manager_record_connection(worker, command->operation_id, &worker->link);
        }
        _manager_publish_status_terminal(worker, command->operation_id, result, _manager_storage_failure(result));
        return;
    }
    if (strict)
    {
        _manager_start_sweep(worker, command->operation_id, worker->active_index);
        return;
    }
    esp_err_t result = manager_radio_start(worker);
    connectivity_manager_failure_t failure = CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE;
    if (result == ESP_OK)
    {
        manager_radio_use(worker, worker->profile_count ? MANAGER_RADIO_ACTIVE : MANAGER_RADIO_IDLE_WINDOW);
        result = manager_commit_policy(worker);
        failure = _manager_storage_failure(result);
        if (result != ESP_OK)
        {
            _manager_power_off(worker, false, &failure);
        }
    }
    else
    {
        worker->radio_fault = true;
        manager_radio_use(worker, MANAGER_RADIO_OFF);
    }
    _manager_publish_status_terminal(worker, command->operation_id, result, failure);
    if (result == ESP_OK && worker->profile_count)
    {
        _manager_start_sweep(worker, 0U, worker->active_index);
    }
}

static void _manager_command_forget(manager_worker_t *worker, const manager_command_t *command)
{
    if (!worker->profile_count)
    {
        _manager_publish_status_terminal(worker, command->operation_id, ESP_ERR_NOT_FOUND,
                                         CONNECTIVITY_MANAGER_FAILURE_NONE);
        return;
    }
    manager_clear_target(worker);
    manager_clear_link(worker);
    manager_transition(worker, MANAGER_PHASE_IDLE);
    manager_radio_use(worker, MANAGER_RADIO_OFF);
    worker->status.radio_idle_timeout = false;
    esp_err_t result = manager_radio_stop(worker, CONNECTIVITY_MANAGER_RADIO_STOP_WAIT_MS);
    connectivity_manager_failure_t failure = CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE;
    if (result == ESP_OK)
    {
        result = manager_erase_profiles(worker);
        failure = _manager_storage_failure(result);
        if (result == ESP_OK)
        {
            _manager_publish_profiles(worker);
        }
    }
    _manager_publish_status_terminal(worker, command->operation_id, result, failure);
}

static void _manager_command_forget_network(manager_worker_t *worker, const manager_command_t *command)
{
    const uint8_t index = manager_find_profile(worker, command->credentials.ssid, command->credentials.ssid_length);
    if (!worker->ipv4 || worker->link.security != worker->profiles[index].security ||
            manager_find_profile(worker, worker->link.ssid, worker->link.ssid_length) != index)
    {
        _manager_remove(worker, index, false, command->operation_id);
        return;
    }
    const esp_err_t result = wifi_service_request_disconnect(worker->session_id, &worker->service_operation_id);
    if (result != ESP_OK)
    {
        _manager_publish_status_terminal(worker, command->operation_id, result,
                                         CONNECTIVITY_MANAGER_FAILURE_INTERNAL);
        return;
    }
    worker->pending_removal = index;
    worker->operation_kind = MANAGER_OPERATION_DISCONNECT;
    worker->active_command = command->type;
    worker->operation_id = command->operation_id;
    _manager_cache_status(worker);
}

static void _manager_process_command(manager_worker_t *worker,
                                     const manager_command_t *command,
                                     bool *stop);
static void _manager_run_pending(manager_worker_t *worker)
{
    if (!worker->pending_command_valid)
    {
        return;
    }
    manager_command_t command = worker->pending_command;
    _manager_secure_zero(&worker->pending_command,
                         sizeof(worker->pending_command));
    worker->pending_command_valid = false;
    bool stop = false;
    _manager_process_command(worker, &command, &stop);
    _manager_secure_zero(&command, sizeof(command));
}

static void _manager_resume_cycle(manager_worker_t *worker)
{
    const manager_phase_t resume = worker->resume_phase;
    const bool changed = worker->profile_generation != worker->cycle_profile_generation;
    if (!worker->desired_enabled || (changed && worker->cycle_operation_id))
    {
        _manager_cancel_cycle(worker);
        manager_transition(worker, MANAGER_PHASE_IDLE);
        return;
    }
    if (resume == MANAGER_PHASE_RECOVERY_WAIT || changed)
    {
        if (worker->profile_count)
        {
            _manager_start_sweep(worker, 0U, changed ? worker->active_index : worker->cycle_start_index);
        }
        else
        {
            manager_transition(worker, MANAGER_PHASE_IDLE);
            manager_radio_use(worker, MANAGER_RADIO_IDLE_WINDOW);
            _manager_cache_status(worker);
        }
        return;
    }
    manager_transition(worker, resume);
    if (resume == MANAGER_PHASE_SCANNING)
    {
        --worker->cycle_scan_attempts;
        _manager_scan_candidates(worker);
    }
    else if (resume == MANAGER_PHASE_CONNECTING)
    {
        worker->active_command = worker->mode == MANAGER_MODE_MANUAL ?
                                 (worker->target_kind == MANAGER_TARGET_CANDIDATE ?
                                  MANAGER_COMMAND_CONNECT : MANAGER_COMMAND_CONNECT_NETWORK) :
                                 worker->cycle_operation_id ? MANAGER_COMMAND_RECONNECT : MANAGER_COMMAND_AUTO;
        _manager_start_attempt(worker);
    }
    else if (resume == MANAGER_PHASE_IDLE)
    {
        _manager_next_candidate(worker);
    }
    else
    {
        _manager_cache_status(worker);
    }
}

static void _manager_continue_policy(manager_worker_t *worker)
{
    if (worker->lifecycle != MANAGER_RUNNING ||
            atomic_load_explicit(&s_manager_lifecycle, memory_order_acquire) != MANAGER_LIFECYCLE_RUNNING)
    {
        return;
    }
    const TickType_t now = xTaskGetTickCount();
    if (worker->cancel_intent != MANAGER_CANCEL_NONE &&
            _manager_tick_reached(now, worker->handoff_deadline))
    {
        const manager_operation_kind_t kind = worker->operation_kind;
        const connectivity_manager_operation_id_t owner = worker->operation_id;
        manager_operation_retire(worker);
        manager_clear_link(worker);
        const esp_err_t stop = manager_radio_stop(worker, CONNECTIVITY_MANAGER_RADIO_WAIT_MS);
        const esp_err_t error = stop == ESP_OK ? ESP_ERR_TIMEOUT : stop;
        if (kind == MANAGER_OPERATION_SCAN)
        {
            worker->scan.operation_id = owner;
            worker->scan.running = false;
            worker->scan.last_error = error;
            worker->scan.operation_canceled = false;
            _manager_cache_scan(worker);
        }
        if (worker->mode != MANAGER_MODE_NONE)
        {
            _manager_finish(worker, MANAGER_END_FAILURE, error, CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE);
        }
        else
        {
            manager_radio_use(worker, MANAGER_RADIO_OFF);
            manager_transition(worker, MANAGER_PHASE_IDLE);
            if (kind == MANAGER_OPERATION_DISCONNECT)
            {
                _manager_publish_status_terminal(worker, owner, error, CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE);
            }
            else
            {
                _manager_cache_status(worker);
            }
        }
        return;
    }
    if (worker->operation_kind == MANAGER_OPERATION_NONE && worker->pending_command_valid)
    {
        _manager_run_pending(worker);
        return;
    }
    if (worker->operation_kind == MANAGER_OPERATION_NONE &&
            worker->radio_use == MANAGER_RADIO_IDLE_WINDOW && worker->config->no_profile_radio_window_ms &&
            _manager_tick_reached(now, worker->radio_idle_deadline))
    {
        _manager_finish(worker, MANAGER_END_EXPIRED, ESP_OK, CONNECTIVITY_MANAGER_FAILURE_NONE);
        return;
    }
    if (manager_sweeping(worker) && worker->active_command != MANAGER_COMMAND_SCAN &&
            _manager_tick_reached(now, worker->cycle_retry_deadline))
    {
        const bool recovery = manager_recovering(worker);
        if (worker->operation_kind == MANAGER_OPERATION_SCAN)
        {
            worker->scan.operation_id = worker->operation_id;
            worker->scan.running = false;
            worker->scan.operation_canceled = false;
            worker->scan.last_error = ESP_ERR_TIMEOUT;
            _manager_cache_scan(worker);
        }
        manager_operation_retire(worker);
        _manager_finish(worker, recovery ? MANAGER_END_EXPIRED : MANAGER_END_FAILURE,
                        recovery ? ESP_OK : ESP_ERR_TIMEOUT,
                        recovery ? CONNECTIVITY_MANAGER_FAILURE_NONE :
                        CONNECTIVITY_MANAGER_FAILURE_ASSOCIATION_TIMEOUT);
        return;
    }
    if (worker->operation_kind != MANAGER_OPERATION_NONE)
    {
        return;
    }
    if (worker->radio_use == MANAGER_RADIO_PARKED &&
            _manager_tick_reached(now, worker->recovery_next_scan))
    {
        if (worker->profile_count && _manager_sharing(worker) && worker->config->recovery_idle &&
                worker->config->recovery_idle())
        {
            _manager_start_sweep(worker, 0U, worker->active_index);
        }
        else
        {
            worker->recovery_next_scan = now + pdMS_TO_TICKS(MANAGER_SAVED_RECHECK_MS);
            _manager_cache_status(worker);
        }
    }
    else if (worker->phase == MANAGER_PHASE_PAUSED)
    {
        _manager_resume_cycle(worker);
    }
    else if (worker->phase == MANAGER_PHASE_RECOVERY_WAIT &&
             _manager_tick_reached(now, worker->recovery_next_scan))
    {
        _manager_start_sweep(worker, 0U, worker->active_index);
    }
    else if (worker->phase == MANAGER_PHASE_SCAN_RETRY &&
             _manager_tick_reached(now, worker->retry_deadline))
    {
        _manager_scan_candidates(worker);
    }
    else if (worker->phase == MANAGER_PHASE_ATTEMPT_RETRY &&
             _manager_tick_reached(now, worker->retry_deadline))
    {
        worker->active_command = worker->cycle_operation_id ? MANAGER_COMMAND_RECONNECT : MANAGER_COMMAND_AUTO;
        _manager_start_attempt(worker);
    }
}

static esp_err_t _manager_worker_init(manager_worker_t *worker)
{
    memset(worker, 0, sizeof(*worker));
    worker->config = &s_manager.config;
    worker->status.available = true;
    worker->scan.last_error = ESP_ERR_INVALID_STATE;
    esp_err_t storage_result = manager_profile_load(worker);
    if (storage_result != ESP_OK)
    {
        worker->status.failure = storage_result == ESP_ERR_INVALID_RESPONSE ?
                                 CONNECTIVITY_MANAGER_FAILURE_INTERNAL :
                                 CONNECTIVITY_MANAGER_FAILURE_STORAGE;
        worker->status.last_error = storage_result;
    }
    /* Radio initialization is deliberately deferred until a command actually
     * needs it. On this board the first LVGL frame needs internal DMA memory;
     * bringing up the Wi-Fi driver during boot competes with that allocation
     * and can make app_runtime fail with ESP_ERR_NO_MEM. */
    worker->status.radio_available = false;
    manager_radio_use(worker, worker->persisted_enabled ? MANAGER_RADIO_ACTIVE : MANAGER_RADIO_OFF);
    if (storage_result == ESP_OK)
    {
        worker->status.failure = CONNECTIVITY_MANAGER_FAILURE_NONE;
        worker->status.last_error = ESP_OK;
    }
    _manager_cache_status(worker);
    _manager_cache_scan(worker);
    _manager_publish_profiles(worker);
    return ESP_OK;
}

static esp_err_t _manager_worker_suspend(manager_worker_t *worker,
        uint32_t timeout_ms)
{
    const manager_deadline_t deadline = _manager_deadline(timeout_ms);
    manager_radio_observe(worker);
    if (worker->lifecycle == MANAGER_SUSPENDED && manager_radio_stopped(worker))
    {
        return ESP_OK;
    }
    if (worker->lifecycle == MANAGER_RUNNING)
    {
        _manager_poll_status(worker);
        worker->suspended_at = xTaskGetTickCount();
        manager_clear_link(worker);
        if (worker->phase == MANAGER_PHASE_CONNECTED)
        {
            manager_transition(worker, MANAGER_PHASE_IDLE);
        }
    }
    worker->lifecycle = MANAGER_SUSPENDING;
    _manager_cache_status(worker);
    const esp_err_t result = manager_radio_stop(worker, _manager_deadline_remaining_ms(&deadline));
    if (manager_radio_stopped(worker))
    {
        worker->lifecycle = MANAGER_SUSPENDED;
        if (worker->operation_kind == MANAGER_OPERATION_CONNECT)
        {
            const manager_cancel_intent_t intent = worker->cancel_intent;
            manager_operation_retire(worker);
            if (intent == MANAGER_CANCEL_END)
            {
                _manager_cancel_cycle(worker);
            }
            else
            {
                manager_pause(worker, intent == MANAGER_CANCEL_RESELECT ?
                              MANAGER_PHASE_RECOVERY_WAIT : MANAGER_PHASE_CONNECTING);
            }
        }
        else if (worker->operation_kind == MANAGER_OPERATION_DISCONNECT)
        {
            wifi_service_status_snapshot_t radio;
            if (wifi_service_get_status(&radio) == ESP_OK && radio.session_id == worker->session_id &&
                    radio.operation_id == worker->service_operation_id && radio.operation_complete)
            {
                _manager_disconnect_terminal(worker, &radio);
            }
            else
            {
                const connectivity_manager_operation_id_t operation = worker->operation_id;
                manager_operation_retire(worker);
                manager_transition(worker, MANAGER_PHASE_IDLE);
                manager_radio_use(worker, MANAGER_RADIO_IDLE_WINDOW);
                _manager_publish_status_terminal(worker, operation, ESP_ERR_NOT_FINISHED,
                                                 CONNECTIVITY_MANAGER_FAILURE_NONE);
            }
        }
        _manager_poll_scan(worker);
        if (worker->operation_kind == MANAGER_OPERATION_SCAN)
        {
            const bool foreground = worker->active_command == MANAGER_COMMAND_SCAN;
            const bool canceled = worker->cancel_intent == MANAGER_CANCEL_END;
            worker->scan.operation_id = worker->operation_id;
            worker->scan.running = false;
            worker->scan.last_error = ESP_ERR_NOT_FINISHED;
            worker->scan.operation_canceled = true;
            manager_operation_retire(worker);
            _manager_cache_scan(worker);
            if (!foreground && canceled)
            {
                _manager_cancel_cycle(worker);
            }
            else if (!foreground)
            {
                manager_pause(worker, MANAGER_PHASE_SCANNING);
            }
            else if (worker->radio_use == MANAGER_RADIO_TRANSIENT_SCAN)
            {
                manager_radio_use(worker, MANAGER_RADIO_OFF);
            }
        }
    }
    _manager_cache_status(worker);
    return result;
}

static esp_err_t _manager_worker_resume(manager_worker_t *worker,
                                        uint32_t timeout_ms)
{
    const manager_deadline_t deadline = _manager_deadline(timeout_ms);
    manager_radio_observe(worker);
    if (worker->lifecycle == MANAGER_RUNNING && !worker->radio.pending &&
            !worker->radio_retry_ms && (!worker->desired_enabled || worker->radio_use == MANAGER_RADIO_PARKED ||
                                        worker->radio.state == WIFI_RUNTIME_READY))
    {
        return ESP_OK;
    }
    if (worker->lifecycle == MANAGER_SUSPENDING || worker->lifecycle == MANAGER_ROLLBACK_PENDING)
    {
        const esp_err_t stop = _manager_worker_suspend(worker, _manager_deadline_remaining_ms(&deadline));
        if (!manager_radio_stopped(worker))
        {
            worker->lifecycle = MANAGER_ROLLBACK_PENDING;
            return stop;
        }
    }
    if (worker->lifecycle == MANAGER_RUNNING)
    {
        worker->suspended_at = xTaskGetTickCount();
    }
    if (!worker->desired_enabled || worker->radio_use == MANAGER_RADIO_PARKED)
    {
        const esp_err_t result = manager_radio_stop(worker, _manager_deadline_remaining_ms(&deadline));
        if (result != ESP_OK)
        {
            return result;
        }
        worker->lifecycle = MANAGER_RUNNING;
        manager_resume_timers(worker, xTaskGetTickCount() - worker->suspended_at);
        _manager_cache_status(worker);
        return ESP_OK;
    }
    const esp_err_t result = manager_radio_start_bounded(worker, _manager_deadline_remaining_ms(&deadline));
    if (result != ESP_OK)
    {
        worker->lifecycle = result == ESP_ERR_TIMEOUT || !manager_radio_stopped(worker) ?
                            MANAGER_RESUMING : MANAGER_SUSPENDED;
        if (worker->lifecycle == MANAGER_RESUMING && !worker->radio_retry_ms)
        {
            manager_radio_schedule_retry(worker);
        }
        _manager_cache_status(worker);
        return result;
    }
    worker->lifecycle = MANAGER_RUNNING;
    manager_resume_timers(worker, xTaskGetTickCount() - worker->suspended_at);
    _manager_cache_status(worker);
    if (worker->operation_kind != MANAGER_OPERATION_NONE || worker->phase != MANAGER_PHASE_IDLE ||
            worker->radio_use == MANAGER_RADIO_IDLE_WINDOW)
    {
        return ESP_OK;
    }
    if (worker->profile_count > 0U)
    {
        manager_pause(worker, MANAGER_PHASE_RECOVERY_WAIT);
        worker->cycle_profile_generation = worker->profile_generation;
        worker->cycle_start_index = worker->active_index;
    }
    else
    {
        manager_radio_use(worker, MANAGER_RADIO_IDLE_WINDOW);
    }
    return ESP_OK;
}

static esp_err_t _manager_worker_deinit(manager_worker_t *worker,
                                        uint32_t timeout_ms)
{
    const manager_deadline_t deadline = _manager_deadline(timeout_ms);
    worker->lifecycle = MANAGER_STOPPING;
    _manager_cancel_cycle(worker);
    if (worker->operation_kind != MANAGER_OPERATION_NONE)
    {
        if (worker->operation_kind == MANAGER_OPERATION_SCAN && worker->active_command == MANAGER_COMMAND_SCAN)
        {
            _manager_publish_scan_terminal(
                worker, worker->operation_id, ESP_ERR_NOT_FINISHED);
        }
        else if (worker->operation_kind == MANAGER_OPERATION_DISCONNECT)
        {
            _manager_publish_status_terminal(
                worker, worker->operation_id, ESP_ERR_NOT_FINISHED,
                CONNECTIVITY_MANAGER_FAILURE_NONE);
        }
        manager_operation_retire(worker);
    }
    if (worker->pending_command_valid)
    {
        _manager_publish_command_terminal(
            worker, &worker->pending_command, ESP_ERR_NOT_FINISHED,
            CONNECTIVITY_MANAGER_FAILURE_NONE);
        _manager_secure_zero(&worker->pending_command,
                             sizeof(worker->pending_command));
        worker->pending_command_valid = false;
    }
    if (worker->session_id != 0U)
    {
        (void)wifi_service_session_close(worker->session_id);
        worker->session_id = 0U;
    }
    manager_radio_observe(worker);
    esp_err_t result = worker->radio.state != WIFI_RUNTIME_OFFLINE || worker->radio.pending ?
                       wifi_service_deinit(_manager_deadline_remaining_ms(&deadline)) : ESP_OK;
    manager_radio_observe(worker);
    worker->radio_retry_ms = 0U;
    while (s_manager.terminal_outbox_count > 0U)
    {
        if (_manager_flush_terminal_outbox())
        {
            break;
        }
        if (_manager_deadline_remaining(&deadline) == 0U)
        {
            return result == ESP_OK ? ESP_ERR_TIMEOUT : result;
        }
        vTaskDelay(1U);
    }
    manager_radio_use(worker, MANAGER_RADIO_OFF);
    manager_worker_clear_profiles(worker);
    manager_clear_target(worker);
    manager_clear_link(worker);
    _manager_secure_zero(&worker->pending_command,
                         sizeof(worker->pending_command));
    worker->status.available = false;
    worker->status.radio_available = false;
    _manager_cache_status(worker);
    return result;
}

static uint32_t _manager_control_budget(const manager_command_t *command)
{
    manager_deadline_t deadline = _manager_deadline(command->timeout_ms);
    deadline.started_at = command->submitted_at;
    return _manager_deadline_remaining_ms(&deadline);
}

static void _manager_process_command(manager_worker_t *worker,
                                     const manager_command_t *command,
                                     bool *stop)
{
    esp_err_t control_result = ESP_OK;
    if (command->expected_generation != 0U &&
            command->expected_generation != worker->profile_generation)
    {
        _manager_publish_status_terminal(worker, command->operation_id, ESP_ERR_INVALID_STATE,
                                         CONNECTIVITY_MANAGER_FAILURE_NONE);
        return;
    }
    if (((command->type == MANAGER_COMMAND_CONNECT_NETWORK || command->type == MANAGER_COMMAND_FORGET_NETWORK) &&
            manager_find_profile(worker, command->credentials.ssid, command->credentials.ssid_length) >=
            worker->profile_count) ||
            (command->type == MANAGER_COMMAND_RECONNECT && !worker->profile_count))
    {
        _manager_publish_status_terminal(worker, command->operation_id, ESP_ERR_NOT_FOUND,
                                         CONNECTIVITY_MANAGER_FAILURE_NONE);
        return;
    }
    if (command->type >= MANAGER_COMMAND_SCAN && command->type <= MANAGER_COMMAND_FORGET_NETWORK)
    {
        if (s_manager.idle_suspended)
        {
            const esp_err_t result = _manager_worker_resume(worker, CONNECTIVITY_MANAGER_RADIO_WAIT_MS);
            if (result != ESP_OK)
            {
                _manager_publish_command_terminal(worker, command, result, CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE);
                return;
            }
            s_manager.idle_suspended = false;
        }
        if (!_manager_prepare_command(worker, command))
        {
            return;
        }
    }
    switch (command->type)
    {
    case MANAGER_COMMAND_SCAN:
        _manager_command_scan(worker, command);
        break;
    case MANAGER_COMMAND_CONNECT:
    case MANAGER_COMMAND_CONNECT_NETWORK:
        _manager_command_connect(worker, command);
        break;
    case MANAGER_COMMAND_SAVE_PROFILE:
        _manager_command_save_profile(worker, command);
        break;
    case MANAGER_COMMAND_DISCONNECT:
        _manager_command_wifi_disable(worker, command);
        break;
    case MANAGER_COMMAND_RECONNECT:
    case MANAGER_COMMAND_POWER_ON:
        _manager_command_power(worker, command);
        break;
    case MANAGER_COMMAND_FORGET:
        _manager_command_forget(worker, command);
        break;
    case MANAGER_COMMAND_FORGET_NETWORK:
        _manager_command_forget_network(worker, command);
        break;
    case MANAGER_COMMAND_CANCEL:
        _manager_command_cancel(worker, command);
        break;
    case MANAGER_COMMAND_SUSPEND:
        s_manager.idle_suspended = false;
        control_result = _manager_worker_suspend(
                             worker, _manager_control_budget(command));
        atomic_store_explicit(&s_manager.control_result, control_result,
                              memory_order_relaxed);
        atomic_store_explicit(&s_manager.control_completed_generation,
                              command->control_generation,
                              memory_order_release);
        xSemaphoreGive(s_manager.control_done);
        break;
    case MANAGER_COMMAND_RESUME:
        s_manager.idle_suspended = false;
        control_result = _manager_worker_resume(
                             worker, _manager_control_budget(command));
        atomic_store_explicit(&s_manager.control_result, control_result,
                              memory_order_relaxed);
        atomic_store_explicit(&s_manager.control_completed_generation,
                              command->control_generation,
                              memory_order_release);
        xSemaphoreGive(s_manager.control_done);
        break;
    case MANAGER_COMMAND_DEINIT:
        control_result = _manager_worker_deinit(worker, _manager_control_budget(command));
        atomic_store_explicit(&s_manager.control_result, control_result,
                              memory_order_relaxed);
        atomic_store_explicit(&s_manager.control_completed_generation,
                              command->control_generation,
                              memory_order_release);
        *stop = control_result == ESP_OK;
        if (*stop)
        {
            atomic_store_explicit(&s_manager.worker_stopping, true,
                                  memory_order_release);
        }
        xSemaphoreGive(s_manager.control_done);
        break;
    case MANAGER_COMMAND_INIT:
    case MANAGER_COMMAND_AUTO:
        break;
    }
}

static void _manager_wake(void)
{
    if (s_manager.worker != NULL)
    {
        (void)xTaskNotifyGive(s_manager.worker);
    }
}

static TickType_t _manager_ticks_until(TickType_t deadline)
{
    const TickType_t now = xTaskGetTickCount();
    const int32_t remaining = (int32_t)(deadline - now);
    return remaining <= 0 ? 0U : (TickType_t)remaining;
}

static void _manager_wifi_event(event_bus_msg_id_t message_id, uint32_t subtype,
                                const void *payload, size_t payload_size,
                                void *user_data)
{
    (void)payload;
    (void)payload_size;
    (void)user_data;
    if (message_id != WIFI_SERVICE_MSG ||
            (subtype != WIFI_SERVICE_MSG_SUB_TYPE_STATUS_SNAPSHOT &&
             subtype != WIFI_SERVICE_MSG_SUB_TYPE_SCAN_SNAPSHOT))
    {
        return;
    }
    _manager_wake();
}

static esp_err_t _manager_subscribe_wifi_events(void)
{
    esp_err_t result = event_bus_subscribe(
                           WIFI_SERVICE_MSG,
                           WIFI_SERVICE_MSG_SUB_TYPE_STATUS_SNAPSHOT,
                           _manager_wifi_event, NULL,
                           EVENT_BUS_DISPATCH_PUBLISHER,
                           &s_manager.wifi_status_subscription);
    if (result != ESP_OK)
    {
        return result;
    }
    result = event_bus_subscribe(
                 WIFI_SERVICE_MSG,
                 WIFI_SERVICE_MSG_SUB_TYPE_SCAN_SNAPSHOT,
                 _manager_wifi_event, NULL,
                 EVENT_BUS_DISPATCH_PUBLISHER,
                 &s_manager.wifi_scan_subscription);
    if (result != ESP_OK)
    {
        (void)event_bus_unsubscribe(s_manager.wifi_status_subscription);
        s_manager.wifi_status_subscription = EVENT_BUS_SUB_HANDLE_INVALID;
    }
    return result;
}

static void _manager_unsubscribe_wifi_events(void)
{
    if (s_manager.wifi_status_subscription != EVENT_BUS_SUB_HANDLE_INVALID)
    {
        (void)event_bus_unsubscribe_sync(
            s_manager.wifi_status_subscription, 1000U);
        s_manager.wifi_status_subscription = EVENT_BUS_SUB_HANDLE_INVALID;
    }
    if (s_manager.wifi_scan_subscription != EVENT_BUS_SUB_HANDLE_INVALID)
    {
        (void)event_bus_unsubscribe_sync(
            s_manager.wifi_scan_subscription, 1000U);
        s_manager.wifi_scan_subscription = EVENT_BUS_SUB_HANDLE_INVALID;
    }
}

static void _manager_reconcile_radio(manager_worker_t *worker)
{
    uint_fast64_t rollback = atomic_load(&s_manager.rollback_generation);
    if (rollback != 0U && worker->lifecycle != MANAGER_STOPPING &&
            rollback == atomic_load(&s_manager.control_completed_generation) &&
            atomic_compare_exchange_strong(&s_manager.rollback_generation, &rollback, 0U))
    {
        (void)_manager_worker_resume(worker, CONNECTIVITY_MANAGER_RADIO_WAIT_MS);
        return;
    }
    if (!worker->radio_retry_ms || !_manager_tick_reached(xTaskGetTickCount(), worker->radio_retry_deadline) ||
            worker->lifecycle == MANAGER_STOPPING)
    {
        return;
    }
    if (worker->lifecycle == MANAGER_SUSPENDING)
    {
        (void)_manager_worker_suspend(worker, CONNECTIVITY_MANAGER_RADIO_WAIT_MS);
    }
    else if (worker->lifecycle == MANAGER_RESUMING || worker->lifecycle == MANAGER_ROLLBACK_PENDING)
    {
        (void)_manager_worker_resume(worker, CONNECTIVITY_MANAGER_RADIO_WAIT_MS);
    }
    else
    {
        const esp_err_t result = manager_radio_stop(worker, CONNECTIVITY_MANAGER_RADIO_WAIT_MS);
        if (result == ESP_OK)
        {
            manager_clear_link(worker);
            if (worker->desired_enabled && worker->mode == MANAGER_MODE_NONE &&
                    worker->radio_use != MANAGER_RADIO_PARKED)
            {
                manager_radio_use(worker, MANAGER_RADIO_OFF);
            }
            _manager_cache_status(worker);
        }
    }
}

void connectivity_manager_set_idle(bool idle)
{
    if (_manager_api_acquire())
    {
        if (atomic_exchange(&s_manager.idle_requested, idle) != idle)
        {
            _manager_wake();
        }
        _manager_api_release();
    }
}

static void _manager_apply_idle(manager_worker_t *worker)
{
    if (worker->radio_retry_ms)
    {
        return;
    }
    const bool idle = atomic_load(&s_manager.idle_requested);
    if (!idle && s_manager.idle_suspended)
    {
        if (_manager_worker_resume(worker, CONNECTIVITY_MANAGER_RADIO_WAIT_MS) == ESP_OK)
        {
            s_manager.idle_suspended = false;
        }
        else if (!worker->radio_retry_ms)
        {
            worker->lifecycle = MANAGER_RESUMING;
            manager_radio_schedule_retry(worker);
        }
    }
    else if (idle && worker->lifecycle == MANAGER_RUNNING && worker->desired_enabled &&
             worker->radio_use != MANAGER_RADIO_PARKED && !worker->pending_command_valid &&
             !atomic_load(&s_manager.outstanding) && worker->operation_kind == MANAGER_OPERATION_NONE &&
             worker->mode != MANAGER_MODE_MANUAL && worker->mode != MANAGER_MODE_FOREGROUND &&
             (!worker->ipv4 || manager_link_persisted(worker)))
    {
        s_manager.idle_suspended = true;
        (void)_manager_worker_suspend(worker, CONNECTIVITY_MANAGER_RADIO_WAIT_MS);
    }
}

static void _manager_worker_run(void *argument)
{
    (void)argument;
    manager_worker_t *worker = &s_payloads.worker;
    const esp_err_t init_result = _manager_worker_init(worker);
    atomic_store_explicit(&s_manager.control_result, init_result,
                          memory_order_release);
    if (init_result != ESP_OK)
    {
        atomic_store_explicit(&s_manager.worker_stopping, true,
                              memory_order_release);
    }
    xSemaphoreGive(s_manager.control_done);
    bool stop = init_result != ESP_OK;
    while (!stop)
    {
        _manager_reconcile_radio(worker);
        _manager_apply_idle(worker);
        (void)_manager_flush_terminal_outbox();
        _manager_continue_policy(worker);
        const TickType_t wait = s_manager.terminal_outbox_count ? 1U :
                                manager_next_wait(worker, xTaskGetTickCount());
        (void)ulTaskNotifyTake(pdTRUE, wait);
        manager_command_t *queued_command = NULL;
        while (xQueueReceive(s_manager.queue, &queued_command, 0U) == pdTRUE)
        {
            manager_command_t command = *queued_command;
            _manager_command_pool_release(queued_command);
            _manager_process_command(worker, &command, &stop);
            _manager_secure_zero(&command, sizeof(command));
            if (stop)
            {
                break;
            }
        }
        if (stop)
        {
            continue;
        }
        _manager_poll_status(worker);
        _manager_poll_scan(worker);
        _manager_continue_policy(worker);
    }
    _manager_secure_zero(worker, sizeof(*worker));
    vTaskSuspend(NULL);
    vTaskDelete(NULL);
}

static esp_err_t _manager_submit(manager_command_t *command,
                                 connectivity_manager_operation_id_t *out_operation_id)
{
    if (!_manager_api_acquire())
    {
        _manager_secure_zero(command, sizeof(*command));
        return ESP_ERR_INVALID_STATE;
    }
    const bool reserve = command->type != MANAGER_COMMAND_CANCEL;
    if (reserve && atomic_fetch_add(&s_manager.outstanding, 1U) >= CONNECTIVITY_MANAGER_TERMINAL_OUTBOX_CAPACITY)
    {
        atomic_fetch_sub(&s_manager.outstanding, 1U);
        _manager_secure_zero(command, sizeof(*command));
        _manager_api_release();
        return ESP_ERR_NO_MEM;
    }
    if (out_operation_id != NULL && reserve)
    {
        command->operation_id = _manager_next_generation();
    }
    manager_command_t *queued_command =
        _manager_command_pool_acquire(command);
    esp_err_t result = queued_command != NULL &&
                       xQueueSend(s_manager.queue, &queued_command, 0) == pdTRUE ?
                       ESP_OK : ESP_ERR_NO_MEM;
    if (result != ESP_OK && queued_command != NULL)
    {
        _manager_command_pool_release(queued_command);
    }
    if (result != ESP_OK && reserve)
    {
        atomic_fetch_sub(&s_manager.outstanding, 1U);
    }
    if (result == ESP_OK && out_operation_id != NULL)
    {
        *out_operation_id = command->operation_id;
    }
    if (result == ESP_OK)
    {
        _manager_wake();
    }
    _manager_secure_zero(command, sizeof(*command));
    _manager_api_release();
    return result;
}

static esp_err_t _manager_control(manager_command_type_t type,
                                  uint32_t timeout_ms)
{
    const manager_deadline_t deadline = _manager_deadline(timeout_ms);
    if (xSemaphoreTake(s_manager.control_mutex,
                       _manager_deadline_remaining(&deadline)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t result = ESP_OK;
    if (type == MANAGER_COMMAND_SUSPEND || type == MANAGER_COMMAND_DEINIT)
    {
        atomic_store(&s_manager.rollback_generation, 0U);
    }
    if (s_manager.control_inflight)
    {
        const manager_command_type_t inflight_type = s_manager.control_type;
        const uint64_t generation = s_manager.control_generation;
        do
        {
            if (xSemaphoreTake(
                        s_manager.control_done,
                        _manager_deadline_remaining(&deadline)) != pdTRUE)
            {
                result = ESP_ERR_TIMEOUT;
                if (inflight_type == MANAGER_COMMAND_SUSPEND && type == MANAGER_COMMAND_RESUME)
                {
                    atomic_store(&s_manager.rollback_generation, generation);
                    _manager_wake();
                }
                goto exit;
            }
        }
        while (atomic_load_explicit(
                    &s_manager.control_completed_generation,
                    memory_order_acquire) != generation);
        result = (esp_err_t)atomic_load_explicit(
                     &s_manager.control_result, memory_order_acquire);
        s_manager.control_inflight = false;
        if (inflight_type == type && type != MANAGER_COMMAND_SUSPEND && result == ESP_OK)
        {
            goto exit;
        }
    }

    manager_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = type;
    command.timeout_ms = timeout_ms;
    command.submitted_at = deadline.started_at;
    command.control_generation = _manager_next_generation();
    (void)xSemaphoreTake(s_manager.control_done, 0U);
    s_manager.control_type = type;
    s_manager.control_generation = command.control_generation;
    s_manager.control_inflight = true;
    atomic_store_explicit(&s_manager.control_completed_generation, 0U,
                          memory_order_release);
    manager_command_t *queued_command =
        _manager_command_pool_acquire(&command);
    if (queued_command == NULL ||
            xQueueSend(s_manager.queue, &queued_command, 0) != pdTRUE)
    {
        if (queued_command != NULL)
        {
            _manager_command_pool_release(queued_command);
        }
        s_manager.control_inflight = false;
        result = ESP_ERR_NO_MEM;
        goto exit;
    }
    _manager_wake();
    do
    {
        if (xSemaphoreTake(s_manager.control_done,
                           _manager_deadline_remaining(&deadline)) != pdTRUE)
        {
            result = ESP_ERR_TIMEOUT;
            goto exit;
        }
    }
    while (atomic_load_explicit(&s_manager.control_completed_generation,
                                memory_order_acquire) !=
            command.control_generation);
    result = (esp_err_t)atomic_load_explicit(
                 &s_manager.control_result, memory_order_acquire);
    s_manager.control_inflight = false;

exit:
    xSemaphoreGive(s_manager.control_mutex);
    return result;
}

static void _manager_release_resources(void)
{
    _manager_unsubscribe_wifi_events();
    if (s_manager.worker != NULL)
    {
        vTaskDelete(s_manager.worker);
    }
    if (s_manager.queue != NULL)
    {
        vQueueDelete(s_manager.queue);
    }
    if (s_manager.control_done != NULL)
    {
        vSemaphoreDelete(s_manager.control_done);
    }
    if (s_manager.control_mutex != NULL)
    {
        vSemaphoreDelete(s_manager.control_mutex);
    }
    if (s_manager.mutex != NULL)
    {
        vSemaphoreDelete(s_manager.mutex);
    }
    s_manager.worker = NULL;
    s_manager.queue = NULL;
    s_manager.control_done = NULL;
    s_manager.control_mutex = NULL;
    s_manager.mutex = NULL;
    _manager_secure_zero(&s_manager.queue_storage,
                         sizeof(s_manager.queue_storage));
    _manager_secure_zero(&s_payloads, sizeof(s_payloads));
    memset(s_manager.command_pool_used, 0,
           sizeof(s_manager.command_pool_used));
}

esp_err_t connectivity_manager_clear_persisted_profile(void)
{
    int expected = MANAGER_LIFECYCLE_OFFLINE;

    if (!atomic_compare_exchange_strong_explicit(
                &s_manager_lifecycle, &expected,
                MANAGER_LIFECYCLE_STORAGE_RESETTING,
                memory_order_acq_rel, memory_order_acquire))
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = connectivity_profile_erase();
    atomic_store_explicit(&s_manager_lifecycle, MANAGER_LIFECYCLE_OFFLINE,
                          memory_order_release);
    return result;
}

esp_err_t connectivity_manager_init(
    const connectivity_manager_config_t *config)
{
    if (config == NULL || config->task_priority == 0U ||
            config->task_priority >= configMAX_PRIORITIES ||
            config->wifi_task_priority == 0U ||
            config->wifi_task_priority >= configMAX_PRIORITIES)
    {
        return ESP_ERR_INVALID_ARG;
    }
    int expected = MANAGER_LIFECYCLE_OFFLINE;
    if (!atomic_compare_exchange_strong_explicit(
                &s_manager_lifecycle, &expected,
                MANAGER_LIFECYCLE_INITIALIZING,
                memory_order_acq_rel, memory_order_acquire))
    {
        return expected == MANAGER_LIFECYCLE_RUNNING &&
               memcmp(&s_manager.config, config, sizeof(*config)) == 0 ?
               ESP_OK : ESP_ERR_INVALID_STATE;
    }

    memset(&s_manager, 0, sizeof(s_manager));
    atomic_init(&s_manager.outstanding, 0U);
    atomic_init(&s_manager.control_completed_generation, 0U);
    atomic_init(&s_manager.control_result, ESP_ERR_INVALID_STATE);
    atomic_init(&s_manager.worker_stopping, false);
    atomic_init(&s_manager.rollback_generation, 0U);
    s_manager.config = *config;
    s_manager.mutex = xSemaphoreCreateMutexStatic(&s_manager.mutex_control);
    s_manager.control_mutex = xSemaphoreCreateMutexStatic(
                                  &s_manager.control_mutex_control);
    s_manager.control_done = xSemaphoreCreateBinaryStatic(
                                 &s_manager.control_done_control);
    s_manager.queue = xQueueCreateStatic(
                          CONFIG_CONNECTIVITY_MANAGER_QUEUE_DEPTH,
                          sizeof(manager_command_t *),
                          s_manager.queue_storage.bytes,
                          &s_manager.queue_control);
    if (s_manager.mutex == NULL || s_manager.control_mutex == NULL ||
            s_manager.control_done == NULL ||
            s_manager.queue == NULL)
    {
        _manager_release_resources();
        atomic_store_explicit(&s_manager_lifecycle,
                              MANAGER_LIFECYCLE_OFFLINE,
                              memory_order_release);
        return ESP_ERR_NO_MEM;
    }
    s_manager.worker = xTaskCreateStaticPinnedToCore(
                           _manager_worker_run, "connectivity",
                           CONFIG_CONNECTIVITY_MANAGER_TASK_STACK, NULL,
                           config->task_priority, s_manager.worker_stack,
                           &s_manager.worker_control,
                           CONFIG_MAIN_PROJECT_TASK_CORE_ID);
    if (s_manager.worker == NULL)
    {
        _manager_release_resources();
        atomic_store_explicit(&s_manager_lifecycle,
                              MANAGER_LIFECYCLE_OFFLINE,
                              memory_order_release);
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU0 || \
    CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU1
    LOG_I("task affinity name=connectivity core=%d",
          (int)xTaskGetCoreID(s_manager.worker));
#endif
    if (xSemaphoreTake(s_manager.control_done, portMAX_DELAY) != pdTRUE)
    {
        _manager_release_resources();
        atomic_store_explicit(&s_manager_lifecycle,
                              MANAGER_LIFECYCLE_OFFLINE,
                              memory_order_release);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = (esp_err_t)atomic_load_explicit(
                           &s_manager.control_result, memory_order_acquire);
    if (result == ESP_OK)
    {
        if (_manager_subscribe_wifi_events() != ESP_OK)
        {
            LOG_W("wifi event subscription unavailable; using fallback poll");
            s_manager.wifi_status_subscription = EVENT_BUS_SUB_HANDLE_INVALID;
            s_manager.wifi_scan_subscription = EVENT_BUS_SUB_HANDLE_INVALID;
        }
        atomic_store_explicit(&s_manager_lifecycle,
                              MANAGER_LIFECYCLE_RUNNING,
                              memory_order_release);
    }
    else
    {
        const manager_deadline_t stop_deadline = _manager_deadline(
                CONNECTIVITY_MANAGER_WAIT_FOREVER);
        (void)_manager_wait_worker_suspended(&stop_deadline);
        _manager_release_resources();
        atomic_store_explicit(&s_manager_lifecycle,
                              MANAGER_LIFECYCLE_OFFLINE,
                              memory_order_release);
    }
    return result;
}

esp_err_t connectivity_manager_deinit(uint32_t timeout_ms)
{
    const manager_deadline_t deadline = _manager_deadline(timeout_ms);
    int lifecycle = atomic_load_explicit(&s_manager_lifecycle,
                                         memory_order_acquire);
    if (lifecycle == MANAGER_LIFECYCLE_OFFLINE)
    {
        return ESP_OK;
    }
    if (lifecycle == MANAGER_LIFECYCLE_RUNNING)
    {
        if (!atomic_compare_exchange_strong_explicit(
                    &s_manager_lifecycle, &lifecycle,
                    MANAGER_LIFECYCLE_STOPPING,
                    memory_order_acq_rel, memory_order_acquire) &&
                lifecycle != MANAGER_LIFECYCLE_STOPPING)
        {
            return ESP_ERR_INVALID_STATE;
        }
    }
    else if (lifecycle != MANAGER_LIFECYCLE_STOPPING)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_exchange_explicit(&s_manager_deinit_active, true,
                                 memory_order_acq_rel))
    {
        return ESP_ERR_INVALID_STATE;
    }
    while (atomic_load_explicit(&s_manager_api_users,
                                memory_order_acquire) != 0U)
    {
        if (_manager_deadline_remaining(&deadline) == 0U)
        {
            atomic_store_explicit(&s_manager_deinit_active, false,
                                  memory_order_release);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1U);
    }
    esp_err_t result = ESP_OK;
    if (!atomic_load_explicit(&s_manager.worker_stopping,
                              memory_order_acquire))
    {
        result = _manager_control(
                     MANAGER_COMMAND_DEINIT,
                     _manager_deadline_remaining_ms(&deadline));
    }
    if (result == ESP_OK)
    {
        result = _manager_wait_worker_suspended(&deadline);
    }
    if (result == ESP_OK)
    {
        _manager_release_resources();
        atomic_store_explicit(&s_manager_deinit_active, false,
                              memory_order_release);
        atomic_store_explicit(&s_manager_lifecycle,
                              MANAGER_LIFECYCLE_OFFLINE,
                              memory_order_release);
        return result;
    }
    atomic_store_explicit(&s_manager_deinit_active, false,
                          memory_order_release);
    return result;
}

esp_err_t connectivity_manager_suspend(uint32_t timeout_ms)
{
    if (atomic_load_explicit(&s_manager_lifecycle, memory_order_acquire) ==
            MANAGER_LIFECYCLE_OFFLINE)
    {
        return ESP_OK;
    }
    if (!_manager_api_acquire())
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = _manager_control(MANAGER_COMMAND_SUSPEND,
        timeout_ms);
    _manager_api_release();
    return result;
}

esp_err_t connectivity_manager_resume(uint32_t timeout_ms)
{
    if (atomic_load_explicit(&s_manager_lifecycle, memory_order_acquire) ==
            MANAGER_LIFECYCLE_OFFLINE)
    {
        return ESP_OK;
    }
    if (!_manager_api_acquire())
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = _manager_control(MANAGER_COMMAND_RESUME,
        timeout_ms);
    _manager_api_release();
    return result;
}

esp_err_t connectivity_manager_request_scan(
    connectivity_manager_operation_id_t *out_operation_id)
{
    if (out_operation_id == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = MANAGER_COMMAND_SCAN;
    return _manager_submit(&command, out_operation_id);
}

static bool _manager_credentials_valid(
    const connectivity_manager_credentials_t *credentials)
{
    return credentials != NULL && connectivity_profile_credentials_valid(
               credentials->ssid, credentials->ssid_length,
               credentials->password, credentials->password_length,
               credentials->security);
}

/** @brief Copy caller credentials into one command entry. */
static void _manager_entry_from_credentials(
    manager_profile_entry_t *entry,
    const connectivity_manager_credentials_t *credentials)
{
    memset(entry, 0, sizeof(*entry));
    entry->security = (uint8_t)credentials->security;
    entry->ssid_length = (uint8_t)credentials->ssid_length;
    entry->password_length = (uint8_t)credentials->password_length;
    memcpy(entry->ssid, credentials->ssid, credentials->ssid_length);
    if (credentials->password_length > 0U)
    {
        memcpy(entry->password, credentials->password,
               credentials->password_length);
    }
}

esp_err_t connectivity_manager_request_connect(
    const connectivity_manager_credentials_t *credentials,
    connectivity_manager_operation_id_t *out_operation_id)
{
    if (!_manager_credentials_valid(credentials) || out_operation_id == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = MANAGER_COMMAND_CONNECT;
    _manager_entry_from_credentials(&command.credentials, credentials);
    return _manager_submit(&command, out_operation_id);
}

esp_err_t connectivity_manager_request_save_profile(
    const connectivity_manager_credentials_t *credentials,
    connectivity_manager_operation_id_t *out_operation_id)
{
    if (!_manager_credentials_valid(credentials) || out_operation_id == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = MANAGER_COMMAND_SAVE_PROFILE;
    _manager_entry_from_credentials(&command.credentials, credentials);
    return _manager_submit(&command, out_operation_id);
}

/** @brief Validate a borrowed SSID passed to a name-addressed command. */
static bool _manager_ssid_argument_valid(const char *ssid, size_t ssid_length)
{
    return ssid != NULL && ssid_length > 0U &&
           ssid_length <= CONNECTIVITY_MANAGER_SSID_MAX_BYTES &&
           memchr(ssid, '\0', ssid_length) == NULL;
}

esp_err_t connectivity_manager_request_connect_network(
    const char *ssid, size_t ssid_length,
    connectivity_manager_operation_id_t *out_operation_id)
{
    if (!_manager_ssid_argument_valid(ssid, ssid_length) ||
            out_operation_id == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = MANAGER_COMMAND_CONNECT_NETWORK;
    command.credentials.ssid_length = (uint8_t)ssid_length;
    memcpy(command.credentials.ssid, ssid, ssid_length);
    return _manager_submit(&command, out_operation_id);
}

esp_err_t connectivity_manager_request_forget_network(
    const char *ssid, size_t ssid_length,
    connectivity_manager_operation_id_t *out_operation_id)
{
    return connectivity_manager_request_forget_network_if_current(ssid, ssid_length, 0U,
            out_operation_id);
}

esp_err_t connectivity_manager_request_forget_network_if_current(
    const char *ssid, size_t ssid_length, uint64_t expected_generation,
    connectivity_manager_operation_id_t *out_operation_id)
{
    if (!_manager_ssid_argument_valid(ssid, ssid_length) ||
            out_operation_id == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = MANAGER_COMMAND_FORGET_NETWORK;
    command.expected_generation = expected_generation;
    command.credentials.ssid_length = (uint8_t)ssid_length;
    memcpy(command.credentials.ssid, ssid, ssid_length);
    return _manager_submit(&command, out_operation_id);
}

static esp_err_t _manager_submit_simple(manager_command_type_t type,
                                        connectivity_manager_operation_id_t *out_operation_id)
{
    if (out_operation_id == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = type;
    return _manager_submit(&command, out_operation_id);
}

esp_err_t connectivity_manager_request_wifi_disable(
    connectivity_manager_operation_id_t *out_operation_id)
{
    return _manager_submit_simple(MANAGER_COMMAND_DISCONNECT,
                                  out_operation_id);
}

esp_err_t connectivity_manager_request_wifi_power_on(
    connectivity_manager_operation_id_t *out_operation_id)
{
    return _manager_submit_simple(MANAGER_COMMAND_POWER_ON,
                                  out_operation_id);
}

esp_err_t connectivity_manager_request_wifi_enable(
    connectivity_manager_operation_id_t *out_operation_id)
{
    return _manager_submit_simple(MANAGER_COMMAND_RECONNECT,
                                  out_operation_id);
}

esp_err_t connectivity_manager_request_forget(
    connectivity_manager_operation_id_t *out_operation_id)
{
    return connectivity_manager_request_forget_if_current(0U, out_operation_id);
}

esp_err_t connectivity_manager_request_forget_if_current(
    uint64_t expected_generation,
    connectivity_manager_operation_id_t *out_operation_id)
{
    if (out_operation_id == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_command_t command = {.type = MANAGER_COMMAND_FORGET,
                                 .expected_generation = expected_generation
                                };
    return _manager_submit(&command, out_operation_id);
}

esp_err_t connectivity_manager_cancel(
    connectivity_manager_operation_id_t operation_id)
{
    if (operation_id == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = MANAGER_COMMAND_CANCEL;
    command.operation_id = operation_id;
    return _manager_submit(&command, NULL);
}

esp_err_t connectivity_manager_get_status(
    connectivity_manager_status_snapshot_t *snapshot)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!_manager_api_acquire())
    {
        memset(snapshot, 0, sizeof(*snapshot));
        snapshot->state = CONNECTIVITY_MANAGER_STATE_OFFLINE;
        snapshot->failure =
            CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE;
        snapshot->last_error = ESP_ERR_INVALID_STATE;
        return ESP_OK;
    }
    xSemaphoreTake(s_manager.mutex, portMAX_DELAY);
    *snapshot = s_payloads.status_cache;
    if (snapshot->recovery_waiting && snapshot->state != CONNECTIVITY_MANAGER_STATE_SUSPENDED)
    {
        snapshot->retry_delay_ms = _manager_ticks_until(s_manager.cached_next_scan) *
                                   portTICK_PERIOD_MS;
    }
    xSemaphoreGive(s_manager.mutex);
    _manager_api_release();
    return ESP_OK;
}

esp_err_t connectivity_manager_get_scan_snapshot(
    connectivity_manager_scan_snapshot_t *snapshot)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!_manager_api_acquire())
    {
        memset(snapshot, 0, sizeof(*snapshot));
        snapshot->last_error = ESP_ERR_INVALID_STATE;
        return ESP_OK;
    }
    xSemaphoreTake(s_manager.mutex, portMAX_DELAY);
    *snapshot = s_payloads.scan_cache;
    xSemaphoreGive(s_manager.mutex);
    _manager_api_release();
    return ESP_OK;
}

bool connectivity_manager_is_available(void)
{
    return atomic_load_explicit(&s_manager_lifecycle,
                                memory_order_acquire) ==
           MANAGER_LIFECYCLE_RUNNING;
}

esp_err_t connectivity_manager_get_profiles(
    connectivity_manager_profile_snapshot_t *snapshot)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!_manager_api_acquire())
    {
        memset(snapshot, 0, sizeof(*snapshot));
        snapshot->active_index = CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
        return ESP_OK;
    }
    xSemaphoreTake(s_manager.mutex, portMAX_DELAY);
    *snapshot = s_payloads.profile_cache;
    xSemaphoreGive(s_manager.mutex);
    _manager_api_release();
    return ESP_OK;
}
