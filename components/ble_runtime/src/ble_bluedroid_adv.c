#define DBG_TAG "ble_bd_adv"
#include "mt_log.h"

#include "ble_bluedroid_port.h"
#include "ble_adv_manager.h"
#include "ble_link_service.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdatomic.h>
#include <string.h>

/* The manager issues a single current command. A stop supersedes a queued
 * start, including when a connection has already ended the advertisement. */
static StaticSemaphore_t s_lock_buffer;
static StaticSemaphore_t s_done_buffer;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_done;
static ble_port_adv_config_t s_command;
static atomic_bool s_stop_required;
static int s_expected;
static esp_bt_status_t s_result;

static void _lock(void *arg)
{
    (void)arg;
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void _unlock(void *arg)
{
    (void)arg;
    xSemaphoreGive(s_lock);
}

static uint32_t _now(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void _arm(uint32_t delay, void *arg)
{
    (void)delay;
    (void)arg;
    ble_bd_wake();
}

void ble_bd_adv_init(const ble_port_ops_t *ops)
{
    static const uint8_t uuid[16] =
    {
        0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
        0x44, 0x4f, 0xf6, 0x65, 0x10, 0x8c, 0x2a, 0x8f,
    };
    static const uint8_t name[] = "MT";
    static ble_adv_manager_config_t config =
    {
        .fast_interval_ms = CONFIG_BLE_RUNTIME_ADV_FAST_INTERVAL_MS,
        .slow_interval_ms = CONFIG_BLE_RUNTIME_ADV_SLOW_INTERVAL_MS,
        .fast_window_ms = CONFIG_BLE_RUNTIME_ADV_FAST_WINDOW_MS,
        .short_name = name,
        .short_name_len = sizeof(name) - 1,
        .service_uuid = uuid,
        .now_ms = _now,
        .arm_timer = _arm,
        .lock = _lock,
        .unlock = _unlock,
    };
    if (!s_lock)
    {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buffer);
        s_done = xSemaphoreCreateBinaryStatic(&s_done_buffer);
    }
    config.ops = ops;
    s_command.generation = 0;
    s_expected = -1;
    atomic_store(&s_stop_required, false);
    ble_adv_manager_init(&config);
}

esp_err_t ble_bd_adv_start(const ble_port_adv_config_t *config)
{
    s_command = *config;
    ble_bd_wake();
    return ESP_OK;
}

esp_err_t ble_bd_adv_stop(uint32_t generation)
{
    s_command = (ble_port_adv_config_t)
    {
        .generation = generation
    };
    ble_bd_wake();
    return ESP_OK;
}

void ble_bd_adv_connected(void)
{
    atomic_store(&s_stop_required, false);
}

void ble_bd_adv_event(esp_gap_ble_cb_event_t event, const esp_ble_gap_cb_param_t *param)
{
    /* A timeout must retire the waiter and its semaphore together. A late
     * START cannot signal a STOP waiter or discharge its obligation. */
    _lock(NULL);
    if (s_expected != (int)event)
    {
        _unlock(NULL);
        return;
    }
    switch (event)
    {
    case ESP_GAP_BLE_EXT_ADV_SET_PARAMS_COMPLETE_EVT:
        s_result = param->ext_adv_set_params.status;
        break;
    case ESP_GAP_BLE_EXT_ADV_DATA_SET_COMPLETE_EVT:
        s_result = param->ext_adv_data_set.status;
        break;
    case ESP_GAP_BLE_EXT_ADV_START_COMPLETE_EVT:
        s_result = param->ext_adv_start.status;
        break;
    case ESP_GAP_BLE_EXT_ADV_STOP_COMPLETE_EVT:
        s_result = param->ext_adv_stop.status;
        if (s_result == ESP_BT_STATUS_SUCCESS)
        {
            atomic_store(&s_stop_required, false);
        }
        break;
    default:
        _unlock(NULL);
        return;
    }
    xSemaphoreGive(s_done);
    _unlock(NULL);
}

static void _expect(esp_gap_ble_cb_event_t event)
{
    _lock(NULL);
    xSemaphoreTake(s_done, 0);
    s_expected = event;
    _unlock(NULL);
}

static esp_err_t _wait(esp_err_t result)
{
    if (result == ESP_OK && xSemaphoreTake(s_done, pdMS_TO_TICKS(2000)) != pdTRUE)
    {
        result = ESP_ERR_TIMEOUT;
    }
    _lock(NULL);
    if (result == ESP_OK && s_result != ESP_BT_STATUS_SUCCESS)
    {
        LOG_W("advertising event=%d status=%d", s_expected, s_result);
        result = ESP_FAIL;
    }
    s_expected = -1;
    _unlock(NULL);
    return result;
}

static esp_err_t _start(const ble_port_adv_config_t *config)
{
    const uint32_t interval = (uint32_t)config->interval_ms * 8U / 5U;
    const esp_ble_gap_ext_adv_params_t params =
    {
        .type = ESP_BLE_GAP_SET_EXT_ADV_PROP_LEGACY_IND,
        .interval_min = interval,
        .interval_max = interval,
        .channel_map = ADV_CHNL_ALL,
        .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
        .filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
        .tx_power = 0x7f,
        .primary_phy = ESP_BLE_GAP_PRI_PHY_1M,
        .secondary_phy = ESP_BLE_GAP_PHY_1M,
    };
    /* General discoverability plus simultaneous LE and BR/EDR support on
     * both controller and host. Keep Android's legacy service UUID filter. */
    uint8_t data[31] = {2, 0x01, 0x1a, 17, 0x07};
    memcpy(data + 5, config->service_uuid, 16);
    data[21] = config->short_name_len + 1U;
    data[22] = 0x08;
    memcpy(data + 23, config->short_name, config->short_name_len);
    _expect(ESP_GAP_BLE_EXT_ADV_SET_PARAMS_COMPLETE_EVT);
    esp_err_t result = _wait(esp_ble_gap_ext_adv_set_params(0, &params));
    if (result == ESP_OK)
    {
        _expect(ESP_GAP_BLE_EXT_ADV_DATA_SET_COMPLETE_EVT);
        result = _wait(esp_ble_gap_config_ext_adv_data_raw(0, 23 + config->short_name_len, data));
    }
    if (result == ESP_OK && ble_adv_manager_start_command_current(config->generation))
    {
        const esp_ble_gap_ext_adv_t instance = {0};
        _expect(ESP_GAP_BLE_EXT_ADV_START_COMPLETE_EVT);
        /* Mark the radio before submission so that a CONNECT racing the
         * completion can clear it. Timeout leaves the physical state unknown. */
        atomic_store(&s_stop_required, true);
        result = _wait(esp_ble_gap_ext_adv_start(1, &instance));
        if (result == ESP_OK && config->fast_reconnect)
        {
            ble_bd_reconnect_started();
        }
        if (result != ESP_OK && result != ESP_ERR_TIMEOUT)
        {
            atomic_store(&s_stop_required, false);
        }
    }
    return result;
}

static esp_err_t _stop(void)
{
    if (!atomic_load(&s_stop_required))
    {
        return ESP_OK;
    }
    const uint8_t instance = 0;
    _expect(ESP_GAP_BLE_EXT_ADV_STOP_COMPLETE_EVT);
    esp_err_t result = _wait(esp_ble_gap_ext_adv_stop(1, &instance));
    return atomic_load(&s_stop_required) ? result : ESP_OK;
}

uint32_t ble_bd_adv_poll(void)
{
    if (ble_adv_manager_get_fast_window_remaining_ms() == 0)
    {
        ble_adv_manager_handle_fast_window_expired();
    }
    ble_adv_manager_poll();
    _lock(NULL);
    const ble_port_adv_config_t command = s_command;
    s_command.generation = 0;
    _unlock(NULL);
    if (command.generation)
    {
        const bool start = command.interval_ms != 0;
        const esp_err_t result = start ? _start(&command) : _stop();
        const ble_port_event_t event =
        {
            .type = start ? BLE_PORT_EVENT_ADV_STARTED : BLE_PORT_EVENT_ADV_STOPPED,
            .generation = command.generation,
            .status = result,
            .adv_start_uncertain = start && result == ESP_ERR_TIMEOUT && atomic_load(&s_stop_required),
        };
        ble_adv_manager_handle_event(&event);
        ble_event_router_dispatch(&event);
        ble_link_service_wake_owner();
    }
    const uint32_t fast = ble_adv_manager_get_fast_window_remaining_ms();
    const uint32_t retry = ble_adv_manager_get_retry_remaining_ms();
    return fast < retry ? fast : retry;
}
