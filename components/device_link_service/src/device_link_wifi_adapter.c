#include <inttypes.h>
#include <stdint.h>
#include <string.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "ble_link_service.h"
#include "connectivity_manager.h"
#include "device_link_wifi_adapter.h"

#include "event_bus.h"

#define DBG_TAG "dl_wifi"
#define DBG_LVL DBG_WARN
#include "mt_log.h"

static uint8_t s_firmware_major;
static uint8_t s_firmware_minor;
static uint8_t s_firmware_patch;

typedef struct device_link_wifi_bridge
{
    bool started;
    bool draining;
    bool status_seen;
    /* Latest snapshot facts used to reject CONNECT without a saved profile
     * before the manager ever touches the radio. */
    bool saved_profile;
    uint32_t ble_operation_id;
    connectivity_manager_operation_id_t manager_operation_id;
    device_link_v1_operation_t operation;
    uint64_t last_status_generation;
    bool terminal_pending;
    bool terminal_completing;
    bool terminal_warning_logged;
    uint8_t terminal_retry_count;
    TickType_t terminal_retry_not_before;
    uint64_t terminal_generation;
    uint64_t completed_terminal_generation;
    uint32_t terminal_ble_operation_id;
    connectivity_manager_operation_id_t terminal_manager_operation_id;
    device_link_v1_operation_t terminal_operation;
    device_link_v1_wifi_failure_t terminal_failure;
    device_link_v1_snapshot_t terminal_snapshot;
    device_link_v1_network_t terminal_networks[DEVICE_LINK_V1_MAX_SCAN_NETWORKS];
    uint8_t terminal_count;
    uint64_t last_scan_generation;
    event_bus_sub_handle_t subscription;
} device_link_wifi_bridge_t;

static device_link_wifi_bridge_t s_bridge;
static SemaphoreHandle_t s_bridge_lock;
static StaticSemaphore_t s_bridge_lock_control;

static void _device_link_wifi_lock(void)
{
    if (s_bridge_lock != NULL)
    {
        (void)xSemaphoreTakeRecursive(s_bridge_lock, portMAX_DELAY);
    }
}

static void _device_link_wifi_unlock(void)
{
    if (s_bridge_lock != NULL)
    {
        (void)xSemaphoreGiveRecursive(s_bridge_lock);
    }
}

static device_link_v1_wifi_failure_t _device_link_wifi_map_failure(
    connectivity_manager_failure_t failure)
{
    switch (failure)
    {
    case CONNECTIVITY_MANAGER_FAILURE_NONE:
        return DEVICE_LINK_V1_WIFI_FAILURE_NONE;
    case CONNECTIVITY_MANAGER_FAILURE_AUTHENTICATION:
        return DEVICE_LINK_V1_WIFI_FAILURE_AUTHENTICATION;
    case CONNECTIVITY_MANAGER_FAILURE_AP_NOT_FOUND:
        return DEVICE_LINK_V1_WIFI_FAILURE_AP_NOT_FOUND;
    case CONNECTIVITY_MANAGER_FAILURE_ASSOCIATION_TIMEOUT:
    case CONNECTIVITY_MANAGER_FAILURE_DHCP_TIMEOUT:
        return DEVICE_LINK_V1_WIFI_FAILURE_TIMEOUT;
    case CONNECTIVITY_MANAGER_FAILURE_LINK_LOST:
        return DEVICE_LINK_V1_WIFI_FAILURE_LINK_LOST;
    case CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE:
        return DEVICE_LINK_V1_WIFI_FAILURE_RADIO;
    case CONNECTIVITY_MANAGER_FAILURE_STORAGE:
        return DEVICE_LINK_V1_WIFI_FAILURE_STORAGE;
    case CONNECTIVITY_MANAGER_FAILURE_INTERNAL:
    default:
        return DEVICE_LINK_V1_WIFI_FAILURE_INTERNAL;
    }
}

static void _device_link_wifi_map_snapshot(
    const connectivity_manager_status_snapshot_t *status,
    device_link_v1_snapshot_t *out)
{
    memset(out, 0, sizeof(*out));
    out->generation = status->generation;
    /* A deferred or intentionally stopped driver can still accept commands. */
    if (!status->available || status->failure == CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE ||
            (!status->radio_available && status->state != CONNECTIVITY_MANAGER_STATE_IDLE))
    {
        out->state = DEVICE_LINK_V1_WIFI_UNAVAILABLE;
        out->failure = DEVICE_LINK_V1_WIFI_FAILURE_RADIO;
    }
    else if (status->state == CONNECTIVITY_MANAGER_STATE_SCANNING)
    {
        out->state = DEVICE_LINK_V1_WIFI_SCANNING;
        out->failure = DEVICE_LINK_V1_WIFI_FAILURE_NONE;
    }
    else if (status->state == CONNECTIVITY_MANAGER_STATE_CONNECTING ||
             status->state == CONNECTIVITY_MANAGER_STATE_WAITING_IP ||
             status->state == CONNECTIVITY_MANAGER_STATE_RETRY_WAIT)
    {
        out->state = DEVICE_LINK_V1_WIFI_CONNECTING;
        out->failure = DEVICE_LINK_V1_WIFI_FAILURE_NONE;
    }
    else if (status->state == CONNECTIVITY_MANAGER_STATE_IP_READY)
    {
        out->state = DEVICE_LINK_V1_WIFI_CONNECTED;
        out->failure = DEVICE_LINK_V1_WIFI_FAILURE_NONE;
    }
    else if (status->failure != CONNECTIVITY_MANAGER_FAILURE_NONE &&
             status->failure != CONNECTIVITY_MANAGER_FAILURE_RADIO_UNAVAILABLE)
    {
        out->state = DEVICE_LINK_V1_WIFI_ERROR;
        out->failure = _device_link_wifi_map_failure(status->failure);
    }
    else
    {
        out->state = DEVICE_LINK_V1_WIFI_IDLE;
        out->failure = DEVICE_LINK_V1_WIFI_FAILURE_NONE;
    }
    if (status->saved_profile)
    {
        size_t length = strnlen(status->ssid, DEVICE_LINK_V1_MAX_SSID_BYTES);

        memcpy(out->profile_ssid, status->ssid, length);
        out->profile_ssid_length = (uint8_t)length;
    }
    if (!device_link_v1_snapshot_valid(out) &&
            (out->state == DEVICE_LINK_V1_WIFI_CONNECTING ||
             out->state == DEVICE_LINK_V1_WIFI_CONNECTED))
    {
        /* A connected snapshot without a profile cannot satisfy the wire
         * contract. Treat it as a classified internal error, not a CONNECTED
         * state that every terminal completion rejects. */
        out->state = DEVICE_LINK_V1_WIFI_ERROR;
        out->failure = DEVICE_LINK_V1_WIFI_FAILURE_INTERNAL;
    }
}

static device_link_v1_wifi_security_t _device_link_wifi_security(
    connectivity_manager_security_t security)
{
    if (security == CONNECTIVITY_MANAGER_SECURITY_OPEN)
    {
        return DEVICE_LINK_V1_WIFI_OPEN;
    }
    if (security == CONNECTIVITY_MANAGER_SECURITY_PERSONAL)
    {
        return DEVICE_LINK_V1_WIFI_PERSONAL;
    }
    return (device_link_v1_wifi_security_t)0;
}

static void _device_link_wifi_drop_terminal_locked(uint32_t ble_operation_id)
{
    s_bridge.terminal_pending = false;
    s_bridge.terminal_completing = false;
    s_bridge.terminal_warning_logged = false;
    s_bridge.terminal_retry_count = 0U;
    s_bridge.terminal_retry_not_before = 0U;
    s_bridge.terminal_ble_operation_id = 0U;
    s_bridge.terminal_manager_operation_id = 0U;
    s_bridge.terminal_count = 0U;
    if (s_bridge.ble_operation_id == ble_operation_id)
    {
        s_bridge.ble_operation_id = 0U;
        s_bridge.manager_operation_id = 0U;
    }
}

static void _device_link_wifi_try_complete_terminal(void)
{
    device_link_v1_snapshot_t snapshot;
    uint32_t ble_operation_id;
    uint64_t generation;
    device_link_v1_wifi_failure_t failure;
    device_link_v1_network_t networks[DEVICE_LINK_V1_MAX_SCAN_NETWORKS];
    uint8_t count;

    _device_link_wifi_lock();
    if (!s_bridge.started || !s_bridge.terminal_pending || s_bridge.terminal_completing ||
            s_bridge.terminal_ble_operation_id == 0U ||
            (s_bridge.terminal_retry_not_before != 0U &&
             (int32_t)(xTaskGetTickCount() -
                       s_bridge.terminal_retry_not_before) < 0))
    {
        _device_link_wifi_unlock();
        return;
    }
    s_bridge.terminal_completing = true;
    snapshot = s_bridge.terminal_snapshot;
    ble_operation_id = s_bridge.terminal_ble_operation_id;
    generation = s_bridge.terminal_generation;
    failure = s_bridge.terminal_failure;
    count = s_bridge.terminal_count;
    if (count > 0U)
    {
        memcpy(networks, s_bridge.terminal_networks, (size_t)count * sizeof(networks[0]));
    }
    _device_link_wifi_unlock();

    const esp_err_t result = ble_link_service_complete_operation(
                                 ble_operation_id, failure, networks, count, &snapshot);

    if (result != ESP_OK)
    {
        bool log_warning = false;

        _device_link_wifi_lock();
        if (s_bridge.terminal_pending &&
                s_bridge.terminal_ble_operation_id == ble_operation_id &&
                s_bridge.terminal_generation == generation)
        {
            if (result == ESP_ERR_NOT_FOUND)
            {
                _device_link_wifi_drop_terminal_locked(ble_operation_id);
            }
            else
            {
                s_bridge.terminal_completing = false;
                if (s_bridge.terminal_retry_count < UINT8_MAX)
                {
                    ++s_bridge.terminal_retry_count;
                }
                if (s_bridge.terminal_retry_count >= 4U)
                {
                    s_bridge.terminal_retry_not_before = xTaskGetTickCount() +
                                                         pdMS_TO_TICKS(1000U);
                }
                if (!s_bridge.terminal_warning_logged)
                {
                    s_bridge.terminal_warning_logged = true;
                    log_warning = true;
                }
            }
        }
        _device_link_wifi_unlock();
        if (log_warning)
        {
            LOG_W("terminal completion retry op=%u generation=%" PRIu64
                  " result=%d", ble_operation_id, generation, result);
            ble_link_service_wake_owner();
        }
        return;
    }

    _device_link_wifi_lock();
    if (s_bridge.terminal_pending &&
            s_bridge.terminal_ble_operation_id == ble_operation_id &&
            s_bridge.terminal_generation == generation)
    {
        s_bridge.completed_terminal_generation = generation;
        _device_link_wifi_drop_terminal_locked(ble_operation_id);
    }
    _device_link_wifi_unlock();
}

static void _device_link_wifi_retain_terminal_locked(
    const device_link_v1_snapshot_t *snapshot, device_link_v1_wifi_failure_t failure,
    const device_link_v1_network_t *networks, uint8_t count)
{
    s_bridge.terminal_pending = true;
    s_bridge.terminal_completing = false;
    s_bridge.terminal_warning_logged = false;
    s_bridge.terminal_retry_count = 0U;
    s_bridge.terminal_retry_not_before = 0U;
    s_bridge.terminal_generation = snapshot->generation;
    s_bridge.terminal_ble_operation_id = s_bridge.ble_operation_id;
    s_bridge.terminal_manager_operation_id = s_bridge.manager_operation_id;
    s_bridge.terminal_operation = s_bridge.operation;
    s_bridge.terminal_failure = failure;
    s_bridge.terminal_snapshot = *snapshot;
    s_bridge.terminal_count = count;
    if (count > 0U)
    {
        memcpy(s_bridge.terminal_networks, networks, (size_t)count * sizeof(networks[0]));
    }
}

static void _device_link_wifi_on_status(
    const connectivity_manager_status_snapshot_t *status)
{
    device_link_v1_snapshot_t snapshot;

    _device_link_wifi_lock();
    /* A queued terminal can arrive after a newer ordinary status. Order the
       live snapshot by generation and the completion by its operation ID. */
    const bool newer = !s_bridge.status_seen || status->generation > s_bridge.last_status_generation;
    if (newer)
    {
        s_bridge.status_seen = true;
        s_bridge.saved_profile = status->saved_profile;
        s_bridge.last_status_generation = status->generation;
    }
    _device_link_wifi_unlock();
    _device_link_wifi_map_snapshot(status, &snapshot);
    if (newer)
    {
        ble_link_service_observe_snapshot(&snapshot);
    }
    if (!status->operation_complete)
    {
        _device_link_wifi_try_complete_terminal();
        return;
    }
    device_link_v1_wifi_failure_t failure =
        _device_link_wifi_map_failure(status->failure);

    _device_link_wifi_lock();
    if (s_bridge.terminal_pending || status->operation_id != s_bridge.manager_operation_id ||
            s_bridge.ble_operation_id == 0U ||
            s_bridge.operation == DEVICE_LINK_V1_OPERATION_SCAN)
    {
        _device_link_wifi_unlock();
        _device_link_wifi_try_complete_terminal();
        return;
    }
    const device_link_v1_operation_t operation = s_bridge.operation;

    if (status->operation_canceled || status->last_error == ESP_ERR_NOT_FINISHED ||
            status->last_error == ESP_ERR_TIMEOUT)
    {
        failure = DEVICE_LINK_V1_WIFI_FAILURE_TIMEOUT;
    }
    else if (!device_link_v1_failure_allowed(operation, failure) ||
             (status->last_error != ESP_OK && failure == DEVICE_LINK_V1_WIFI_FAILURE_NONE))
    {
        failure = DEVICE_LINK_V1_WIFI_FAILURE_INTERNAL;
    }
    _device_link_wifi_retain_terminal_locked(&snapshot, failure, NULL, 0U);
    _device_link_wifi_unlock();
    _device_link_wifi_try_complete_terminal();
}

static void _device_link_wifi_on_scan(
    const connectivity_manager_scan_snapshot_t *scan)
{
    device_link_v1_scan_source_t source[CONNECTIVITY_MANAGER_MAX_SCAN_RECORDS];
    device_link_v1_network_t networks[DEVICE_LINK_V1_MAX_SCAN_NETWORKS];
    connectivity_manager_status_snapshot_t status;
    device_link_v1_snapshot_t snapshot;
    uint8_t count = 0U;

    uint32_t ble_operation_id;
    connectivity_manager_operation_id_t manager_operation_id;
    device_link_v1_wifi_failure_t failure;

    _device_link_wifi_lock();
    if (scan->generation <= s_bridge.last_scan_generation ||
            s_bridge.terminal_pending ||
            s_bridge.operation != DEVICE_LINK_V1_OPERATION_SCAN ||
            scan->operation_id != s_bridge.manager_operation_id ||
            s_bridge.ble_operation_id == 0U)
    {
        _device_link_wifi_unlock();
        _device_link_wifi_try_complete_terminal();
        return;
    }
    if (scan->running)
    {
        _device_link_wifi_unlock();
        return;
    }
    ble_operation_id = s_bridge.ble_operation_id;
    manager_operation_id = s_bridge.manager_operation_id;
    _device_link_wifi_unlock();
    memset(source, 0, sizeof(source));
    for (uint8_t i = 0U; i < scan->record_count &&
            i < CONNECTIVITY_MANAGER_MAX_SCAN_RECORDS; ++i)
    {
        const size_t ssid_length = strnlen(scan->records[i].ssid,
                                           DEVICE_LINK_V1_MAX_SSID_BYTES);

        memcpy(source[i].ssid, scan->records[i].ssid, ssid_length);
        source[i].ssid_length = (uint8_t)ssid_length;
        source[i].security = _device_link_wifi_security(
                                 scan->records[i].security);
        source[i].rssi_dbm = scan->records[i].rssi;
    }
    const uint8_t source_count = scan->record_count <
                                 CONNECTIVITY_MANAGER_MAX_SCAN_RECORDS ?
                                 scan->record_count :
                                 CONNECTIVITY_MANAGER_MAX_SCAN_RECORDS;
    count = device_link_v1_filter_scan_networks(
                source, source_count, networks,
                DEVICE_LINK_V1_MAX_SCAN_NETWORKS);
    memset(&status, 0, sizeof(status));
    (void)connectivity_manager_get_status(&status);
    _device_link_wifi_map_snapshot(&status, &snapshot);
    /* Scan and status publications share the manager's generation counter. */
    snapshot.generation = scan->generation;
    if (scan->operation_canceled ||
            scan->last_error == ESP_ERR_NOT_FINISHED ||
            scan->last_error == ESP_ERR_TIMEOUT)
    {
        failure = DEVICE_LINK_V1_WIFI_FAILURE_TIMEOUT;
        count = 0U;
    }
    else if (scan->last_error != ESP_OK)
    {
        failure = scan->last_error == ESP_ERR_NO_MEM || scan->last_error == ESP_ERR_INVALID_ARG ?
                  DEVICE_LINK_V1_WIFI_FAILURE_INTERNAL : DEVICE_LINK_V1_WIFI_FAILURE_RADIO;
        count = 0U;
    }
    else
    {
        failure = DEVICE_LINK_V1_WIFI_FAILURE_NONE;
    }
    _device_link_wifi_lock();
    if (s_bridge.ble_operation_id == ble_operation_id &&
            s_bridge.manager_operation_id == manager_operation_id &&
            s_bridge.operation == DEVICE_LINK_V1_OPERATION_SCAN &&
            !s_bridge.terminal_pending)
    {
        _device_link_wifi_retain_terminal_locked(&snapshot, failure, networks, count);
        s_bridge.last_scan_generation = scan->generation;
    }
    _device_link_wifi_unlock();
    _device_link_wifi_try_complete_terminal();
}

static void _device_link_wifi_event(
    event_bus_msg_id_t message_id, uint32_t subtype,
    const void *payload, size_t payload_size, void *user_data)
{
    (void)user_data;
    if (message_id != CONNECTIVITY_MANAGER_MSG || payload == NULL)
    {
        return;
    }
    if (subtype == CONNECTIVITY_MANAGER_MSG_SUB_TYPE_STATUS_SNAPSHOT &&
            payload_size == sizeof(connectivity_manager_status_snapshot_t))
    {
        _device_link_wifi_on_status(payload);
    }
    else if (subtype == CONNECTIVITY_MANAGER_MSG_SUB_TYPE_SCAN_SNAPSHOT &&
             payload_size == sizeof(connectivity_manager_scan_snapshot_t))
    {
        _device_link_wifi_on_scan(payload);
    }
}

void device_link_wifi_adapter_set_firmware(uint8_t major, uint8_t minor,
        uint8_t patch)
{
    s_firmware_major = major;
    s_firmware_minor = minor;
    s_firmware_patch = patch;
}

void device_link_wifi_adapter_fill_info(device_link_v1_info_t *info, void *arg)
{
    (void)arg;
    if (info == NULL)
    {
        return;
    }
    info->firmware_major = s_firmware_major;
    info->firmware_minor = s_firmware_minor;
    info->firmware_patch = s_firmware_patch;
}

device_link_v1_status_t device_link_wifi_adapter_submit(
    device_link_v1_operation_t operation,
    const device_link_v1_credentials_t *credentials,
    uint32_t operation_id, void *arg)
{
    connectivity_manager_operation_id_t manager_id = 0U;
    esp_err_t result = ESP_ERR_INVALID_ARG;

    (void)arg;
    /* Manager request APIs only copy/enqueue; publisher callbacks run on
     * another task and must observe the mapping installed below. */
    _device_link_wifi_lock();
    switch (operation)
    {
    case DEVICE_LINK_V1_OPERATION_SCAN:
        result = connectivity_manager_request_scan(&manager_id);
        break;
    case DEVICE_LINK_V1_OPERATION_SET_CREDENTIALS:
        if (credentials == NULL)
        {
            _device_link_wifi_unlock();
            return DEVICE_LINK_V1_STATUS_INVALID_ARGUMENT;
        }
        {
            const connectivity_manager_credentials_t saved =
            {
                .ssid = (const char *)credentials->ssid,
                .ssid_length = credentials->ssid_length,
                .password = (const char *)credentials->password,
                .password_length = credentials->password_length,
                .security = credentials->security == DEVICE_LINK_V1_WIFI_OPEN ?
                CONNECTIVITY_MANAGER_SECURITY_OPEN :
                CONNECTIVITY_MANAGER_SECURITY_PERSONAL,
            };

            result = connectivity_manager_request_save_profile(&saved,
                &manager_id);
        }
        break;
    case DEVICE_LINK_V1_OPERATION_CONNECT:
        /* CONNECT means "connect the saved network": without a profile the
         * contract allows NOT_FOUND, and the manager's cycle must not be
         * started just to power the radio. Before the first snapshot the
         * caller is told to retry instead of guessing. */
        if (!s_bridge.status_seen)
        {
            _device_link_wifi_unlock();
            return DEVICE_LINK_V1_STATUS_BUSY;
        }
        if (!s_bridge.saved_profile)
        {
            _device_link_wifi_unlock();
            return DEVICE_LINK_V1_STATUS_NOT_FOUND;
        }
        result = connectivity_manager_request_wifi_enable(&manager_id);
        break;
    case DEVICE_LINK_V1_OPERATION_DISCONNECT:
        result = connectivity_manager_request_wifi_disable(&manager_id);
        break;
    case DEVICE_LINK_V1_OPERATION_FORGET:
        result = connectivity_manager_request_forget(&manager_id);
        break;
    default:
        _device_link_wifi_unlock();
        return DEVICE_LINK_V1_STATUS_INVALID_ARGUMENT;
    }
    if (result != ESP_OK)
    {
        _device_link_wifi_unlock();
        LOG_W("manager rejected op=%u id=%u err=%d", (unsigned)operation, (unsigned)operation_id, (int)result);
        return result == ESP_ERR_NO_MEM ? DEVICE_LINK_V1_STATUS_BUSY : DEVICE_LINK_V1_STATUS_INTERNAL;
    }
    s_bridge.terminal_pending = false;
    s_bridge.terminal_completing = false;
    s_bridge.terminal_warning_logged = false;
    s_bridge.terminal_ble_operation_id = 0U;
    s_bridge.terminal_manager_operation_id = 0U;
    s_bridge.ble_operation_id = operation_id;
    s_bridge.manager_operation_id = manager_id;
    s_bridge.operation = operation;
    _device_link_wifi_unlock();
    return DEVICE_LINK_V1_STATUS_ACCEPTED;
}

esp_err_t device_link_wifi_adapter_bridge_start(void)
{
    static const ble_link_v1_owner_ops_t ops =
    {
        .fill_info = device_link_wifi_adapter_fill_info,
        .submit_operation = device_link_wifi_adapter_submit,
    };

    if (s_bridge.started)
    {
        return s_bridge.draining ? ESP_ERR_INVALID_STATE : ESP_OK;
    }
    if (s_bridge_lock == NULL)
    {
        s_bridge_lock = xSemaphoreCreateRecursiveMutexStatic(
                            &s_bridge_lock_control);
        if (s_bridge_lock == NULL)
        {
            return ESP_ERR_NO_MEM;
        }
    }
    const esp_err_t result = event_bus_subscribe(
                                 CONNECTIVITY_MANAGER_MSG, EVENT_BUS_SUB_TYPE_ANY,
                                 _device_link_wifi_event, NULL, EVENT_BUS_DISPATCH_PUBLISHER,
                                 &s_bridge.subscription);

    if (result != ESP_OK)
    {
        return result;
    }
    ble_link_service_set_v1_ops(&ops, NULL);
    _device_link_wifi_lock();
    s_bridge.started = true;
    const bool recovering = s_bridge.ble_operation_id != 0U && !s_bridge.terminal_pending;
    const bool recover_scan = recovering && s_bridge.operation == DEVICE_LINK_V1_OPERATION_SCAN;
    _device_link_wifi_unlock();
    connectivity_manager_status_snapshot_t status = {0};
    if (connectivity_manager_get_status(&status) == ESP_OK)
    {
        _device_link_wifi_on_status(&status);
    }
    if (recover_scan)
    {
        connectivity_manager_scan_snapshot_t scan;
        if (connectivity_manager_get_scan_snapshot(&scan) == ESP_OK)
        {
            _device_link_wifi_on_scan(&scan);
        }
    }
    if (recovering && !connectivity_manager_is_available())
    {
        device_link_v1_snapshot_t snapshot;
        _device_link_wifi_map_snapshot(&status, &snapshot);
        _device_link_wifi_lock();
        if (s_bridge.ble_operation_id != 0U && !s_bridge.terminal_pending)
        {
            _device_link_wifi_retain_terminal_locked(
                &snapshot, DEVICE_LINK_V1_WIFI_FAILURE_INTERNAL, NULL, 0U);
        }
        _device_link_wifi_unlock();
    }
    _device_link_wifi_try_complete_terminal();
    return ESP_OK;
}

esp_err_t device_link_wifi_adapter_bridge_stop(uint32_t timeout_ms)
{
    if (!s_bridge.started)
    {
        return ESP_OK;
    }
    s_bridge.draining = true;
    const esp_err_t unsubscribe_result =
        event_bus_unsubscribe_sync(s_bridge.subscription, timeout_ms);
    if (unsubscribe_result != ESP_OK &&
            unsubscribe_result != ESP_ERR_NOT_FOUND)
    {
        /* Keep the bridge and handle intact: a late publisher callback must
         * still see a live bridge, and a later stop can retry the unsubscribe. */
        LOG_W("wifi bridge unsubscribe deferred: %d",
              (int)unsubscribe_result);
        return unsubscribe_result;
    }
    ble_link_service_set_v1_ops(NULL, NULL);
    _device_link_wifi_lock();
    s_bridge.started = false;
    s_bridge.draining = false;
    s_bridge.subscription = EVENT_BUS_SUB_HANDLE_INVALID;
    s_bridge.status_seen = false;
    s_bridge.saved_profile = false;
    s_bridge.last_status_generation = 0U;
    s_bridge.last_scan_generation = 0U;
    s_bridge.terminal_retry_not_before = 0U;
    _device_link_wifi_unlock();
    return ESP_OK;
}

uint32_t device_link_wifi_adapter_next_wait_ms(void)
{
    uint32_t wait_ms = UINT32_MAX;
    _device_link_wifi_lock();
    if (s_bridge.started && s_bridge.terminal_pending &&
            !s_bridge.terminal_completing)
    {
        if (s_bridge.terminal_retry_not_before == 0U)
        {
            wait_ms = 1000U;
        }
        else
        {
            const TickType_t now = xTaskGetTickCount();
            const TickType_t deadline = s_bridge.terminal_retry_not_before;
            const TickType_t remaining = (int32_t)(deadline - now) > 0 ?
                                         deadline - now : 0U;
            wait_ms = remaining == 0U ? 1U :
                      (uint32_t)remaining * portTICK_PERIOD_MS;
        }
    }
    _device_link_wifi_unlock();
    return wait_ms;
}

void device_link_wifi_adapter_tick(void)
{
    _device_link_wifi_try_complete_terminal();
}
