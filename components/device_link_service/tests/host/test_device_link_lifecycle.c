#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include "lifecycle.h"
#include "host_freertos.h"
#include "host_nv_storage.h"
#include "ble_runtime.h"

static const device_link_service_config_t s_config =
{
    .runtime_port = &fake_runtime_port,
    .window_ms = 120000U,
    .recovery = {
        .authentication_timeout_ms = 30000U, .authentication_grace_ms = 5000U,
        .recovery_cooldown_ms = 120000U, .reconnect_cooldown_ms = 300000U
    },
    .task_priority = 2U,
};

static atomic_bool s_pause_disabled_write;
static SemaphoreHandle_t s_policy_entered;
static SemaphoreHandle_t s_policy_release;
static atomic_bool s_pause_startup_wait;
static SemaphoreHandle_t s_startup_release;

uint32_t __real_ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t timeout);

uint32_t __wrap_ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t timeout)
{
    if (atomic_exchange(&s_pause_startup_wait, false))
    {
        /* Hold the very first wait until the initial publication and a
         * subsequent link event have both notified the worker. */
        xSemaphoreGive(fake_start_release);
        assert(xSemaphoreTake(s_startup_release, 2000U) == pdTRUE);
    }
    return __real_ulTaskNotifyTake(clear_on_exit, timeout);
}

esp_err_t __real_nv_storage_set_blob(const char *key, const void *data, size_t size);

esp_err_t __wrap_nv_storage_set_blob(const char *key, const void *data, size_t size)
{
    /* The version-1 Bluetooth policy stores enabled at byte 5. Pause the
     * rollback that restores disabled after an unsuccessful startup. */
    if (size == 8U && ((const uint8_t *)data)[5] == 0U &&
            atomic_exchange(&s_pause_disabled_write, false))
    {
        xSemaphoreGive(s_policy_entered);
        assert(xSemaphoreTake(s_policy_release, portMAX_DELAY) == pdTRUE);
    }
    return __real_nv_storage_set_blob(key, data, size);
}

static device_link_service_status_t _status(void)
{
    device_link_service_status_t status;
    assert(device_link_service_get_status(&status) == ESP_OK);
    return status;
}

static void _wait_settled(void)
{
    for (unsigned i = 0U; i < 3000U; ++i)
    {
        if (!_status().transitioning) return;
        vTaskDelay(1U);
    }
    assert(!"service did not settle");
}

static void _init(void)
{
    host_freertos_reset_controls();
    host_nv_storage_reset();
    fake_lifecycle_reset();
    assert(device_link_service_init(&s_config) == ESP_OK);
}

static void _deinit(void)
{
    assert(device_link_service_deinit(2000U) == ESP_OK);
    assert(host_freertos_wait_no_tasks(1000U));
    assert(host_freertos_live_semaphores() == 0U);
    assert(host_freertos_live_queues() == 0U);
    assert(!atomic_load(&fake_work_registered));
}

static void _barrier_create(SemaphoreHandle_t *entered, SemaphoreHandle_t *release)
{
    static StaticSemaphore_t storage[4];
    const unsigned slot = entered == &fake_start_entered ? 0U : 2U;

    *entered = xSemaphoreCreateBinaryStatic(&storage[slot]);
    *release = xSemaphoreCreateBinaryStatic(&storage[slot + 1U]);
    assert(*entered != NULL && *release != NULL);
}
static void _barrier_delete(SemaphoreHandle_t *entered, SemaphoreHandle_t *release)
{
    vSemaphoreDelete(*entered);
    vSemaphoreDelete(*release);
    *entered = NULL;
    *release = NULL;
}

static void test_immediate_reversals_and_idempotence(void)
{
    _init();
    const unsigned starts = atomic_load(&fake_start_calls);
    for (unsigned i = 0U; i < 50U; ++i)
    {
        assert(device_link_service_set_enabled(true, 1000U) == ESP_OK);
        assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
        assert(!_status().enabled && !fake_recovery_permitted());
        assert(device_link_service_set_enabled(true, 1000U) == ESP_OK);
        assert(_status().enabled && fake_recovery_permitted());
    }
    assert(atomic_load(&fake_start_calls) == starts + 50U);
    _deinit();
}

static void test_reverse_while_starting_and_stopping(void)
{
    _init();
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    _barrier_create(&fake_start_entered, &fake_start_release);
    assert(device_link_service_set_enabled(true, 0U) == ESP_OK);
    assert(xSemaphoreTake(fake_start_entered, 1000U) == pdTRUE);
    assert(device_link_service_is_busy());
    const unsigned starts = atomic_load(&fake_start_calls);
    assert(device_link_service_set_enabled(false, 5U) == ESP_ERR_TIMEOUT);
    assert(_status().transitioning);
    assert(device_link_service_set_enabled(true, 0U) == ESP_OK);
    assert(device_link_service_set_enabled(false, 0U) == ESP_OK);
    xSemaphoreGive(fake_start_release);
    _wait_settled();
    assert(!_status().enabled && !_status().desired_enabled);
    assert(!device_link_service_is_busy());
    assert(atomic_load(&fake_start_calls) == starts);
    _barrier_delete(&fake_start_entered, &fake_start_release);

    assert(device_link_service_set_enabled(true, 1000U) == ESP_OK);
    _barrier_create(&fake_stop_entered, &fake_stop_release);
    assert(device_link_service_set_enabled(false, 0U) == ESP_OK);
    assert(xSemaphoreTake(fake_stop_entered, 1000U) == pdTRUE);
    assert(device_link_service_is_busy());
    assert(device_link_service_set_enabled(true, 5U) == ESP_ERR_TIMEOUT);
    assert(_status().transitioning);
    xSemaphoreGive(fake_stop_release);
    assert(device_link_service_set_enabled(true, 1000U) == ESP_OK);
    _barrier_delete(&fake_stop_entered, &fake_stop_release);
    assert(!device_link_service_is_busy());
    _deinit();
}

static void test_failed_start_keeps_cleanup_ownership(void)
{
    _init();
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    atomic_store(&fake_start_result, ESP_FAIL);
    atomic_store(&fake_stop_result, ESP_FAIL);
    _barrier_create(&fake_start_entered, &fake_start_release);
    assert(device_link_service_set_enabled(true, 0U) == ESP_OK);
    assert(xSemaphoreTake(fake_start_entered, 1000U) == pdTRUE);
    assert(device_link_service_set_enabled(false, 5U) == ESP_ERR_TIMEOUT);
    xSemaphoreGive(fake_start_release);
    _wait_settled();
    _barrier_delete(&fake_start_entered, &fake_start_release);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_ERROR);
    assert(_status().policy_error != ESP_OK);
    assert(atomic_load(&fake_work_registered));
    assert(ble_runtime_get_state() == BLE_RUNTIME_STATE_FAULTED);
    atomic_store(&fake_start_result, ESP_OK);
    atomic_store(&fake_stop_result, ESP_OK);
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    assert(ble_runtime_get_state() == BLE_RUNTIME_STATE_STOPPED);
    assert(device_link_service_set_enabled(true, 1000U) == ESP_OK);
    _deinit();
}

static void test_partial_start_cleanup_preserves_retry_budget(void)
{
    _init();
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    const unsigned starts = atomic_load(&fake_start_calls);
    const unsigned writes = host_nv_storage_set_count();
    atomic_store(&fake_start_result, ESP_FAIL);
    atomic_store(&fake_deinit_result, ESP_FAIL);
    assert(device_link_service_set_enabled(true, 0U) == ESP_OK);
    for (unsigned i = 0U; i < 1000U && _status().policy_error == ESP_OK; ++i)
    {
        vTaskDelay(1U);
    }
    assert(_status().policy_error == ESP_FAIL);
    assert(atomic_load(&fake_work_registered));
    /* Only cleanup recovers. Its success must not give the same ON
     * request another full set of start attempts. */
    atomic_store(&fake_deinit_result, ESP_OK);
    _wait_settled();
    assert(_status().policy_error == ESP_FAIL);
    assert(!_status().enabled && !_status().desired_enabled);
    assert(atomic_load(&fake_start_calls) == starts + 3U);
    assert(host_nv_storage_set_count() == writes + 2U);
    assert(!device_link_service_is_busy());
    _deinit();
}

static void test_failed_policy_rollback_retries_same_target(void)
{
    _init();
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    atomic_store(&fake_start_result, ESP_FAIL);
    _barrier_create(&s_policy_entered, &s_policy_release);
    atomic_store(&s_pause_disabled_write, true);
    assert(device_link_service_set_enabled(true, 0U) == ESP_OK);
    assert(xSemaphoreTake(s_policy_entered, 2000U) == pdTRUE);
    host_nv_storage_fail_next_set(ESP_FAIL);
    xSemaphoreGive(s_policy_release);
    _wait_settled();
    _barrier_delete(&s_policy_entered, &s_policy_release);
    assert(_status().policy_error == ESP_FAIL);
    unsigned writes = host_nv_storage_set_count();
    atomic_store(&fake_start_result, ESP_OK);
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    assert(host_nv_storage_set_count() == writes + 1U);
    uint8_t policy[8];
    size_t size = 0U;
    assert(host_nv_storage_copy(policy, sizeof(policy), &size));
    assert(size == sizeof(policy) && policy[5] == 0U);
    _deinit();
}

static void test_init_rollback_failure_retains_dependencies(void)
{
    host_freertos_reset_controls();
    host_nv_storage_reset();
    fake_lifecycle_reset();
    atomic_store(&fake_bridge_fail, true);
    assert(device_link_service_init(&s_config) == ESP_FAIL);
    assert(host_freertos_live_queues() == 0U);
    assert(!atomic_load(&fake_work_registered));
    atomic_store(&fake_bridge_fail, false);
    host_freertos_fail_next_task_creates(1U);
    assert(device_link_service_init(&s_config) == ESP_ERR_NO_MEM);
    assert(atomic_load(&fake_start_calls) == 0U);
    assert(host_freertos_live_queues() == 0U);
    assert(host_freertos_live_semaphores() == 0U);
    atomic_store(&fake_sync_result, ESP_FAIL);
    atomic_store(&fake_deinit_result, ESP_FAIL);
    assert(device_link_service_init(&s_config) == ESP_FAIL);
    assert(host_freertos_live_queues() == 1U);
    assert(host_freertos_live_semaphores() == 2U);
    assert(atomic_load(&fake_work_registered));
    atomic_store(&fake_deinit_result, ESP_OK);
    _deinit();
}

static void test_same_target_retry_during_policy_rollback(void)
{
    _init();
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    atomic_store(&fake_start_result, ESP_FAIL);
    atomic_store(&fake_stop_result, ESP_FAIL);
    _barrier_create(&s_policy_entered, &s_policy_release);
    atomic_store(&s_pause_disabled_write, true);
    assert(device_link_service_set_enabled(true, 0U) == ESP_OK);
    assert(xSemaphoreTake(s_policy_entered, 2000U) == pdTRUE);
    assert(ble_runtime_get_state() == BLE_RUNTIME_STATE_FAULTED);
    atomic_store(&fake_start_result, ESP_OK);
    atomic_store(&fake_stop_result, ESP_OK);
    assert(device_link_service_set_enabled(false, 5U) == ESP_ERR_TIMEOUT);
    xSemaphoreGive(s_policy_release);
    _wait_settled();
    assert(ble_runtime_get_state() == BLE_RUNTIME_STATE_STOPPED);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_DISABLED);
    assert(_status().policy_error == ESP_OK);
    _barrier_delete(&s_policy_entered, &s_policy_release);
    _deinit();
}

static void test_window_callbacks_and_physical_status(void)
{
    _init();
    atomic_store(&fake_gate_event, BLE_PORT_EVENT_CONNECT);
    assert(device_link_service_open_window() == ESP_OK);
    for (unsigned i = 0U; i < 1000U && !_status().client_connected; ++i) vTaskDelay(1U);
    assert(_status().client_connected);
    assert(!_status().active);
    fake_lifecycle_event(BLE_PORT_EVENT_DISCONNECT);
    atomic_store(&fake_gate_event, BLE_PORT_EVENT_RESET);
    assert(device_link_service_open_window() == ESP_OK);
    for (unsigned i = 0U; i < 1000U &&
            _status().last_error != ESP_ERR_INVALID_STATE; ++i) vTaskDelay(1U);
    assert(!_status().active && _status().last_error == ESP_ERR_INVALID_STATE);
    assert(device_link_service_open_window() == ESP_OK);
    for (unsigned i = 0U; i < 1000U && !_status().active; ++i) vTaskDelay(1U);
    assert(_status().active && !fake_recovery_permitted());
    atomic_store(&fake_gate_event, BLE_PORT_EVENT_RESET);
    assert(device_link_service_close_window() == ESP_OK);
    for (unsigned i = 0U; i < 1000U && _status().active; ++i) vTaskDelay(1U);
    assert(!_status().active && fake_recovery_permitted());
    atomic_store(&fake_adv_state, BLE_ADV_MANAGER_STATE_FAULTED);
    fake_lifecycle_event(BLE_PORT_EVENT_ADV_STARTED);
    for (unsigned i = 0U; i < 1000U && _status().state != DEVICE_LINK_SERVICE_STATE_ERROR; ++i) vTaskDelay(1U);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_ERROR);
    assert(!_status().public_discovery);
    atomic_store(&fake_flags, BLE_LINK_STATE_FLAG_BOUND);
    fake_lifecycle_event(BLE_PORT_EVENT_RESET);
    for (unsigned i = 0U; i < 1000U && !_status().bound; ++i) vTaskDelay(1U);
    assert(_status().bound && !_status().client_connected);
    _deinit();
}

static void test_shutdown_retires_failed_window_close(void)
{
    _init();
    assert(device_link_service_open_window() == ESP_OK);
    for (unsigned i = 0U; i < 1000U && !_status().active; ++i) vTaskDelay(1U);
    assert(_status().active);
    atomic_store(&fake_gate_result, ESP_FAIL);
    assert(device_link_service_close_window() == ESP_OK);
    for (unsigned i = 0U; i < 1000U && _status().last_error != ESP_FAIL; ++i) vTaskDelay(1U);
    assert(_status().last_error == ESP_FAIL);
    const unsigned stops = atomic_load(&fake_stop_calls);
    assert(device_link_service_set_enabled(false, 1000U) == ESP_FAIL);
    assert(atomic_load(&fake_stop_calls) == stops);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_ERROR);
    atomic_store(&fake_gate_result, ESP_OK);
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    vTaskDelay(1U); /* No gate retry may run against the released host. */
    assert(!_status().active);
    atomic_store(&fake_gate_result, ESP_OK);
    assert(device_link_service_set_enabled(true, 1000U) == ESP_OK);
    assert(device_link_service_open_window() == ESP_OK);
    for (unsigned i = 0U; i < 1000U && !_status().active; ++i) vTaskDelay(1U);
    assert(_status().active);
    _deinit();
}

static void _wait_count(atomic_uint *counter, unsigned expected)
{
    for (unsigned i = 0U; i < 2000U && atomic_load(counter) < expected; ++i)
    {
        vTaskDelay(1U);
    }
    assert(atomic_load(counter) >= expected);
}

static void test_shutdown_retains_cleanup_and_latest_target(void)
{
    _init();
    fake_lifecycle_event(BLE_PORT_EVENT_CONNECT);
    _barrier_create(&fake_drain_entered, &fake_drain_release);
    atomic_store(&fake_drain_event, BLE_PORT_EVENT_DISCONNECT);
    assert(device_link_service_set_enabled(false, 0U) == ESP_OK);
    assert(xSemaphoreTake(fake_drain_entered, 1000U) == pdTRUE);
    assert(!fake_recovery_permitted());
    const unsigned starts = atomic_load(&fake_start_calls);
    const unsigned stops = atomic_load(&fake_stop_calls);
    const unsigned checks = atomic_load(&fake_cleanup_checks);
    /* This target equals the old enabled state, but admission is closing. */
    assert(device_link_service_set_enabled(true, 5U) == ESP_ERR_TIMEOUT);
    xSemaphoreGive(fake_drain_release);
    _wait_count(&fake_cleanup_checks, checks + 1U);
    _barrier_delete(&fake_drain_entered, &fake_drain_release);
    _wait_count(&fake_cleanup_checks, checks + 2U);
    const unsigned writes = host_nv_storage_set_count();

    _wait_count(&fake_cleanup_checks, checks + 5U);
    assert(_status().transitioning && _status().desired_enabled);
    assert(_status().policy_error == ESP_OK);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_STARTING);
    assert(host_nv_storage_set_count() == writes);
    assert(atomic_load(&fake_start_calls) == starts);
    assert(atomic_load(&fake_stop_calls) == stops);
    atomic_store(&fake_cleanup_pending, false);
    assert(device_link_service_set_enabled(true, 2000U) == ESP_OK);
    assert(atomic_load(&fake_stop_calls) == stops + 1U);
    assert(atomic_load(&fake_start_calls) == starts + 1U);
    _deinit();
}

static void test_cleanup_timeout_preserves_resources_for_deinit(void)
{
    _init();
    atomic_store(&fake_cleanup_pending, true);
    const unsigned stops = atomic_load(&fake_stop_calls);
    assert(device_link_service_set_enabled(false, 5U) == ESP_ERR_TIMEOUT);
    _wait_count(&fake_cleanup_checks, 1U);
    host_freertos_advance_ticks(2500U);
    /* An identical in-progress request must not restart the operation budget. */
    assert(device_link_service_set_enabled(false, 0U) == ESP_OK);
    host_freertos_advance_ticks(2501U);
    _wait_settled();
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_ERROR);
    assert(_status().policy_error == ESP_ERR_TIMEOUT);
    assert(atomic_load(&fake_stop_calls) == stops);
    assert(atomic_load(&fake_work_registered));
    assert(device_link_service_deinit(5U) == ESP_ERR_TIMEOUT);
    assert(atomic_load(&fake_stop_calls) == stops);
    atomic_store(&fake_cleanup_pending, false);
    _deinit();
}

static void test_cleanup_timeout_recovers_without_another_request(void)
{
    _init();
    atomic_store(&fake_cleanup_pending, true);
    assert(device_link_service_set_enabled(false, 0U) == ESP_OK);
    _wait_count(&fake_cleanup_checks, 1U);
    host_freertos_advance_ticks(5001U);
    _wait_settled();
    assert(_status().policy_error == ESP_ERR_TIMEOUT);
    assert(device_link_service_is_busy());
    assert(atomic_load(&fake_work_registered));
    const unsigned checks = atomic_load(&fake_cleanup_checks);
    const unsigned writes = host_nv_storage_set_count();
    assert(writes == 1U);

    /* Unrelated notifications must not start another rapid retry loop. */
    host_freertos_advance_ticks(500U);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_STOPPED);
    vTaskDelay(10U);
    assert(atomic_load(&fake_cleanup_checks) == checks);
    host_freertos_advance_ticks(501U);
    _wait_count(&fake_cleanup_checks, checks + 1U);
    assert(device_link_service_is_busy());
    assert(atomic_load(&fake_stop_calls) == 0U);
    atomic_store(&fake_cleanup_pending, false);
    /* The worker's own deadline must finish cleanup with no API request. */
    for (unsigned i = 0U; i < 3000U && device_link_service_is_busy(); ++i)
    {
        vTaskDelay(1U);
    }
    assert(!device_link_service_is_busy());
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_DISABLED);
    assert(_status().policy_error == ESP_OK);
    assert(atomic_load(&fake_stop_calls) == 1U);
    assert(atomic_load(&fake_deinit_calls) == 1U);
    assert(!atomic_load(&fake_work_registered));
    assert(host_nv_storage_set_count() == writes);
    _deinit();
}

static void test_barrier_timeout_keeps_stop_phase(void)
{
    _init();
    atomic_store(&fake_drain_result, ESP_ERR_TIMEOUT);
    const unsigned stops = atomic_load(&fake_stop_calls);
    const unsigned starts = atomic_load(&fake_start_calls);
    assert(device_link_service_set_enabled(false, 1000U) == ESP_ERR_TIMEOUT);
    _wait_settled();
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_ERROR);
    assert(atomic_load(&fake_stop_calls) == stops);
    atomic_store(&fake_drain_result, ESP_OK);
    assert(device_link_service_set_enabled(true, 2000U) == ESP_OK);
    assert(atomic_load(&fake_stop_calls) == stops + 1U);
    assert(atomic_load(&fake_start_calls) == starts + 1U);
    _deinit();
}

static void _wait_bound(void)
{
    for (unsigned attempt = 0U; attempt < 1000U; ++attempt)
    {
        const device_link_service_status_t status = _status();
        if (status.bound && !status.binding_unknown) return;
        vTaskDelay(1U);
    }
    assert(!"binding snapshot did not settle");
}

static void _bind_phone(void)
{
    atomic_store(&fake_flags, BLE_LINK_STATE_FLAG_BOUND);
    fake_lifecycle_event(BLE_PORT_EVENT_RESET);
    _wait_bound();
}

static void test_link_event_coalesced_with_startup(void)
{
    StaticSemaphore_t release = {0};
    _barrier_create(&fake_start_entered, &fake_start_release);
    s_startup_release = xSemaphoreCreateBinaryStatic(&release);
    assert(s_startup_release != NULL);
    atomic_store(&s_pause_startup_wait, true);
    _init();
    assert(!_status().bound);
    assert(!device_link_service_is_busy());
    fake_lifecycle_event(BLE_PORT_EVENT_CONNECT);
    atomic_store(&fake_flags, BLE_LINK_STATE_FLAG_BOUND);
    fake_lifecycle_event(BLE_PORT_EVENT_DISCONNECT);
    /* The worker is still paused. The new bond must protect advertising
     * even before the first post-disconnect status publication. */
    assert(!_status().bound);
    assert(device_link_service_is_busy());
    fake_lifecycle_event(BLE_PORT_EVENT_RESET);
    xSemaphoreGive(s_startup_release);
    _wait_bound();
    assert(device_link_service_is_busy());
    vSemaphoreDelete(s_startup_release);
    s_startup_release = NULL;
    _barrier_delete(&fake_start_entered, &fake_start_release);
    _deinit();
}

static void test_bound_reconnect_blocks_standby_until_disabled(void)
{
    _init();
    _bind_phone();
    fake_lifecycle_event(BLE_PORT_EVENT_CONNECT);
    fake_lifecycle_event(BLE_PORT_EVENT_DISCONNECT);
    assert(device_link_service_is_busy());
    assert(device_link_service_suspend(1000U) == ESP_ERR_INVALID_STATE);
    assert(device_link_service_prepare_shutdown(1000U) == ESP_OK);
    assert(atomic_load(&fake_stop_calls) == 0U);
    assert(_status().bound);
    assert(device_link_service_resume(1000U) == ESP_OK);
    assert(device_link_service_set_enabled(false, 2000U) == ESP_OK);
    assert(_status().bound && !_status().enabled);
    assert(!device_link_service_can_idle());
    assert(!device_link_service_is_busy());
    const unsigned starts = atomic_load(&fake_start_calls);
    const unsigned writes = host_nv_storage_set_count();
    assert(device_link_service_suspend(1000U) == ESP_OK);
    assert(device_link_service_resume(1000U) == ESP_OK);
    _deinit();
    assert(atomic_load(&fake_start_calls) == starts);
    assert(host_nv_storage_set_count() == writes);

    assert(device_link_service_init(&s_config) == ESP_OK);
    assert(_status().binding_unknown && !_status().enabled);
    assert(!device_link_service_is_busy());
    _deinit();
}

static void _wait_advertising(void)
{
    for (unsigned i = 0U; i < 2000U; ++i)
    {
        const device_link_service_status_t status = _status();
        if (status.state == DEVICE_LINK_SERVICE_STATE_ADVERTISING && status.public_discovery)
        {
            assert(status.enabled && status.desired_enabled && !status.transitioning);
            assert(!status.active && !status.bound && !status.binding_unknown);
            assert(atomic_load(&fake_adv_state) == BLE_ADV_MANAGER_STATE_SLOW);
            assert(atomic_load(&fake_work_registered));
            return;
        }
        vTaskDelay(1U);
    }
    assert(!"slow advertising did not resume");
}

static void test_standby_releases_radio_without_changing_policy(void)
{
    _init();
    const unsigned writes = host_nv_storage_set_count();
    for (unsigned cycle = 1U; cycle <= 10U; ++cycle)
    {
        _wait_advertising();
        assert(!device_link_service_is_busy());
        assert(device_link_service_suspend(1000U) == ESP_OK);
        assert(device_link_service_suspend(1000U) == ESP_OK);
        const device_link_service_status_t status = _status();
        assert(status.state == DEVICE_LINK_SERVICE_STATE_SUSPENDED);
        assert(status.enabled && status.desired_enabled && !status.transitioning);
        assert(!status.public_discovery && !status.active && !status.binding_unknown);
        assert(!device_link_service_is_busy());
        assert(atomic_load(&fake_drain_calls) == cycle * 2U);
        assert(atomic_load(&fake_stop_calls) == cycle);
        assert(atomic_load(&fake_deinit_calls) == cycle);
        assert(!atomic_load(&fake_work_registered));
        assert(ble_runtime_get_state() == BLE_RUNTIME_STATE_STOPPED);
        assert(device_link_service_resume(1000U) == ESP_OK);
        _wait_advertising();
        assert(atomic_load(&fake_start_calls) == cycle + 1U);
        assert(host_nv_storage_set_count() == writes);
    }
    _deinit();
}

static void *_complete_adv_stop(void *arg)
{
    _wait_count(&fake_cleanup_checks, *(const unsigned *)arg);
    assert(atomic_load(&fake_adv_state) == BLE_ADV_MANAGER_STATE_STOPPING);
    atomic_store(&fake_delay_adv_stop, false);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_STOPPED);
    return NULL;
}

static void test_standby_waits_for_async_advertising_stop(void)
{
    _init();
    _wait_advertising();
    atomic_store(&fake_delay_adv_stop, true);
    unsigned check = atomic_load(&fake_cleanup_checks) + 1U;
    pthread_t host;
    assert(!pthread_create(&host, NULL, _complete_adv_stop, &check));
    assert(device_link_service_suspend(1000U) == ESP_OK);
    assert(!pthread_join(host, NULL));
    assert(atomic_load(&fake_adv_state) == BLE_ADV_MANAGER_STATE_STOPPED);
    assert(atomic_load(&fake_stop_calls) == 1U);
    assert(atomic_load(&fake_start_calls) == 1U);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_SUSPENDED);
    assert(device_link_service_resume(1000U) == ESP_OK);
    _wait_advertising();
    assert(atomic_load(&fake_start_calls) == 2U);
    assert(atomic_load(&fake_stop_calls) == 1U);

    atomic_store(&fake_delay_adv_stop, true);
    check = atomic_load(&fake_cleanup_checks) + 1U;
    assert(device_link_service_suspend(30U) == ESP_ERR_TIMEOUT);
    assert(device_link_service_resume(1000U) == ESP_OK);
    _complete_adv_stop(&check);
    _wait_count(&fake_start_calls, 3U);
    _wait_advertising();
    assert(!device_link_service_is_busy());
    assert(host_nv_storage_set_count() == 0U);
    _deinit();
}

static void test_standby_rechecks_pairing_window_and_link(void)
{
    _init();
    fake_lifecycle_event(BLE_PORT_EVENT_CONNECT);
    assert(device_link_service_suspend(1000U) == ESP_ERR_INVALID_STATE);
    assert(_status().client_connected);
    fake_lifecycle_event(BLE_PORT_EVENT_DISCONNECT);
    /* The FIFO may have admitted an OPEN after the PM admission check. */
    assert(device_link_service_open_window() == ESP_OK);
    assert(device_link_service_suspend(1000U) == ESP_ERR_INVALID_STATE);
    assert(_status().active);
    assert(device_link_service_prepare_shutdown(1000U) == ESP_OK);
    assert(!_status().active);
    assert(atomic_load(&fake_stop_calls) == 0U);
    assert(device_link_service_resume(1000U) == ESP_OK);
    _wait_advertising();
    _deinit();
}

static void test_standby_timeout_and_late_resume(void)
{
    _init();
    _barrier_create(&fake_stop_entered, &fake_stop_release);
    assert(device_link_service_suspend(30U) == ESP_ERR_TIMEOUT);
    assert(xSemaphoreTake(fake_stop_entered, 1000U) == pdTRUE);
    assert(device_link_service_is_busy());
    assert(device_link_service_resume(1000U) == ESP_OK);
    xSemaphoreGive(fake_stop_release);
    _wait_count(&fake_start_calls, 2U);
    _wait_advertising();
    assert(!device_link_service_is_busy());
    assert(host_nv_storage_set_count() == 0U);
    _barrier_delete(&fake_stop_entered, &fake_stop_release);
    _deinit();
}

static void test_rejected_standby_and_wake_retry(void)
{
    _init();
    atomic_store(&fake_drain_result, ESP_ERR_TIMEOUT);
    assert(device_link_service_suspend(1000U) == ESP_ERR_INVALID_STATE);
    assert(device_link_service_is_busy());
    assert(atomic_load(&fake_stop_calls) == 0U);
    _wait_count(&fake_drain_calls, 2U);
    atomic_store(&fake_drain_result, ESP_OK);
    host_freertos_advance_ticks(1001U);
    _wait_advertising();
    assert(!device_link_service_is_busy());
    assert(atomic_load(&fake_start_calls) == 2U);

    assert(device_link_service_suspend(1000U) == ESP_OK);
    atomic_store(&fake_start_result, ESP_FAIL);
    assert(device_link_service_resume(1000U) == ESP_OK);
    _wait_count(&fake_start_calls, 3U);
    _wait_settled();
    assert(device_link_service_is_busy());
    assert(_status().enabled && !_status().public_discovery);
    assert(_status().policy_error == ESP_FAIL);
    atomic_store(&fake_start_result, ESP_OK);
    host_freertos_advance_ticks(1001U);
    _wait_advertising();
    assert(!device_link_service_is_busy());
    assert(_status().policy_error == ESP_OK);
    assert(host_nv_storage_set_count() == 0U);
    _deinit();
}

static void test_policy_changes_during_standby(void)
{
    _init();
    assert(device_link_service_suspend(1000U) == ESP_OK);
    assert(device_link_service_set_enabled(false, 5U) == ESP_ERR_TIMEOUT);
    assert(device_link_service_is_busy());
    assert(device_link_service_resume(1000U) == ESP_OK);
    _wait_settled();
    assert(!_status().enabled);
    assert(atomic_load(&fake_start_calls) == 1U);

    assert(device_link_service_suspend(1000U) == ESP_OK);
    assert(device_link_service_set_enabled(true, 5U) == ESP_ERR_TIMEOUT);
    assert(device_link_service_is_busy());
    assert(atomic_load(&fake_start_calls) == 1U);
    assert(device_link_service_resume(1000U) == ESP_OK);
    _wait_advertising();
    assert(atomic_load(&fake_start_calls) == 2U);
    assert(host_nv_storage_set_count() == 2U);
    _deinit();
}

static void test_disable_during_standby_rollback_cleanup(void)
{
    _init();
    atomic_store(&fake_cleanup_pending, true);
    assert(device_link_service_suspend(1000U) == ESP_ERR_INVALID_STATE);
    _wait_count(&fake_cleanup_checks, 2U);
    assert(device_link_service_is_busy());
    _barrier_create(&fake_stop_entered, &fake_stop_release);
    atomic_store(&fake_cleanup_pending, false);
    host_freertos_advance_ticks(1001U);
    assert(xSemaphoreTake(fake_stop_entered, 2000U) == pdTRUE);
    /* Supersede the restore while cleanup is finishing on the host. */
    assert(device_link_service_set_enabled(false, 0U) == ESP_OK);
    xSemaphoreGive(fake_stop_release);
    _wait_count(&fake_deinit_calls, 1U);
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    assert(!device_link_service_is_busy());
    assert(!atomic_load(&fake_work_registered));
    assert(atomic_load(&fake_start_calls) == 1U);
    assert(host_nv_storage_set_count() == 1U);
    _barrier_delete(&fake_stop_entered, &fake_stop_release);
    _deinit();
}

static void test_standby_rolls_back_a_late_connection(void)
{
    _init();
    atomic_store(&fake_drain_event, BLE_PORT_EVENT_CONNECT);
    assert(device_link_service_suspend(1000U) == ESP_ERR_INVALID_STATE);
    assert(device_link_service_is_busy());
    assert(atomic_load(&fake_stop_calls) == 0U);
    assert(atomic_load(&fake_cleanup_pending));
    fake_lifecycle_event(BLE_PORT_EVENT_DISCONNECT);
    atomic_store(&fake_cleanup_pending, false);
    host_freertos_advance_ticks(1001U);
    _wait_advertising();
    assert(!device_link_service_is_busy());
    assert(atomic_load(&fake_start_calls) == 2U);
    assert(host_nv_storage_set_count() == 0U);
    _deinit();
}

static void test_failed_disable_write_on_wake_keeps_previous_policy(void)
{
    _init();
    assert(device_link_service_suspend(1000U) == ESP_OK);
    host_nv_storage_fail_next_set(ESP_FAIL);
    assert(device_link_service_set_enabled(false, 0U) == ESP_OK);
    assert(device_link_service_resume(1000U) == ESP_OK);
    _wait_settled();
    assert(_status().policy_error == ESP_FAIL);
    assert(_status().enabled && _status().desired_enabled);
    host_freertos_advance_ticks(1001U);
    for (unsigned i = 0U; i < 2000U && !_status().public_discovery; ++i)
    {
        vTaskDelay(1U);
    }
    assert(_status().public_discovery && _status().policy_error == ESP_FAIL);
    assert(atomic_load(&fake_start_calls) == 2U);
    assert(host_nv_storage_set_count() == 0U);
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    assert(!_status().enabled && _status().policy_error == ESP_OK);
    _deinit();
}

static void _wait_revoke_complete(void)
{
    for (unsigned attempt = 0U; attempt < 1000U && _status().revoke_pending; ++attempt)
        vTaskDelay(1U);
    assert(!_status().revoke_pending);
}

static void _unexpected_cancel(void)
{
    assert(!"numeric comparison cancel called before host start");
}

static void test_offline_revoke_after_cold_boot_disabled_skips_cancel(void)
{
    _init();
    assert(device_link_service_set_enabled(false, 2000U) == ESP_OK);
    _deinit();
    fake_lifecycle_reset();
    ble_runtime_host_port_t runtime = fake_runtime_port;
    runtime.numeric_comparison_cancel = _unexpected_cancel;
    device_link_service_config_t config = s_config;
    config.runtime_port = &runtime;
    assert(device_link_service_init(&config) == ESP_OK);
    assert(atomic_load(&fake_start_calls) == 0U);
    assert(!_status().enabled && _status().binding_unknown);
    assert(device_link_service_revoke_binding() == ESP_OK);
    _wait_count(&fake_location_clears, 1U);
    assert(atomic_load(&fake_revoke_pending) && _status().revoke_pending);
    assert(atomic_load(&fake_start_calls) == 0U);
    _deinit();
    assert(atomic_load(&fake_revoke_pending));
    assert(atomic_load(&fake_start_calls) == 0U);
}

static void test_revoke_failure_preserves_binding_and_retry(void)
{
    _init();
    _bind_phone();
    atomic_store(&fake_journal_failures, 3U);
    assert(device_link_service_revoke_binding() == ESP_OK);
    assert(_status().revoke_pending && !fake_recovery_permitted());
    assert(device_link_service_revoke_binding() == ESP_OK);
    _wait_revoke_complete();
    assert(_status().bound && _status().revoke_error == ESP_FAIL);
    assert(fake_recovery_permitted());
    assert(device_link_service_is_busy());
    assert(!atomic_load(&fake_revoke_pending));
    assert(atomic_load(&fake_location_clears) == 0U);
    atomic_store(&fake_journal_failures, 1U);
    assert(device_link_service_revoke_binding() == ESP_OK);
    _wait_count(&fake_location_clears, 1U);
    assert(_status().bound && _status().revoke_pending);
    assert(!fake_recovery_permitted());
    assert(device_link_service_is_busy());
    assert(atomic_load(&fake_journal_calls) == 5U);
    atomic_store(&fake_revoke_pending, false);
    _wait_revoke_complete();
    assert(!_status().bound && _status().revoke_error == ESP_OK);
    assert(!device_link_service_is_busy());
    _deinit();
}

static void test_revoke_retries_location_clear_without_radio(void)
{
    _init();
    _bind_phone();
    assert(device_link_service_set_enabled(false, 2000U) == ESP_OK);
    assert(_status().bound && !_status().binding_unknown);
    atomic_store(&fake_location_fail, true);
    assert(device_link_service_revoke_binding() == ESP_OK);
    _wait_count(&fake_location_clears, 2U);
    assert(atomic_load(&fake_revoke_pending));
    assert(_status().bound && _status().revoke_pending);
    atomic_store(&fake_revoke_pending, false);
    assert(device_link_service_set_enabled(true, 2000U) == ESP_OK);
    _wait_revoke_complete();
    assert(!_status().bound && !_status().binding_unknown);
    assert(device_link_service_set_enabled(false, 2000U) == ESP_OK);
    _deinit();
    assert(device_link_service_init(&s_config) == ESP_OK);
    assert(!_status().enabled && _status().binding_unknown);
    assert(device_link_service_set_enabled(true, 2000U) == ESP_OK);
    assert(!_status().binding_unknown);
    _deinit();
}

static void test_shutdown_waits_for_revoke(void)
{
    _init();
    assert(device_link_service_revoke_binding() == ESP_OK);
    for (unsigned i = 0U; i < 1000U && !atomic_load(&fake_revoke_pending); ++i)
        vTaskDelay(1U);
    assert(atomic_load(&fake_revoke_pending));
    const unsigned stops = atomic_load(&fake_stop_calls);
    assert(device_link_service_set_enabled(false, 5U) == ESP_ERR_TIMEOUT);
    _wait_count(&fake_drain_calls, 1U);
    assert(atomic_load(&fake_stop_calls) == stops);
    atomic_store(&fake_revoke_pending, false);
    assert(device_link_service_set_enabled(false, 2000U) == ESP_OK);
    _deinit();
}

static void test_second_barrier_retains_late_disconnect_cleanup(void)
{
    _init();
    fake_lifecycle_event(BLE_PORT_EVENT_CONNECT);
    atomic_store(&fake_drain_event_at, 2U);
    atomic_store(&fake_drain_event, BLE_PORT_EVENT_DISCONNECT);
    const unsigned stops = atomic_load(&fake_stop_calls);

    assert(device_link_service_set_enabled(false, 5U) == ESP_ERR_TIMEOUT);
    _wait_count(&fake_drain_calls, 2U);
    assert(atomic_load(&fake_cleanup_pending));
    assert(atomic_load(&fake_stop_calls) == stops);
    atomic_store(&fake_cleanup_pending, false);
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    assert(atomic_load(&fake_stop_calls) == stops + 1U);
    _deinit();
}

static void test_unsynchronized_start_uses_partial_rollback(void)
{
    host_freertos_reset_controls();
    host_nv_storage_reset();
    fake_lifecycle_reset();
    atomic_store(&fake_sync_result, ESP_ERR_TIMEOUT);
    atomic_store(&fake_drain_result, ESP_ERR_INVALID_STATE);
    assert(device_link_service_init(&s_config) == ESP_ERR_TIMEOUT);
    assert(atomic_load(&fake_drain_calls) == 0U);
    assert(!atomic_load(&fake_work_registered));
    assert(host_freertos_live_queues() == 0U);
    assert(host_freertos_live_semaphores() == 0U);

    _init();
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    const unsigned drains = atomic_load(&fake_drain_calls);

    atomic_store(&fake_sync_result, ESP_ERR_TIMEOUT);
    atomic_store(&fake_drain_result, ESP_ERR_INVALID_STATE);
    assert(device_link_service_set_enabled(true, 1000U) == ESP_ERR_TIMEOUT);
    _wait_settled();
    assert(atomic_load(&fake_drain_calls) == drains);
    assert(ble_runtime_get_state() == BLE_RUNTIME_STATE_STOPPED);
    atomic_store(&fake_sync_result, ESP_OK);
    atomic_store(&fake_drain_result, ESP_OK);
    assert(device_link_service_set_enabled(true, 1000U) == ESP_OK);
    _deinit();
}

static void test_delayed_adv_completion_updates_idle_service(void)
{
    _init();
    assert(device_link_service_set_enabled(false, 1000U) == ESP_OK);
    atomic_store(&fake_delay_adv, true);
    assert(device_link_service_set_enabled(true, 1000U) == ESP_OK);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_STARTING);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_FAULTED);
    for (unsigned i = 0U; i < 1000U &&
            _status().state != DEVICE_LINK_SERVICE_STATE_ERROR; ++i) vTaskDelay(1U);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_ERROR);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_SLOW);
    for (unsigned i = 0U; i < 1000U && !_status().public_discovery; ++i) vTaskDelay(1U);
    assert(_status().state == DEVICE_LINK_SERVICE_STATE_ADVERTISING);
    assert(_status().public_discovery);
    _deinit();
}

static void test_expired_close_waits_for_retry(void)
{
    _init();
    assert(device_link_service_open_window() == ESP_OK);
    for (unsigned attempt = 0U; attempt < 1000U && !_status().active; ++attempt)
        vTaskDelay(1U);
    assert(_status().active);
    atomic_store(&fake_gate_result, ESP_FAIL);
    host_freertos_advance_ticks(pdMS_TO_TICKS(DEVICE_LINK_SERVICE_WINDOW_MS));
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_FAST);
    _wait_count(&fake_gate_calls, 2U);
    for (unsigned attempt = 0U; attempt < 1000U && _status().last_error != ESP_FAIL; ++attempt)
        vTaskDelay(1U);
    assert(_status().last_error == ESP_FAIL);
    const uint64_t generation = _status().generation;
    const unsigned calls = atomic_load(&fake_gate_calls);
    for (unsigned attempt = 0U; attempt < 10U; ++attempt)
    {
        fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_STOPPED);
        vTaskDelay(1U);
    }
    assert(atomic_load(&fake_gate_calls) == calls);
    assert(_status().generation == generation);
    atomic_store(&fake_gate_result, ESP_OK);
    for (unsigned attempt = 0U; attempt < 1000U && _status().active; ++attempt)
        vTaskDelay(1U);
    assert(!_status().active && _status().last_error == ESP_OK);
    _deinit();
}

static void test_deferred_window_expires_without_dropping_acl(void)
{
    _init();
    fake_lifecycle_event(BLE_PORT_EVENT_CONNECT);
    assert(device_link_service_open_window() == ESP_OK);
    for (unsigned attempt = 0U; attempt < 1000U && !_status().active; ++attempt)
        vTaskDelay(1U);
    assert(_status().active && _status().window_remaining_ms == 0U);
    assert(!fake_recovery_permitted());
    host_freertos_advance_ticks(pdMS_TO_TICKS(6000U));
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_STOPPED);
    for (unsigned attempt = 0U; attempt < 1000U && _status().active; ++attempt)
        vTaskDelay(1U);
    assert(!_status().active && _status().last_error == ESP_ERR_TIMEOUT);
    assert(device_link_service_is_busy());
    atomic_store(&fake_disconnect_result, ESP_FAIL);
    assert(device_link_service_open_window() == ESP_OK);
    for (unsigned attempt = 0U; attempt < 1000U && _status().last_error != ESP_FAIL; ++attempt)
        vTaskDelay(1U);
    assert(!_status().active && _status().last_error == ESP_FAIL);
    fake_lifecycle_event(BLE_PORT_EVENT_DISCONNECT);
    for (unsigned attempt = 0U; attempt < 1000U && _status().client_connected; ++attempt)
        vTaskDelay(1U);
    assert(!device_link_service_is_busy() && !_status().active);
    _deinit();
}

static void test_deinit_limits_runtime_stop(void)
{
    _init();
    _barrier_create(&fake_stop_entered, &fake_stop_release);
    const TickType_t started = xTaskGetTickCount();
    assert(device_link_service_deinit(30U) == ESP_ERR_TIMEOUT);
    assert(xTaskGetTickCount() - started < pdMS_TO_TICKS(250U));
    assert(xSemaphoreTake(fake_stop_entered, 1000U) == pdTRUE);
    assert(device_link_service_deinit(0U) == ESP_ERR_TIMEOUT);
    assert(device_link_service_init(&s_config) == ESP_ERR_INVALID_STATE);
    assert(host_freertos_live_queues() == 1U);
    assert(atomic_load(&fake_work_registered));
    assert(atomic_load(&fake_deinit_calls) == 0U);
    xSemaphoreGive(fake_stop_release);
    assert(device_link_service_deinit(2000U) == ESP_OK);
    assert(atomic_load(&fake_stop_calls) == 1U);
    assert(atomic_load(&fake_deinit_calls) == 1U);
    _barrier_delete(&fake_stop_entered, &fake_stop_release);
    _deinit();
}

static void test_deinit_waits_for_exit_signal_on_retry(void)
{
    _init();
    host_freertos_block_next_binary_give();
    assert(device_link_service_deinit(30U) == ESP_ERR_TIMEOUT);
    assert(host_freertos_wait_binary_give_blocked(1000U));
    assert(atomic_load(&fake_deinit_calls) == 1U);
    assert(device_link_service_deinit(0U) == ESP_ERR_TIMEOUT);
    assert(host_freertos_live_queues() == 1U);
    host_freertos_release_binary_give();
    _deinit();
    assert(atomic_load(&fake_stop_calls) == 1U);
}

static void test_deinit_retries_partial_runtime_teardown(void)
{
    _init();
    atomic_store(&fake_deinit_result, ESP_FAIL);
    assert(device_link_service_deinit(2000U) == ESP_FAIL);
    assert(atomic_load(&fake_stop_calls) == 1U);
    assert(atomic_load(&fake_work_registered));
    assert(host_freertos_live_queues() == 1U);
    assert(device_link_service_init(&s_config) == ESP_ERR_INVALID_STATE);
    atomic_store(&fake_deinit_result, ESP_OK);
    _deinit();
    assert(atomic_load(&fake_stop_calls) == 1U);
}

static void test_bridge_drain_retains_dependencies(void)
{
    _init();
    atomic_store(&fake_bridge_stop_result, ESP_ERR_TIMEOUT);
    assert(device_link_service_deinit(2000U) == ESP_ERR_TIMEOUT);
    assert(host_freertos_live_queues() != 0U);
    assert(device_link_service_init(&s_config) == ESP_ERR_INVALID_STATE);
    atomic_store(&fake_bridge_stop_result, ESP_OK);
    _deinit();
    _init();
    _deinit();
}

static void test_revoke_error_pauses_shutdown_until_retry(void)
{
    _init();
    _bind_phone();
    atomic_store(&fake_revoke_result, ESP_FAIL);
    assert(device_link_service_revoke_binding() == ESP_OK);
    _wait_count(&fake_location_clears, 1U);
    assert(device_link_service_deinit(2000U) == ESP_FAIL);
    assert(atomic_load(&fake_revoke_pending));
    assert(atomic_load(&fake_stop_calls) == 0U);
    assert(device_link_service_init(&s_config) == ESP_ERR_INVALID_STATE);
    atomic_store(&fake_revoke_result, ESP_OK);
    atomic_store(&fake_revoke_pending, false);
    _deinit();
}

static void test_sticky_store_error_stops_drain(void)
{
    _init();
    atomic_store(&fake_cleanup_pending, true);
    atomic_store(&fake_storage_error, ESP_FAIL);
    assert(device_link_service_deinit(2000U) == ESP_FAIL);
    assert(device_link_service_deinit(0U) == ESP_FAIL);
    assert(atomic_load(&fake_stop_calls) == 0U);
    assert(host_freertos_live_queues() != 0U);
    /* Sticky failure retains the service and its queue. Join the exited
     * host thread here because service teardown cannot reach that step. */
    assert(host_freertos_wait_no_tasks(1000U));
    const TaskHandle_t worker = atomic_load(&fake_storage_worker);
    assert(worker != NULL);
    vTaskDelete(worker);
}

static void test_bound_link_status_changes(void)
{
    _init();
    assert(fake_recovery_permitted && fake_recovery_permitted());
    assert(fake_recovery_policy.authentication_timeout_ms == 30000U);
    assert(fake_recovery_policy.reconnect_cooldown_ms == 300000U);
    atomic_store(&fake_flags, BLE_LINK_STATE_FLAG_BOUND);
    fake_lifecycle_event(BLE_PORT_EVENT_CONNECT);
    for (unsigned i = 0U; i < 1000U && !_status().client_connected; ++i) vTaskDelay(1U);
    assert(_status().bound && _status().client_connected && !_status().authenticated);
    assert(!device_link_service_can_idle());
    /* Only owner wakes after CONNECT. The service must notice these transitions
     * without a poll or another connection callback. */
    atomic_store(&fake_recovery_pending, true);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_STOPPED);
    for (unsigned i = 0U; i < 1000U && !_status().recovery_pending; ++i) vTaskDelay(1U);
    assert(_status().recovery_pending && !_status().control_ready);
    atomic_store(&fake_recovery_pending, false);
    atomic_store(&fake_flags, BLE_LINK_STATE_FLAG_BOUND | BLE_LINK_STATE_FLAG_AUTHENTICATED);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_STOPPED);
    for (unsigned i = 0U; i < 1000U && !_status().authenticated; ++i) vTaskDelay(1U);
    assert(_status().authenticated && !_status().recovery_pending && !_status().control_ready);
    assert(device_link_service_can_idle());
    assert(device_link_service_is_busy());
    atomic_store(&fake_control_ready, true);
    atomic_store(&fake_activity, BLE_RUNTIME_ACTIVITY_NETWORK | BLE_RUNTIME_ACTIVITY_PLAYBACK);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_STOPPED);
    for (unsigned i = 0U; i < 1000U && !_status().activity_flags; ++i) vTaskDelay(1U);
    assert(_status().control_ready && (_status().activity_flags & BLE_RUNTIME_ACTIVITY_PLAYBACK));
    assert(!device_link_service_can_idle());
    fake_lifecycle_event(BLE_PORT_EVENT_DISCONNECT);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_FAST);
    for (unsigned i = 0U; i < 1000U && !_status().fast_reconnect; ++i) vTaskDelay(1U);
    const device_link_service_status_t fast = _status();
    assert(fast.fast_reconnect && fast.public_discovery && !fast.active && !fast.client_connected);
    assert(!fast.authenticated && !fast.control_ready && !fast.activity_flags);
    fake_lifecycle_adv_complete(BLE_ADV_MANAGER_STATE_SLOW);
    for (unsigned i = 0U; i < 1000U && _status().fast_reconnect; ++i) vTaskDelay(1U);
    assert(!_status().fast_reconnect && _status().public_discovery);
    assert(device_link_service_can_idle());
    assert(device_link_service_prepare_shutdown(1000U) == ESP_OK);
    assert(!device_link_service_can_idle());
    assert(!fake_recovery_permitted());
    _deinit();
    assert(!fake_recovery_permitted());
}

int main(void)
{
    test_bound_link_status_changes();
    test_link_event_coalesced_with_startup();
    test_bound_reconnect_blocks_standby_until_disabled();
    test_standby_releases_radio_without_changing_policy();
    test_standby_waits_for_async_advertising_stop();
    test_standby_rechecks_pairing_window_and_link();
    test_standby_timeout_and_late_resume();
    test_rejected_standby_and_wake_retry();
    test_policy_changes_during_standby();
    test_disable_during_standby_rollback_cleanup();
    test_standby_rolls_back_a_late_connection();
    test_failed_disable_write_on_wake_keeps_previous_policy();
    test_second_barrier_retains_late_disconnect_cleanup();
    test_unsynchronized_start_uses_partial_rollback();
    test_shutdown_retains_cleanup_and_latest_target();
    test_cleanup_timeout_preserves_resources_for_deinit();
    test_cleanup_timeout_recovers_without_another_request();
    test_barrier_timeout_keeps_stop_phase();
    test_revoke_retries_location_clear_without_radio();
    test_offline_revoke_after_cold_boot_disabled_skips_cancel();
    test_revoke_failure_preserves_binding_and_retry();
    test_shutdown_waits_for_revoke();
    test_delayed_adv_completion_updates_idle_service();
    test_immediate_reversals_and_idempotence();
    test_reverse_while_starting_and_stopping();
    test_failed_start_keeps_cleanup_ownership();
    test_partial_start_cleanup_preserves_retry_budget();
    test_failed_policy_rollback_retries_same_target();
    test_init_rollback_failure_retains_dependencies();
    test_same_target_retry_during_policy_rollback();
    test_window_callbacks_and_physical_status();
    test_shutdown_retires_failed_window_close();
    test_expired_close_waits_for_retry();
    test_deferred_window_expires_without_dropping_acl();
    test_deinit_limits_runtime_stop();
    test_deinit_waits_for_exit_signal_on_retry();
    test_deinit_retries_partial_runtime_teardown();
    test_bridge_drain_retains_dependencies();
    test_revoke_error_pauses_shutdown_until_retry();
    test_sticky_store_error_stops_drain();
    puts("service lifecycle and host callback interleavings pass");
    return 0;
}
