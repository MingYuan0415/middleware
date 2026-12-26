#include "connectivity_manager_internal.h"
#include "freertos/task.h"

#include <string.h>

void manager_radio_use(manager_worker_t *worker, manager_radio_use_t use)
{
    worker->radio_use = use;
    worker->desired_enabled = use == MANAGER_RADIO_ACTIVE || use == MANAGER_RADIO_IDLE_WINDOW ||
                              use == MANAGER_RADIO_PARKED;
    if (worker->desired_enabled)
    {
        worker->status.radio_idle_timeout = false;
    }
    manager_refresh_idle_window(worker);
}

static esp_err_t _manager_open_session(manager_worker_t *worker)
{
    esp_err_t result = wifi_service_session_open(&worker->session_id);
    if (result == ESP_OK)
    {
        worker->service_operation_id = 0U;
        worker->service_status_generation = 0U;
        worker->service_scan_generation = 0U;
    }
    return result;
}

bool manager_radio_stopped(const manager_worker_t *worker)
{
    return !worker->radio.pending &&
           (worker->radio.state == WIFI_RUNTIME_SUSPENDED ||
            worker->radio.state == WIFI_RUNTIME_OFFLINE);
}

void manager_radio_schedule_retry(manager_worker_t *worker)
{
    uint32_t delay = worker->radio_retry_ms ? worker->radio_retry_ms * 2U : 100U;
    worker->radio_retry_ms = delay > 1000U ? 1000U : delay;
    worker->radio_retry_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(worker->radio_retry_ms);
}

void manager_radio_observe(manager_worker_t *worker)
{
    wifi_service_get_lifecycle(&worker->radio);
    worker->status.radio_available = !worker->radio.pending &&
                                     (worker->radio.state == WIFI_RUNTIME_READY ||
                                      worker->radio.state == WIFI_RUNTIME_SUSPENDED);
    if (worker->radio.state == WIFI_RUNTIME_OFFLINE)
    {
        worker->session_id = 0U;
    }
    if (worker->radio.state == WIFI_RUNTIME_CLEANUP_PENDING)
    {
        worker->radio_fault = true;
        if (!worker->radio_retry_ms)
        {
            manager_radio_schedule_retry(worker);
        }
    }
}

static esp_err_t _radio_cleanup(manager_worker_t *worker, uint32_t timeout_ms)
{
    if (worker->session_id)
    {
        (void)wifi_service_session_close(worker->session_id);
        worker->session_id = 0U;
    }
    return wifi_service_deinit(timeout_ms);
}

esp_err_t manager_radio_stop(manager_worker_t *worker, uint32_t timeout_ms)
{
    manager_radio_observe(worker);
    esp_err_t result = ESP_OK;
    if (!manager_radio_stopped(worker))
    {
        result = worker->radio.state == WIFI_RUNTIME_CLEANUP_PENDING ||
                 worker->radio.state == WIFI_RUNTIME_DEINITIALIZING ?
                 _radio_cleanup(worker, timeout_ms) : wifi_service_suspend(timeout_ms);
        manager_radio_observe(worker);
    }
    worker->radio_fault = !manager_radio_stopped(worker);
    if (worker->radio_fault)
    {
        if (!worker->radio_retry_ms ||
                (int32_t)(xTaskGetTickCount() - worker->radio_retry_deadline) >= 0)
        {
            manager_radio_schedule_retry(worker);
        }
        return result != ESP_OK ? result : ESP_ERR_INVALID_STATE;
    }
    worker->radio_retry_ms = 0U;
    return result;
}

esp_err_t manager_radio_start_bounded(manager_worker_t *worker, uint32_t timeout_ms)
{
    const TickType_t started = xTaskGetTickCount();
    esp_err_t result = ESP_OK;
    manager_radio_observe(worker);
    if (worker->radio.state == WIFI_RUNTIME_CLEANUP_PENDING ||
            worker->radio.state == WIFI_RUNTIME_DEINITIALIZING)
    {
        result = _radio_cleanup(worker, timeout_ms);
        manager_radio_observe(worker);
        if (timeout_ms != CONNECTIVITY_MANAGER_WAIT_FOREVER)
        {
            const uint32_t elapsed = (xTaskGetTickCount() - started) * portTICK_PERIOD_MS;
            timeout_ms = timeout_ms > elapsed ? timeout_ms - elapsed : 0U;
        }
    }
    if (result == ESP_OK && !timeout_ms)
    {
        result = ESP_ERR_TIMEOUT;
    }
    if (result == ESP_OK && (worker->radio.pending || worker->radio.state != WIFI_RUNTIME_READY))
    {
        const wifi_service_config_t config = {.task_priority = worker->config->wifi_task_priority};
        result = worker->radio.state == WIFI_RUNTIME_OFFLINE ||
                 worker->radio.state == WIFI_RUNTIME_INITIALIZING ?
                 wifi_service_init_with_timeout(&config, timeout_ms) : wifi_service_resume(timeout_ms);
        manager_radio_observe(worker);
    }
    if (result == ESP_OK && (worker->radio.pending || worker->radio.state != WIFI_RUNTIME_READY))
    {
        result = ESP_ERR_INVALID_STATE;
    }
    if (result == ESP_OK && !worker->session_id)
    {
        result = _manager_open_session(worker);
    }
    worker->radio_fault = result != ESP_OK && !manager_radio_stopped(worker);
    if (worker->radio_fault)
    {
        manager_radio_schedule_retry(worker);
    }
    else
    {
        worker->radio_retry_ms = 0U;
    }
    return result;
}

esp_err_t manager_radio_start(manager_worker_t *worker)
{
    manager_radio_observe(worker);
    return manager_radio_start_bounded(worker, worker->radio.state == WIFI_RUNTIME_OFFLINE ?
                                       CONNECTIVITY_MANAGER_RADIO_INIT_WAIT_MS : CONNECTIVITY_MANAGER_RADIO_WAIT_MS);
}

void manager_refresh_idle_window(manager_worker_t *worker)
{
    const uint32_t window_ms = worker->config->no_profile_radio_window_ms;

    if (worker->radio_use != MANAGER_RADIO_IDLE_WINDOW || window_ms == 0U)
    {
        return;
    }
    TickType_t window_ticks = pdMS_TO_TICKS(window_ms);

    if (window_ticks == 0U)
    {
        window_ticks = 1U;
    }
    const TickType_t now = worker->lifecycle == MANAGER_SUSPENDED ? worker->suspended_at : xTaskGetTickCount();
    worker->radio_idle_deadline = now + window_ticks;
}

void manager_resume_timers(manager_worker_t *worker, TickType_t elapsed)
{
    if (worker->radio_use == MANAGER_RADIO_PARKED)
    {
        worker->recovery_next_scan += elapsed;
    }
    if (manager_sweeping(worker))
    {
        worker->cycle_retry_deadline += elapsed;
        worker->retry_deadline += elapsed;
        worker->recovery_next_scan += elapsed;
    }
    if (worker->radio_use == MANAGER_RADIO_IDLE_WINDOW)
    {
        worker->radio_idle_deadline += elapsed;
    }
}

static TickType_t _radio_earlier(TickType_t wait, TickType_t now, TickType_t deadline)
{
    const int32_t remaining = (int32_t)(deadline - now);
    return remaining <= 0 ? 0U : (TickType_t)remaining < wait ? (TickType_t)remaining : wait;
}

TickType_t manager_next_wait(const manager_worker_t *worker, TickType_t now)
{
    if (worker->radio_retry_ms)
    {
        return _radio_earlier(portMAX_DELAY, now, worker->radio_retry_deadline);
    }
    if (worker->lifecycle != MANAGER_RUNNING)
    {
        return portMAX_DELAY;
    }
    TickType_t wait = worker->radio.state == WIFI_RUNTIME_READY ?
                      pdMS_TO_TICKS(CONNECTIVITY_MANAGER_FALLBACK_POLL_MS) : portMAX_DELAY;
    if (worker->cancel_intent != MANAGER_CANCEL_NONE)
    {
        wait = _radio_earlier(wait, now, worker->handoff_deadline);
    }
    if (worker->operation_kind == MANAGER_OPERATION_NONE)
    {
        if (worker->pending_command_valid || worker->phase == MANAGER_PHASE_PAUSED)
        {
            return 0U;
        }
        if (worker->radio_use == MANAGER_RADIO_IDLE_WINDOW && worker->config->no_profile_radio_window_ms)
        {
            wait = _radio_earlier(wait, now, worker->radio_idle_deadline);
        }
        if (worker->phase == MANAGER_PHASE_RECOVERY_WAIT || worker->radio_use == MANAGER_RADIO_PARKED)
        {
            wait = _radio_earlier(wait, now, worker->recovery_next_scan);
        }
    }
    if (manager_sweeping(worker) && worker->phase != MANAGER_PHASE_PAUSED &&
            worker->active_command != MANAGER_COMMAND_SCAN)
    {
        wait = _radio_earlier(wait, now, worker->cycle_retry_deadline);
        if (worker->phase == MANAGER_PHASE_SCAN_RETRY || worker->phase == MANAGER_PHASE_ATTEMPT_RETRY)
        {
            wait = _radio_earlier(wait, now, worker->retry_deadline);
        }
    }
    return wait;
}

esp_err_t manager_submit_connect(manager_worker_t *worker)
{
    const manager_profile_entry_t *target = &worker->target;
    const wifi_service_credentials_t credentials =
    {
        .ssid = (const char *)target->ssid,
        .ssid_length = target->ssid_length,
        .password = (const char *)target->password,
        .password_length = target->password_length,
        .security = target->security ==
        CONNECTIVITY_MANAGER_SECURITY_PERSONAL ?
        WIFI_SERVICE_SECURITY_PERSONAL :
        WIFI_SERVICE_SECURITY_OPEN,
    };
    /* The policy layer owns candidate ordering and attempt counting, so every
     * cycle attempt is exactly one association/DHCP phase in the executor. */
    const wifi_service_connect_options_t attempt_budget =
    {
        .retry_limit = CONNECTIVITY_MANAGER_ATTEMPT_BUDGET_RETRY_LIMIT,
        .association_timeout_ms =
        CONNECTIVITY_MANAGER_ATTEMPT_BUDGET_ASSOCIATION_TIMEOUT_MS,
        .dhcp_timeout_ms = CONNECTIVITY_MANAGER_ATTEMPT_BUDGET_DHCP_TIMEOUT_MS,
    };

    return wifi_service_request_connect_with_options(worker->session_id,
            &credentials, &attempt_budget, &worker->service_operation_id);
}

esp_err_t manager_submit_scan(manager_worker_t *worker)
{
    wifi_service_scan_target_t targets[CONNECTIVITY_MANAGER_MAX_PROFILES];
    memset(targets, 0, sizeof(targets));
    for (uint8_t index = 0U; index < worker->profile_count; ++index)
    {
        targets[index].ssid_length = worker->profiles[index].ssid_length;
        memcpy(targets[index].ssid, worker->profiles[index].ssid,
               worker->profiles[index].ssid_length);
        targets[index].security =
            (wifi_service_security_t)worker->profiles[index].security;
    }
    const esp_err_t result = wifi_service_request_scan_targets(
                                 worker->session_id, targets,
                                 worker->profile_count,
                                 &worker->service_operation_id);
    wifi_service_secure_zero(targets, sizeof(targets));
    return result;
}
