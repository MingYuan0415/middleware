#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ble_adv_manager.h"
#include "ble_bluedroid_port.h"
#include "ble_link_service.h"
#include "esp_gap_ble_api.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static int64_t s_time_us;
static unsigned s_starts;
static unsigned s_stops;
static unsigned s_reconnects;
static bool s_delay_start;
static bool s_pause_on_start;
static bool s_fail_stop;

int64_t esp_timer_get_time(void)
{
    return s_time_us;
}

void ble_bd_wake(void)
{
}

void ble_bd_reconnect_started(void)
{
    ++s_reconnects;
}

void ble_link_service_wake_owner(void)
{
}

esp_err_t ble_event_router_dispatch(const ble_port_event_t *event)
{
    assert(event->type == BLE_PORT_EVENT_ADV_STARTED || event->type == BLE_PORT_EVENT_ADV_STOPPED);
    return ESP_OK;
}

/* Synchronous callbacks give the semaphore before the wait. A missing
 * completion times out deterministically without sleeping in the test. */
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage)
{
    storage->available = true;
    return storage;
}

SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *storage)
{
    storage->available = false;
    return storage;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t timeout)
{
    assert(semaphore->available || timeout != portMAX_DELAY);
    const bool ready = semaphore->available;
    semaphore->available = false;
    return ready ? pdTRUE : pdFALSE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    assert(!semaphore->available);
    semaphore->available = true;
    return pdTRUE;
}

esp_err_t esp_ble_gap_ext_adv_set_params(uint8_t instance, const esp_ble_gap_ext_adv_params_t *params)
{
    assert(!instance && (params->interval_min == 1120 || params->interval_min == 160));
    const esp_ble_gap_cb_param_t done = {0};
    ble_bd_adv_event(ESP_GAP_BLE_EXT_ADV_SET_PARAMS_COMPLETE_EVT, &done);
    return ESP_OK;
}

esp_err_t esp_ble_gap_config_ext_adv_data_raw(uint8_t instance, uint16_t length, const uint8_t *data)
{
    assert(!instance && data && length <= 31);
    const esp_ble_gap_cb_param_t done = {0};
    ble_bd_adv_event(ESP_GAP_BLE_EXT_ADV_DATA_SET_COMPLETE_EVT, &done);
    return ESP_OK;
}

static void _start_complete(void)
{
    const esp_ble_gap_cb_param_t done = {0};
    ble_bd_adv_event(ESP_GAP_BLE_EXT_ADV_START_COMPLETE_EVT, &done);
}

esp_err_t esp_ble_gap_ext_adv_start(uint8_t num_adv, const esp_ble_gap_ext_adv_t *ext_adv)
{
    assert(num_adv == 1 && ext_adv->instance == 0);
    ++s_starts;
    if (s_pause_on_start)
    {
        assert(ble_adv_manager_set_paused(true) == ESP_OK);
    }
    if (!s_delay_start)
    {
        _start_complete();
    }
    return ESP_OK;
}

esp_err_t esp_ble_gap_ext_adv_stop(uint8_t num_adv, const uint8_t *instances)
{
    assert(num_adv == 1 && !instances[0]);
    ++s_stops;
    const esp_ble_gap_cb_param_t done = { .ext_adv_stop.status = s_fail_stop ? 1 : ESP_BT_STATUS_SUCCESS };
    ble_bd_adv_event(ESP_GAP_BLE_EXT_ADV_STOP_COMPLETE_EVT, &done);
    return ESP_OK;
}

static void _start(bool pause, bool delay)
{
    static const ble_port_ops_t ops = { .adv_start = ble_bd_adv_start, .adv_stop = ble_bd_adv_stop };
    ble_adv_lease_t lease;
    s_starts = 0;
    s_stops = 0;
    s_pause_on_start = pause;
    s_delay_start = delay;
    ble_bd_adv_init(&ops);
    assert(ble_adv_manager_acquire_lease(&lease, BLE_ADV_MANAGER_MODE_SLOW, false) == ESP_OK);
    ble_bd_adv_poll();
    assert(s_starts == 1 && !s_stops);
    assert(ble_adv_manager_get_state() == (delay ? BLE_ADV_MANAGER_STATE_STOPPING : BLE_ADV_MANAGER_STATE_SLOW));
}

static void test_pause_during_start(void)
{
    _start(true, true);
    _start_complete();
    ble_bd_adv_poll();
    assert(s_stops == 1 && ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_STOPPED);
    s_pause_on_start = false;
    s_delay_start = false;
    assert(ble_adv_manager_set_paused(false) == ESP_OK);
    ble_bd_adv_poll();
    assert(s_starts == 2 && ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
    assert(ble_adv_manager_set_paused(true) == ESP_OK);
    ble_bd_adv_poll();
    assert(s_stops == 2 && ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_STOPPED);
    ble_adv_manager_deinit();
}

static void test_stop_retry_before_restart(void)
{
    _start(false, true);
    s_fail_stop = true;
    ble_bd_adv_poll();
    assert(s_stops == 1 && ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_FAULTED);
    _start_complete();
    const uint32_t retry_ms = ble_adv_manager_get_retry_remaining_ms();
    assert(retry_ms && retry_ms != UINT32_MAX);
    ble_bd_adv_poll();
    assert(s_stops == 1 && s_starts == 1);
    s_time_us += retry_ms * 1000;
    s_fail_stop = false;
    ble_bd_adv_poll();
    assert(s_stops == 2 && s_starts == 1);
    s_delay_start = false;
    ble_bd_adv_poll();
    assert(s_starts == 2 && ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
    ble_adv_manager_deinit();
}

static void test_reconnect_cooldown_requires_start(void)
{
    _start(false, false);
    const ble_port_event_t connect = { .type = BLE_PORT_EVENT_CONNECT, .accepted = true };
    const ble_port_event_t loss = { .type = BLE_PORT_EVENT_DISCONNECT, .fast_reconnect = true };
    ble_bd_adv_connected();
    assert(ble_adv_manager_handle_event(&connect) == ESP_OK);
    ble_bd_adv_poll();
    assert(ble_adv_manager_handle_event(&loss) == ESP_OK);
    s_delay_start = true;
    ble_bd_adv_poll();
    assert(!s_reconnects && ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_STOPPING);
    s_delay_start = false;
    ble_bd_adv_poll();
    ble_bd_adv_poll();
    assert(s_reconnects == 1 && ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_FAST);
    ble_adv_manager_deinit();
}

int main(void)
{
    test_pause_during_start();
    test_stop_retry_before_restart();
    test_reconnect_cooldown_requires_start();
    return 0;
}
