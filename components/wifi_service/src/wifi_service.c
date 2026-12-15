#define DBG_TAG "wifi_service"
#include "mt_log.h"

#if CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU0 || \
    CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU1
    #include "freertos/idf_additions.h"
#endif

#include "wifi_service_internal.h"

#include <string.h>

EVENT_BUS_DEFINE_ID(WIFI_SERVICE_MSG);

_Static_assert(sizeof(wifi_service_status_snapshot_t) <=
               EVENT_BUS_MAX_UI_PAYLOAD_SIZE,
               "WiFi status snapshot exceeds event-bus capacity");
_Static_assert(sizeof(wifi_service_scan_snapshot_t) <=
               EVENT_BUS_MAX_UI_PAYLOAD_SIZE,
               "WiFi scan snapshot exceeds event-bus capacity");

wifi_service_shared_t g_wifi_service =
{
    .core_state = WIFI_CORE_EMPTY,
#ifdef WIFI_SERVICE_TESTING
    .worker_credentials_zero = true,
#endif
};

uint64_t wifi_service_internal_next_generation(void)
{
    static atomic_uint_fast64_t generation = 1U;
    uint64_t value = atomic_fetch_add_explicit(&generation, 1U,
        memory_order_relaxed) + 1U;
    if (value == 0)
    {
        value = atomic_fetch_add_explicit(&generation, 1U,
                                          memory_order_relaxed) + 1U;
    }
    return value;
}

void wifi_service_secure_zero(void *memory, size_t size)
{
    volatile uint8_t *bytes = memory;
    while (size > 0)
    {
        *bytes++ = 0;
        --size;
    }
}

static void _wifi_service_reset_shared_state(void)
{
    g_wifi_service.runtime_state = WIFI_RUNTIME_OFFLINE;
    g_wifi_service.accept_commands = false;
    g_wifi_service.current_session = 0;
    g_wifi_service.current_operation = 0;
    g_wifi_service.admission_generation = wifi_service_internal_next_generation();
    g_wifi_service.cancel_session = 0;
    g_wifi_service.cancel_operation = 0;
    g_wifi_service.claimed_session = 0;
    g_wifi_service.claimed_operation = 0;
    memset(&g_wifi_service.status_cache, 0, sizeof(g_wifi_service.status_cache));
    g_wifi_service.status_cache.state = WIFI_SERVICE_STATE_OFFLINE;
    g_wifi_service.status_cache.last_error = ESP_ERR_INVALID_STATE;
    memset(&g_wifi_service.scan_cache, 0, sizeof(g_wifi_service.scan_cache));
    g_wifi_service.scan_cache.state = WIFI_SERVICE_SCAN_IDLE;
    g_wifi_service.scan_cache.last_error = ESP_ERR_INVALID_STATE;
    wifi_service_secure_zero(g_wifi_service.credential_slots,
                             sizeof(g_wifi_service.credential_slots));
}

static wifi_deadline_t _wifi_service_deadline(uint32_t timeout_ms)
{
    wifi_deadline_t deadline =
    {
        .forever = timeout_ms == WIFI_SERVICE_WAIT_FOREVER,
        .start = xTaskGetTickCount(),
        .total = portMAX_DELAY,
    };
    if (!deadline.forever)
    {
        deadline.total = pdMS_TO_TICKS(timeout_ms);
        if (timeout_ms != 0 && deadline.total == 0)
        {
            deadline.total = 1;
        }
    }
    return deadline;
}

static TickType_t _wifi_service_remaining(const wifi_deadline_t *deadline)
{
    TickType_t remaining = portMAX_DELAY;
    if (!deadline->forever)
    {
        TickType_t elapsed = xTaskGetTickCount() - deadline->start;
        remaining = elapsed >= deadline->total ? 0 : deadline->total - elapsed;
    }
    return remaining;
}

static esp_err_t _wifi_service_ensure_core(const wifi_service_config_t *config)
{
    int state = atomic_load_explicit(&g_wifi_service.core_state,
                                     memory_order_acquire);
    if (state == WIFI_CORE_READY)
    {
        return ESP_OK;
    }
    if (state == WIFI_CORE_BROKEN)
    {
        return ESP_FAIL;
    }
    int expected = WIFI_CORE_EMPTY;
    if (!atomic_compare_exchange_strong_explicit(
                &g_wifi_service.core_state, &expected, WIFI_CORE_CREATING,
                memory_order_acq_rel, memory_order_acquire))
    {
        return ESP_ERR_INVALID_STATE;
    }

    g_wifi_service.config = *config;
    if (!g_wifi_service.primitives_created)
    {
        g_wifi_service.state_mutex = xSemaphoreCreateMutexStatic(
                                         &g_wifi_service.state_mutex_control);
        g_wifi_service.control_mutex = xSemaphoreCreateMutexStatic(
                                           &g_wifi_service.control_mutex_control);
        g_wifi_service.control_done = xSemaphoreCreateBinaryStatic(
                                          &g_wifi_service.control_done_control);
        g_wifi_service.queue = xQueueCreateStatic(
                                   CONFIG_WIFI_SERVICE_QUEUE_DEPTH,
                                   sizeof(wifi_queue_item_t),
                                   g_wifi_service.queue_bytes.bytes,
                                   &g_wifi_service.queue_control);
        if (g_wifi_service.state_mutex == NULL ||
                g_wifi_service.control_mutex == NULL ||
                g_wifi_service.control_done == NULL ||
                g_wifi_service.queue == NULL)
        {
            atomic_store_explicit(&g_wifi_service.core_state, WIFI_CORE_BROKEN,
                                  memory_order_release);
            return ESP_ERR_NO_MEM;
        }
        _wifi_service_reset_shared_state();
        atomic_store(&g_wifi_service.control_inflight, false);
        atomic_store(&g_wifi_service.control_type, WIFI_CONTROL_NONE);
        atomic_store(&g_wifi_service.control_request, WIFI_CONTROL_NONE);
        atomic_store(&g_wifi_service.control_completed_generation, 0);
        atomic_store(&g_wifi_service.event_overflow, false);
        g_wifi_service.primitives_created = true;
    }

    g_wifi_service.worker = xTaskCreateStaticPinnedToCore(
                                wifi_service_worker_run, "wifi_service",
                                CONFIG_WIFI_SERVICE_TASK_STACK, NULL,
                                g_wifi_service.config.task_priority,
                                g_wifi_service.worker_stack,
                                &g_wifi_service.worker_control,
                                CONFIG_MAIN_PROJECT_TASK_CORE_ID);
    if (g_wifi_service.worker == NULL)
    {
        atomic_store_explicit(&g_wifi_service.core_state, WIFI_CORE_EMPTY,
                              memory_order_release);
        return ESP_ERR_NO_MEM;
    }
#if CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU0 || \
    CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU1
    LOG_I("task affinity name=wifi_service core=%d",
          (int)xTaskGetCoreID(g_wifi_service.worker));
#endif
    atomic_store_explicit(&g_wifi_service.core_state, WIFI_CORE_READY,
                          memory_order_release);
    return ESP_OK;
}

static esp_err_t _wifi_service_apply_config_locked(
    const wifi_service_config_t *config)
{
    if (g_wifi_service.config.task_priority == config->task_priority)
    {
        return ESP_OK;
    }

    esp_err_t result = ESP_ERR_INVALID_STATE;
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    if (g_wifi_service.runtime_state == WIFI_RUNTIME_OFFLINE)
    {
        vTaskPrioritySet(g_wifi_service.worker, config->task_priority);
        g_wifi_service.config = *config;
        result = ESP_OK;
    }
    xSemaphoreGive(g_wifi_service.state_mutex);
    return result;
}

static esp_err_t _wifi_service_prepare_init_locked(bool *immediate)
{
    esp_err_t result = ESP_OK;
    if (g_wifi_service.runtime_state == WIFI_RUNTIME_READY ||
            g_wifi_service.runtime_state == WIFI_RUNTIME_SUSPENDED)
    {
        *immediate = true;
    }
    else if (g_wifi_service.runtime_state == WIFI_RUNTIME_OFFLINE)
    {
        g_wifi_service.runtime_state = WIFI_RUNTIME_INITIALIZING;
        g_wifi_service.accept_commands = false;
    }
    else
    {
        result = ESP_ERR_INVALID_STATE;
    }
    return result;
}

static esp_err_t _wifi_service_prepare_suspend_locked(bool *immediate)
{
    esp_err_t result = ESP_OK;
    if (g_wifi_service.runtime_state == WIFI_RUNTIME_OFFLINE ||
            g_wifi_service.runtime_state == WIFI_RUNTIME_SUSPENDED)
    {
        *immediate = true;
    }
    else if (g_wifi_service.runtime_state == WIFI_RUNTIME_READY)
    {
        g_wifi_service.admission_generation =
            wifi_service_internal_next_generation();
        g_wifi_service.runtime_state = WIFI_RUNTIME_SUSPEND_PENDING;
        g_wifi_service.accept_commands = false;
    }
    else
    {
        result = ESP_ERR_INVALID_STATE;
    }
    return result;
}

static esp_err_t _wifi_service_prepare_resume_locked(bool *immediate)
{
    esp_err_t result = ESP_OK;
    if (g_wifi_service.runtime_state == WIFI_RUNTIME_OFFLINE ||
            g_wifi_service.runtime_state == WIFI_RUNTIME_READY)
    {
        *immediate = true;
    }
    else if (g_wifi_service.runtime_state == WIFI_RUNTIME_SUSPENDED)
    {
        g_wifi_service.admission_generation =
            wifi_service_internal_next_generation();
        g_wifi_service.runtime_state = WIFI_RUNTIME_RESUME_PENDING;
        g_wifi_service.accept_commands = false;
    }
    else if (g_wifi_service.runtime_state == WIFI_RUNTIME_CLEANUP_PENDING)
    {
        g_wifi_service.admission_generation =
            wifi_service_internal_next_generation();
        g_wifi_service.runtime_state = WIFI_RUNTIME_DEINITIALIZING;
        g_wifi_service.accept_commands = false;
    }
    else
    {
        result = ESP_ERR_INVALID_STATE;
    }
    return result;
}

static esp_err_t _wifi_service_prepare_deinit_locked(bool *immediate)
{
    esp_err_t result = ESP_OK;
    if (g_wifi_service.runtime_state == WIFI_RUNTIME_OFFLINE)
    {
        wifi_service_internal_clear_slots_locked();
        *immediate = true;
    }
    else if (g_wifi_service.runtime_state == WIFI_RUNTIME_READY ||
             g_wifi_service.runtime_state == WIFI_RUNTIME_SUSPENDED ||
             g_wifi_service.runtime_state == WIFI_RUNTIME_CLEANUP_PENDING)
    {
        g_wifi_service.admission_generation =
            wifi_service_internal_next_generation();
        g_wifi_service.runtime_state = WIFI_RUNTIME_DEINITIALIZING;
        g_wifi_service.accept_commands = false;
    }
    else
    {
        result = ESP_ERR_INVALID_STATE;
    }
    return result;
}

static esp_err_t _wifi_service_prepare_control(wifi_control_type_t type,
        bool *immediate)
{
    *immediate = false;
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    esp_err_t result = ESP_ERR_INVALID_ARG;
    switch (type)
    {
    case WIFI_CONTROL_INIT:
        result = _wifi_service_prepare_init_locked(immediate);
        break;
    case WIFI_CONTROL_SUSPEND:
        result = _wifi_service_prepare_suspend_locked(immediate);
        break;
    case WIFI_CONTROL_RESUME:
        result = _wifi_service_prepare_resume_locked(immediate);
        break;
    case WIFI_CONTROL_DEINIT:
        result = _wifi_service_prepare_deinit_locked(immediate);
        break;
    case WIFI_CONTROL_NONE:
        result = ESP_ERR_INVALID_ARG;
        break;
    }
    if (result == ESP_OK && !*immediate)
    {
        atomic_store(&g_wifi_service.control_type, type);
        atomic_store(&g_wifi_service.control_generation, wifi_service_internal_next_generation());
        atomic_store(&g_wifi_service.control_completed_generation, 0);
        atomic_store(&g_wifi_service.control_inflight, true);
    }
    xSemaphoreGive(g_wifi_service.state_mutex);
    return result;
}

static esp_err_t _wifi_service_consume_inflight(
    wifi_control_type_t type, const wifi_deadline_t *deadline, bool *reused)
{
    *reused = false;
    if (!atomic_load_explicit(&g_wifi_service.control_inflight,
                              memory_order_acquire))
    {
        return ESP_OK;
    }
    wifi_control_type_t inflight =
        (wifi_control_type_t)atomic_load(&g_wifi_service.control_type);
    uint64_t generation = atomic_load(&g_wifi_service.control_generation);
    if (xSemaphoreTake(g_wifi_service.control_done,
                       _wifi_service_remaining(deadline)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    const uint64_t completed = atomic_load_explicit(
                                   &g_wifi_service.control_completed_generation,
                                   memory_order_acquire);
    if (completed != generation)
    {
        return ESP_FAIL;
    }
    esp_err_t completed_result = (esp_err_t)atomic_load_explicit(
                                     &g_wifi_service.control_result,
                                     memory_order_acquire);
    atomic_store(&g_wifi_service.control_inflight, false);
    atomic_store(&g_wifi_service.control_type, WIFI_CONTROL_NONE);
    if (inflight == type)
    {
        *reused = true;
        return completed_result;
    }
    return ESP_OK;
}

static esp_err_t _wifi_service_submit_control(
    wifi_control_type_t type, const wifi_deadline_t *deadline)
{
    bool immediate = false;
    esp_err_t result = _wifi_service_prepare_control(type, &immediate);
    if (result != ESP_OK || immediate)
    {
        return result;
    }

    (void)xSemaphoreTake(g_wifi_service.control_done, 0);
    const uint64_t generation = atomic_load(&g_wifi_service.control_generation);
    atomic_store_explicit(&g_wifi_service.control_request, type, memory_order_release);
    const wifi_queue_item_t wake =
    {
        .type = WIFI_ITEM_CONTROL,
    };
    (void)xQueueSend(g_wifi_service.queue, &wake, 0U);

    if (xSemaphoreTake(g_wifi_service.control_done,
                       _wifi_service_remaining(deadline)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    if (atomic_load_explicit(&g_wifi_service.control_completed_generation,
                             memory_order_acquire) != generation)
    {
        return ESP_FAIL;
    }
    result = (esp_err_t)atomic_load_explicit(&g_wifi_service.control_result,
        memory_order_acquire);
    atomic_store(&g_wifi_service.control_inflight, false);
    atomic_store(&g_wifi_service.control_type, WIFI_CONTROL_NONE);
    return result;
}

static esp_err_t _wifi_service_control(wifi_control_type_t type,
                                       uint32_t timeout_ms,
                                       const wifi_service_config_t *config)
{
    if (config == NULL && atomic_load_explicit(&g_wifi_service.core_state,
            memory_order_acquire) != WIFI_CORE_READY)
    {
        return type == WIFI_CONTROL_DEINIT ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    const wifi_service_config_t *effective_config = config != NULL ?
        config : &g_wifi_service.config;
    esp_err_t result = _wifi_service_ensure_core(effective_config);
    bool control_owned = false;
    if (result != ESP_OK)
    {
        return result;
    }
    if (xTaskGetCurrentTaskHandle() == g_wifi_service.worker)
    {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_deadline_t deadline = _wifi_service_deadline(timeout_ms);
    if (xSemaphoreTake(g_wifi_service.control_mutex,
                       _wifi_service_remaining(&deadline)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    control_owned = true;

    if (config != NULL)
    {
        result = _wifi_service_apply_config_locked(config);
        if (result != ESP_OK)
        {
            goto exit;
        }
    }

    bool reused = false;
    result = _wifi_service_consume_inflight(type, &deadline, &reused);
    if (result != ESP_OK || reused)
    {
        goto exit;
    }
    result = _wifi_service_submit_control(type, &deadline);

exit:
    if (control_owned)
    {
        xSemaphoreGive(g_wifi_service.control_mutex);
    }
    return result;
}

esp_err_t wifi_service_init_with_timeout(const wifi_service_config_t *config,
        uint32_t timeout_ms)
{
    if (config == NULL || config->task_priority == 0U ||
            config->task_priority >= configMAX_PRIORITIES ||
            timeout_ms == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = _wifi_service_control(WIFI_CONTROL_INIT,
        timeout_ms, config);
    if (result == ESP_OK)
    {
        LOG_I("ready: scan=%u, queue=%u, credentials=RAM-only",
              (unsigned)WIFI_SERVICE_MAX_SCAN_RECORDS,
              (unsigned)CONFIG_WIFI_SERVICE_QUEUE_DEPTH);
    }
    return result;
}

esp_err_t wifi_service_init(const wifi_service_config_t *config)
{
    return wifi_service_init_with_timeout(config,
                                          WIFI_SERVICE_WAIT_FOREVER);
}

esp_err_t wifi_service_deinit(uint32_t timeout_ms)
{
    return _wifi_service_control(WIFI_CONTROL_DEINIT, timeout_ms, NULL);
}

esp_err_t wifi_service_suspend(uint32_t timeout_ms)
{
    return _wifi_service_control(WIFI_CONTROL_SUSPEND, timeout_ms, NULL);
}

esp_err_t wifi_service_resume(uint32_t timeout_ms)
{
    return _wifi_service_control(WIFI_CONTROL_RESUME, timeout_ms, NULL);
}

esp_err_t wifi_service_get_lifecycle(wifi_service_lifecycle_t *snapshot)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *snapshot = (wifi_service_lifecycle_t)
    {
        0
    };
    const int core = atomic_load(&g_wifi_service.core_state);
    if (core == WIFI_CORE_READY)
    {
        xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
        snapshot->state = g_wifi_service.runtime_state;
        snapshot->generation = atomic_load(&g_wifi_service.control_generation);
        snapshot->pending = atomic_load(&g_wifi_service.control_inflight) &&
                            atomic_load(&g_wifi_service.control_completed_generation) != snapshot->generation;
        snapshot->control = snapshot->pending ? atomic_load(&g_wifi_service.control_type) : WIFI_CONTROL_NONE;
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    else if (core == WIFI_CORE_CREATING)
    {
        snapshot->state = WIFI_RUNTIME_INITIALIZING;
        snapshot->control = WIFI_CONTROL_INIT;
        snapshot->pending = true;
    }
    return ESP_OK;
}

bool wifi_service_is_available(void)
{
    bool available = false;
    if (atomic_load(&g_wifi_service.core_state) == WIFI_CORE_READY)
    {
        xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
        available = g_wifi_service.status_cache.available;
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return available;
}

bool wifi_service_is_cleanup_pending(void)
{
    bool pending = false;
    if (atomic_load(&g_wifi_service.core_state) == WIFI_CORE_READY)
    {
        xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
        pending = g_wifi_service.runtime_state == WIFI_RUNTIME_CLEANUP_PENDING ||
                  g_wifi_service.runtime_state == WIFI_RUNTIME_DEINITIALIZING;
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return pending;
}

esp_err_t wifi_service_session_open(
    wifi_service_session_id_t *out_session_id)
{
    esp_err_t result = ESP_ERR_INVALID_ARG;
    bool state_owned = false;
    if (out_session_id == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_session_id = 0;
    if (atomic_load(&g_wifi_service.core_state) != WIFI_CORE_READY)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    state_owned = true;
    if (g_wifi_service.runtime_state != WIFI_RUNTIME_READY ||
            !g_wifi_service.accept_commands)
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    wifi_service_session_id_t session = wifi_service_internal_next_generation();
    g_wifi_service.current_session = session;
    g_wifi_service.current_operation = 0;
    g_wifi_service.cancel_session = 0;
    g_wifi_service.cancel_operation = 0;
    *out_session_id = session;
    result = ESP_OK;

exit:
    if (state_owned)
    {
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return result;
}

esp_err_t wifi_service_session_close(wifi_service_session_id_t session_id)
{
    esp_err_t result = ESP_ERR_INVALID_ARG;
    bool state_owned = false;
    if (session_id == 0 || atomic_load(&g_wifi_service.core_state) != WIFI_CORE_READY)
    {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    state_owned = true;
    if (g_wifi_service.current_session != session_id)
    {
        result = ESP_ERR_NOT_FOUND;
        goto exit;
    }
    g_wifi_service.current_session = 0;
    g_wifi_service.current_operation = 0;
    g_wifi_service.cancel_session = 0;
    g_wifi_service.cancel_operation = 0;
    result = ESP_OK;

exit:
    if (state_owned)
    {
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return result;
}

static bool _wifi_service_scan_allowed_locked(void)
{
    return g_wifi_service.status_cache.state == WIFI_SERVICE_STATE_IDLE ||
           g_wifi_service.status_cache.state == WIFI_SERVICE_STATE_IP_READY;
}

static bool _wifi_service_scan_targets_valid(
    const wifi_service_scan_target_t *targets, size_t target_count)
{
    if (target_count > WIFI_SERVICE_MAX_SCAN_TARGETS ||
            (target_count > 0U && targets == NULL))
    {
        return false;
    }
    for (size_t index = 0U; index < target_count; ++index)
    {
        const wifi_service_scan_target_t *target = &targets[index];

        if (target->ssid_length == 0U ||
                target->ssid_length > WIFI_SERVICE_SSID_MAX_BYTES ||
                (target->security != WIFI_SERVICE_SECURITY_OPEN &&
                 target->security != WIFI_SERVICE_SECURITY_PERSONAL))
        {
            return false;
        }
    }
    return true;
}

static esp_err_t _wifi_service_admit_item(
    wifi_item_type_t type, wifi_service_session_id_t session_id,
    const wifi_service_scan_target_t *targets, size_t target_count,
    wifi_service_operation_id_t *out_operation_id)
{
    esp_err_t result = ESP_ERR_INVALID_ARG;
    bool state_owned = false;
    if (session_id == 0 || out_operation_id == NULL ||
            !_wifi_service_scan_targets_valid(targets, target_count))
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_operation_id = 0;
    if (atomic_load(&g_wifi_service.core_state) != WIFI_CORE_READY)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    state_owned = true;
    if (g_wifi_service.runtime_state != WIFI_RUNTIME_READY ||
            !g_wifi_service.accept_commands ||
            g_wifi_service.current_session != session_id)
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    if (g_wifi_service.current_operation != 0 ||
            g_wifi_service.claimed_operation != 0 ||
            (type == WIFI_ITEM_SCAN && !_wifi_service_scan_allowed_locked()))
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    wifi_service_operation_id_t operation = wifi_service_internal_next_generation();
    wifi_queue_item_t item =
    {
        .type = type,
        .session_id = session_id,
        .operation_id = operation,
        .admission_generation = g_wifi_service.admission_generation,
    };
    if (type == WIFI_ITEM_SCAN)
    {
        g_wifi_service.scan_targets_valid = target_count > 0U;
        g_wifi_service.scan_target_count = (uint8_t)target_count;
        memset(g_wifi_service.scan_targets, 0,
               sizeof(g_wifi_service.scan_targets));
        if (target_count > 0U)
        {
            memcpy(g_wifi_service.scan_targets, targets,
                   target_count * sizeof(g_wifi_service.scan_targets[0]));
        }
    }
    if (xQueueSend(g_wifi_service.queue, &item, 0) != pdTRUE)
    {
        if (type == WIFI_ITEM_SCAN)
        {
            g_wifi_service.scan_targets_valid = false;
            g_wifi_service.scan_target_count = 0U;
            memset(g_wifi_service.scan_targets, 0,
                   sizeof(g_wifi_service.scan_targets));
        }
        result = ESP_ERR_NO_MEM;
        goto exit;
    }
    g_wifi_service.current_operation = operation;
    *out_operation_id = operation;
    result = ESP_OK;

exit:
    if (state_owned)
    {
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return result;
}

static esp_err_t _wifi_service_admit_simple(
    wifi_item_type_t type, wifi_service_session_id_t session_id,
    wifi_service_operation_id_t *out_operation_id)
{
    return _wifi_service_admit_item(type, session_id, NULL, 0U,
                                    out_operation_id);
}

const wifi_service_scan_target_t *wifi_service_internal_scan_targets(
    uint8_t *target_count)
{
    if (target_count == NULL)
    {
        return NULL;
    }
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    *target_count = g_wifi_service.scan_targets_valid ?
                    g_wifi_service.scan_target_count : 0U;
    const wifi_service_scan_target_t *targets = g_wifi_service.scan_targets;
    xSemaphoreGive(g_wifi_service.state_mutex);
    return targets;
}

void wifi_service_internal_clear_scan_targets(void)
{
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    g_wifi_service.scan_targets_valid = false;
    g_wifi_service.scan_target_count = 0U;
    memset(g_wifi_service.scan_targets, 0,
           sizeof(g_wifi_service.scan_targets));
    xSemaphoreGive(g_wifi_service.state_mutex);
}

esp_err_t wifi_service_request_scan(
    wifi_service_session_id_t session_id,
    wifi_service_operation_id_t *out_operation_id)
{
    return _wifi_service_admit_simple(WIFI_ITEM_SCAN, session_id,
                                      out_operation_id);
}

esp_err_t wifi_service_request_scan_targets(
    wifi_service_session_id_t session_id,
    const wifi_service_scan_target_t *targets, size_t target_count,
    wifi_service_operation_id_t *out_operation_id)
{
    return _wifi_service_admit_item(WIFI_ITEM_SCAN, session_id, targets,
                                    target_count, out_operation_id);
}

esp_err_t wifi_service_request_disconnect(
    wifi_service_session_id_t session_id,
    wifi_service_operation_id_t *out_operation_id)
{
    return _wifi_service_admit_simple(WIFI_ITEM_DISCONNECT, session_id,
                                      out_operation_id);
}

static wifi_credential_slot_t *_wifi_service_reserve_credentials_locked(
    const wifi_service_credentials_t *credentials, uint8_t *slot_index)
{
    wifi_credential_slot_t *slot = NULL;
    for (size_t index = 0; index < WIFI_SERVICE_CREDENTIAL_SLOTS; ++index)
    {
        if (!g_wifi_service.credential_slots[index].in_use)
        {
            *slot_index = (uint8_t)index;
            slot = &g_wifi_service.credential_slots[index];
            break;
        }
    }
    if (slot != NULL)
    {
        wifi_service_secure_zero(slot, sizeof(*slot));
        slot->in_use = true;
        slot->generation = wifi_service_internal_next_generation();
        slot->value.ssid_length = (uint8_t)credentials->ssid_length;
        memcpy(slot->value.ssid, credentials->ssid, credentials->ssid_length);
        slot->value.password_length = (uint8_t)credentials->password_length;
        if (credentials->password_length > 0)
        {
            memcpy(slot->value.password, credentials->password,
                   credentials->password_length);
        }
        slot->value.security = credentials->security;
    }
    return slot;
}

static esp_err_t _wifi_service_enqueue_connect_locked(
    wifi_service_session_id_t session_id, wifi_credential_slot_t *slot,
    uint8_t slot_index, const wifi_service_connect_options_t *options,
    wifi_service_operation_id_t *out_operation_id)
{
    esp_err_t result = ESP_ERR_NO_MEM;
    wifi_service_operation_id_t operation =
        wifi_service_internal_next_generation();
    wifi_queue_item_t item =
    {
        .type = WIFI_ITEM_CONNECT,
        .session_id = session_id,
        .operation_id = operation,
        .admission_generation = g_wifi_service.admission_generation,
        .credential_generation = slot->generation,
        .credential_slot = slot_index,
        .options = *options,
    };
    if (xQueueSend(g_wifi_service.queue, &item, 0) == pdTRUE)
    {
        g_wifi_service.current_operation = operation;
        *out_operation_id = operation;
        result = ESP_OK;
    }
    return result;
}

static bool _wifi_service_connect_options_valid(
    const wifi_service_connect_options_t *options)
{
    return options == NULL ||
           (options->retry_limit <= WIFI_SERVICE_RETRY_LIMIT &&
            options->association_timeout_ms <=
            WIFI_SERVICE_MAX_PHASE_TIMEOUT_MS &&
            options->dhcp_timeout_ms <= WIFI_SERVICE_MAX_PHASE_TIMEOUT_MS);
}

esp_err_t wifi_service_request_connect(
    wifi_service_session_id_t session_id,
    const wifi_service_credentials_t *credentials,
    wifi_service_operation_id_t *out_operation_id)
{
    return wifi_service_request_connect_with_options(session_id, credentials,
            NULL, out_operation_id);
}

esp_err_t wifi_service_request_connect_with_options(
    wifi_service_session_id_t session_id,
    const wifi_service_credentials_t *credentials,
    const wifi_service_connect_options_t *options,
    wifi_service_operation_id_t *out_operation_id)
{
    esp_err_t result = ESP_ERR_INVALID_ARG;
    bool state_owned = false;
    wifi_credential_slot_t *slot = NULL;
    uint8_t slot_index = 0;
    /* An absent option block keeps the compiled retry limit; a supplied block
     * uses its value verbatim, so a zero limit means single attempt. */
    const wifi_service_connect_options_t budget =
    {
        .retry_limit = options != NULL ? options->retry_limit :
        WIFI_SERVICE_RETRY_LIMIT,
        .association_timeout_ms = options != NULL ?
        options->association_timeout_ms : 0U,
        .dhcp_timeout_ms = options != NULL ? options->dhcp_timeout_ms : 0U,
    };
    if (session_id == 0 || out_operation_id == NULL ||
            !wifi_service_credentials_valid(credentials) ||
            !_wifi_service_connect_options_valid(options))
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_operation_id = 0;
    if (atomic_load(&g_wifi_service.core_state) != WIFI_CORE_READY)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    state_owned = true;
    if (g_wifi_service.runtime_state != WIFI_RUNTIME_READY ||
            !g_wifi_service.accept_commands ||
            g_wifi_service.current_session != session_id ||
            g_wifi_service.current_operation != 0 ||
            g_wifi_service.claimed_operation != 0)
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    slot = _wifi_service_reserve_credentials_locked(credentials, &slot_index);
    if (slot == NULL)
    {
        result = ESP_ERR_NO_MEM;
        goto exit;
    }
    result = _wifi_service_enqueue_connect_locked(
                 session_id, slot, slot_index, &budget, out_operation_id);

exit:
    if (result != ESP_OK && slot != NULL)
    {
        wifi_service_secure_zero(slot, sizeof(*slot));
    }
    if (state_owned)
    {
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return result;
}

esp_err_t wifi_service_cancel(wifi_service_session_id_t session_id,
                              wifi_service_operation_id_t operation_id,
                              wifi_service_cancel_disposition_t
                              *out_disposition)
{
    esp_err_t result = ESP_OK;
    bool state_owned = false;
    if (out_disposition == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_disposition = WIFI_SERVICE_CANCEL_FAILURE;
    if (session_id == 0 || operation_id == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (atomic_load(&g_wifi_service.core_state) != WIFI_CORE_READY)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
    state_owned = true;
    if (g_wifi_service.claimed_session == session_id &&
            g_wifi_service.claimed_operation == operation_id)
    {
        *out_disposition =
            WIFI_SERVICE_CANCEL_TERMINAL_ALREADY_CLAIMED;
        goto exit;
    }
    if (g_wifi_service.current_session != session_id ||
            g_wifi_service.current_operation != operation_id)
    {
        *out_disposition = WIFI_SERVICE_CANCEL_NOT_FOUND;
        goto exit;
    }
    g_wifi_service.cancel_session = session_id;
    g_wifi_service.cancel_operation = operation_id;
    *out_disposition = WIFI_SERVICE_CANCEL_ACCEPTED;
    const wifi_queue_item_t wake =
    {
        .type = WIFI_ITEM_CONTROL,
    };
    (void)xQueueSend(g_wifi_service.queue, &wake, 0U);

exit:
    if (state_owned)
    {
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return result;
}

esp_err_t wifi_service_get_status(
    wifi_service_status_snapshot_t *snapshot)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (atomic_load(&g_wifi_service.core_state) != WIFI_CORE_READY)
    {
        memset(snapshot, 0, sizeof(*snapshot));
        snapshot->state = WIFI_SERVICE_STATE_OFFLINE;
        snapshot->last_error = ESP_ERR_INVALID_STATE;
    }
    else
    {
        xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
        *snapshot = g_wifi_service.status_cache;
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return ESP_OK;
}

esp_err_t wifi_service_get_scan_snapshot(
    wifi_service_scan_snapshot_t *snapshot)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (atomic_load(&g_wifi_service.core_state) != WIFI_CORE_READY)
    {
        memset(snapshot, 0, sizeof(*snapshot));
        snapshot->state = WIFI_SERVICE_SCAN_IDLE;
        snapshot->last_error = ESP_ERR_INVALID_STATE;
    }
    else
    {
        xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
        *snapshot = g_wifi_service.scan_cache;
        xSemaphoreGive(g_wifi_service.state_mutex);
    }
    return ESP_OK;
}

esp_err_t wifi_service_port_submit_event(
    const wifi_service_port_event_t *event)
{
    if (event == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (atomic_load_explicit(&g_wifi_service.core_state, memory_order_acquire) !=
            WIFI_CORE_READY)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const wifi_queue_item_t item =
    {
        .type = WIFI_ITEM_PORT_EVENT,
        .event = *event,
    };
    if (xQueueSend(g_wifi_service.queue, &item, 0) != pdTRUE)
    {
        atomic_store_explicit(&g_wifi_service.event_overflow, true,
                              memory_order_release);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

#ifdef WIFI_SERVICE_TESTING
bool wifi_service_test_credentials_are_zero(void)
{
    bool zero = true;
    if (atomic_load(&g_wifi_service.core_state) == WIFI_CORE_READY)
    {
        xSemaphoreTake(g_wifi_service.state_mutex, portMAX_DELAY);
        const uint8_t *bytes =
            (const uint8_t *)g_wifi_service.credential_slots;
        for (size_t index = 0;
                index < sizeof(g_wifi_service.credential_slots); ++index)
        {
            if (bytes[index] != 0)
            {
                zero = false;
                break;
            }
        }
        xSemaphoreGive(g_wifi_service.state_mutex);
        zero = zero && atomic_load_explicit(
                   &g_wifi_service.worker_credentials_zero,
                   memory_order_acquire);
    }
    return zero;
}
#endif
