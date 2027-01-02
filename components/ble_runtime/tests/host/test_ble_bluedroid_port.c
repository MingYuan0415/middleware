#include <assert.h>
#include <stdatomic.h>
#include <string.h>

#include "ble_adv_manager.h"
#include "ble_bluedroid_port.h"
#include "ble_gap_manager.h"
#include "ble_gatt_registry.h"
#include "ble_link_gatt.h"
#include "ble_link_session.h"
#include "ble_runtime.h"
#include "ble_stream.h"
#include "bt_headset_host.h"
#include "bt_headset_service.h"
#include "esp_gatt_common_api.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include "mt_log.h"
#include "nv_storage.h"

#define CONN 7U
#define INTERFACE 1U
#define NETWORK 0x23U
#define WAIT_UNTIL(condition)                                       \
    do                                                              \
    {                                                               \
        const TickType_t started = xTaskGetTickCount();             \
        while (!(condition))                                        \
        {                                                           \
            assert(xTaskGetTickCount() - started < 2000U);          \
            vTaskDelay(1);                                          \
        }                                                           \
    } while (0)

static const struct gatts_connect_evt_param s_connect = { .conn_id = CONN, .remote_bda = { 1 } };
static StaticTask_t s_worker;
static StaticTask_t s_sessions[2];
static unsigned s_session_count;
static atomic_uint s_sends[2];
static esp_gatts_cb_t s_gatt;
static esp_gatts_attr_db_t s_table[1 + 3 * BLE_GATT_REGISTRY_MAX_CHARACTERISTICS];
static uint16_t s_count;
static uint8_t s_service;
static uint32_t s_subscriptions;
static bool s_store_error;
static esp_err_t s_response_result;
static esp_gatt_status_t s_status;
static unsigned s_responses;
static unsigned s_cccd;
static atomic_llong s_now;
static atomic_uint s_disconnects;
static atomic_uint s_notifications;
static atomic_uint s_cleanups;
static atomic_int s_disconnect_result;
static atomic_int s_conn_params_result = ESP_OK;
static atomic_uint s_conn_queries;
static unsigned s_service_changes;
static esp_err_t s_service_change_result;
static void (*s_gap)(esp_gap_ble_cb_event_t, esp_ble_gap_cb_param_t *);

int64_t esp_timer_get_time(void)
{
    return s_now;
}

static void _advance(uint32_t ms)
{
    ble_bd_lock();
    s_now += ms * 1000LL;
    ble_bd_unlock();
    ble_bd_wake();
}

void stream_test_log(const char *format, ...)
{
    (void)format;
}

BaseType_t xTaskCreatePinnedToCore(void (*entry)(void *), const char *name, uint32_t depth,
                                   void *arg, UBaseType_t priority, TaskHandle_t *task, BaseType_t core)
{
    assert(!task);
    StaticTask_t *worker = &s_worker;
    if (strcmp(name, "bt_link"))
    {
        assert(!strcmp(name, "stream_session") && s_session_count < 2);
        worker = &s_sessions[s_session_count++];
    }
    return xTaskCreateStaticPinnedToCore(entry, name, depth, arg, priority, NULL, worker, core) != NULL;
}

esp_err_t esp_ble_gap_register_callback(void (*cb)(esp_gap_ble_cb_event_t, esp_ble_gap_cb_param_t *))
{
    s_gap = cb;
    return ESP_OK;
}

static esp_err_t _complete(esp_gap_ble_cb_event_t event)
{
    esp_ble_gap_cb_param_t done = {0};
    s_gap(event, &done);
    return ESP_OK;
}

esp_err_t esp_ble_gap_ext_adv_set_params(uint8_t instance, const esp_ble_gap_ext_adv_params_t *params)
{
    assert(!instance && params);
    return _complete(ESP_GAP_BLE_EXT_ADV_SET_PARAMS_COMPLETE_EVT);
}

esp_err_t esp_ble_gap_config_ext_adv_data_raw(uint8_t instance, uint16_t length, const uint8_t *data)
{
    assert(!instance && length && data);
    return _complete(ESP_GAP_BLE_EXT_ADV_DATA_SET_COMPLETE_EVT);
}

esp_err_t esp_ble_gap_ext_adv_start(uint8_t count, const esp_ble_gap_ext_adv_t *instances)
{
    assert(count == 1 && !instances->instance);
    return _complete(ESP_GAP_BLE_EXT_ADV_START_COMPLETE_EVT);
}

esp_err_t esp_ble_gap_ext_adv_stop(uint8_t count, const uint8_t *instances)
{
    assert(count == 1 && !*instances);
    return _complete(ESP_GAP_BLE_EXT_ADV_STOP_COMPLETE_EVT);
}

esp_err_t esp_ble_gap_disconnect(esp_bd_addr_t address)
{
    assert(ble_bd_store_matches(address));
    const esp_err_t result = s_disconnect_result;
    ++s_disconnects;
    return result;
}

esp_err_t esp_ble_get_current_conn_params(esp_bd_addr_t address, esp_gap_conn_params_t *params)
{
    assert(ble_bd_store_matches(address) && params);
    const esp_err_t result = s_conn_params_result;
    ++s_conn_queries;
    return result;
}

esp_err_t esp_ble_gap_set_device_name(const char *name)
{
    return name ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_gap_set_security_param(esp_ble_sm_param_t type, void *value, uint8_t length)
{
    return type && value && length ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_gap_security_rsp(esp_bd_addr_t address, bool accept)
{
    return address && accept ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_gap_set_pkt_data_len(esp_bd_addr_t address, uint16_t length)
{
    return address && length == BLE_STREAM_LINK_OCTETS ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_confirm_reply(esp_bd_addr_t address, bool accept)
{
    return address && accept ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_passkey_reply(esp_bd_addr_t address, bool accept, uint32_t passkey)
{
    return address && !accept && !passkey ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_set_encryption(esp_bd_addr_t address, esp_ble_sec_act_t action)
{
    return address && action == ESP_BLE_SEC_ENCRYPT_MITM ? ESP_OK : ESP_FAIL;
}

bool ble_bd_store_matches(const uint8_t address[6])
{
    return !memcmp(address, s_connect.remote_bda, ESP_BD_ADDR_LEN);
}

esp_err_t ble_bd_store_init(void)
{
    ble_stream_binding_commit(false);
    return ESP_OK;
}

esp_err_t ble_bd_store_verify(const esp_ble_auth_cmpl_t *auth, bool fresh)
{
    return !fresh && ble_bd_store_matches(auth->bd_addr) ? ESP_OK : ESP_FAIL;
}

esp_err_t ble_bd_store_cleanup(void)
{
    ++s_cleanups;
    return ESP_OK;
}

void ble_bd_store_removed(const esp_ble_gap_cb_param_t *param)
{
    (void)param;
}

bool ble_bd_store_bound(void)
{
    return true;
}
bool ble_bd_repair_needed(void)
{
    return false;
}
esp_err_t ble_bd_store_clear(void)
{
    return ESP_FAIL;
}
esp_err_t ble_bd_store_reset(void)
{
    return ESP_FAIL;
}
bool bt_headset_is_busy(void)
{
    return false;
}
esp_err_t bt_headset_host_start(void)
{
    return ESP_OK;
}
esp_err_t bt_headset_host_stop(void)
{
    return ESP_OK;
}
esp_err_t bt_headset_host_reset(void)
{
    return ESP_FAIL;
}

uint32_t ble_bd_store_subscriptions(void)
{
    return s_subscriptions;
}

esp_err_t ble_bd_store_subscribe(uint32_t flags)
{
    if (s_store_error)
    {
        return ESP_FAIL;
    }
    s_subscriptions = flags;
    return ESP_OK;
}

esp_err_t esp_ble_gatt_set_local_mtu(uint16_t mtu)
{
    return mtu == BLE_LINK_GATT_ATT_MTU_MAX ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ble_gatts_register_callback(esp_gatts_cb_t callback)
{
    s_gatt = callback;
    return ESP_OK;
}

esp_err_t esp_ble_gatts_create_attr_tab(const esp_gatts_attr_db_t *table, esp_gatt_if_t interface,
                                        uint16_t count, uint8_t index)
{
    assert(interface == INTERFACE && !s_count && count <= sizeof(s_table) / sizeof(*s_table));
    /* IDF copies descriptors on submit, then reads their pointers on BTC. */
    memcpy(s_table, table, count * sizeof(*s_table));
    s_count = count;
    s_service = index;
    return ESP_OK;
}

esp_err_t esp_ble_gatts_app_register(uint16_t app)
{
    assert(!app);
    esp_ble_gatts_cb_param_t param = {0};
    s_gatt(ESP_GATTS_REG_EVT, INTERFACE, &param);
    while (s_count)
    {
        uint16_t handles[1 + 3 * BLE_GATT_REGISTRY_MAX_CHARACTERISTICS];
        for (unsigned i = 0; i < s_count; ++i)
        {
            const esp_attr_desc_t *attr = &s_table[i].att_desc;
            handles[i] = 100 + s_service * 10 + i;
            if (attr->uuid_length == ESP_UUID_LEN_128)
            {
                handles[i] = attr->uuid_p[12];
                const uint8_t properties = *s_table[i - 1].att_desc.value;
                assert(properties);
                if (handles[i] == NETWORK)
                {
                    assert(properties & ESP_GATT_CHAR_PROP_BIT_NOTIFY);
                }
            }
            else if (*(uint16_t *)attr->uuid_p == ESP_GATT_UUID_CHAR_CLIENT_CONFIG)
            {
                handles[i] = handles[i - 1] + 1;
            }
        }
        param.add_attr_tab = (struct gatts_add_attr_tab_evt_param)
        {
            .handles = handles, .num_handle = s_count, .svc_inst_id = s_service,
        };
        s_count = 0;
        s_gatt(ESP_GATTS_CREAT_ATTR_TAB_EVT, INTERFACE, &param);
    }
    return ESP_OK;
}

esp_err_t esp_ble_gatts_start_service(uint16_t handle)
{
    assert(handle);
    esp_ble_gatts_cb_param_t param = {0};
    s_gatt(ESP_GATTS_START_EVT, INTERFACE, &param);
    return ESP_OK;
}

esp_err_t esp_ble_gatts_send_indicate(esp_gatt_if_t interface, uint16_t conn, uint16_t attr,
                                      uint16_t length, uint8_t *bytes, bool confirm)
{
    assert(interface == INTERFACE && conn == CONN && bytes && length);
    if (!confirm)
    {
        assert(attr == NETWORK && length == 27);
        ++s_notifications;
    }
    return ESP_OK;
}

esp_err_t esp_ble_gatts_send_service_change_indication(esp_gatt_if_t gatts_if, esp_bd_addr_t remote_bda)
{
    assert(gatts_if == INTERFACE && ble_bd_store_matches(remote_bda));
    ++s_service_changes;
    return s_service_change_result;
}

esp_err_t esp_ble_gatts_send_response(esp_gatt_if_t interface, uint16_t conn, uint32_t transaction,
                                      esp_gatt_status_t status, esp_gatt_rsp_t *response)
{
    assert(interface == INTERFACE && conn == CONN && transaction);
    ++s_responses;
    s_status = status;
    if (response)
    {
        assert(response->attr_value.len == 2);
        s_cccd = response->attr_value.value[0];
    }
    return s_response_result;
}

esp_err_t ble_stream_start(void)
{
    ble_stream_host_online(true);
    return ESP_OK;
}

void ble_stream_release(void)
{
    ble_stream_host_online(false);
    ble_stream_binding_release();
}

void ble_bd_stream_detach(void) {}
uint64_t ble_bd_stream_poll(int64_t now)
{
    (void)now;
    return UINT64_MAX;
}
bool ble_stream_arm(void *channel)
{
    return channel != NULL;
}
bool ble_stream_disconnect(void *channel)
{
    return channel != NULL;
}
unsigned ble_stream_rx_credits(void *channel)
{
    (void)channel;
    return BLE_STREAM_RX_SLOTS;
}
esp_err_t ble_stream_grant(void *channel, unsigned credits)
{
    (void)channel;
    (void)credits;
    return ESP_FAIL;
}

ble_stream_send_result_t ble_stream_send(void *channel, const uint8_t *bytes, size_t size)
{
    atomic_uint *count = channel;
    if (!*count)
    {
        assert(size == 20 && bytes[0] == 0);
    }
    else
    {
        assert(size && bytes[0] == 0x55);
    }
    ++*count;
    return BLE_STREAM_STALLED;
}

static void _snapshot(uint32_t generation, device_stream_network_status_t *status)
{
    assert(generation && status);
}

static esp_err_t _control(uint32_t generation, const uint8_t *bytes, size_t size)
{
    return generation && bytes && size ? ESP_OK : ESP_FAIL;
}

static void _session(device_stream_t *stream, uint32_t generation, uint32_t ticket)
{
    assert(stream && generation && ticket);
    const uint8_t byte = 0x55;
    assert(device_stream_write(stream, &byte, 1, 1000) == ESP_OK);
    uint8_t end;
    size_t length;
    assert(device_stream_read(stream, &end, 1, &length, 2000) == ESP_ERR_INVALID_STATE);
}

static void _file(device_stream_t *stream, const uint8_t binding[16], void *context)
{
    assert(binding && !context);
    const uint8_t bytes[2] = { 0x55, 0x55 };
    assert(device_stream_write(stream, bytes, 1, 1000) == ESP_OK);
    assert(device_stream_write(stream, bytes + 1, 1, 1000) == ESP_OK);
}

static uint32_t _ticket(uint32_t generation)
{
    return generation;
}
static void _lost(uint32_t generation)
{
    (void)generation;
}
static void _wake(void) {}

static bool _reject(void *arg)
{
    (void)arg;
    return false;
}

static void _disconnect(esp_gatt_status_t reason)
{
    const struct gatts_disconnect_evt_param closed = { .conn_id = CONN, .reason = reason, .remote_bda = { 1 } };
    ble_bd_disconnected(&closed);
}

static void _timeout_and_resume(void)
{
    _disconnect(ESP_GATT_CONN_TIMEOUT);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
}

static uint32_t _connect(void)
{
    ble_bd_connected(&s_connect);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_STOPPED);
    ble_gap_manager_snapshot_t gap;
    assert(ble_gap_manager_get_snapshot(&gap) == ESP_OK && gap.connected);
    return gap.generation;
}

static void _test_rejection(const ble_runtime_host_port_t *port)
{
    ble_gap_manager_set_admission_cb(_reject, NULL);
    s_disconnect_result = ESP_FAIL;
    ble_bd_connected(&s_connect);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_STOPPED);
    assert(s_disconnects == 1 && port->cleanup_pending());
    s_disconnect_result = ESP_OK;
    _advance(1000);
    WAIT_UNTIL(s_disconnects == 2);
    const struct gatts_disconnect_evt_param stale = { .conn_id = CONN + 1 };
    ble_bd_disconnected(&stale);
    assert(ble_adv_manager_pause_reason_active(BLE_ADV_MANAGER_PAUSE_REASON_REJECTED_ACL));
    _disconnect(ESP_GATT_CONN_TERMINATE_LOCAL_HOST);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
    assert(!s_cleanups);
    ble_gap_manager_set_admission_cb(NULL, NULL);
}

static void test_recovery(void)
{
    const uint32_t generation = _connect();
    ble_bd_connected(&s_connect);
    _advance(1000);
    WAIT_UNTIL(ble_link_session_get_status(generation).recovery_pending);
    _advance(100);
    WAIT_UNTIL(s_disconnects == 3);
    _advance(10000);
    WAIT_UNTIL(s_disconnects == 4);
    _disconnect(ESP_GATT_CONN_TERMINATE_LOCAL_HOST);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_FAST);
    assert(s_cleanups == 1);
    _connect();
    _timeout_and_resume();
    assert(s_cleanups == 2);
}

static void _authorize(void)
{
    esp_ble_gap_cb_param_t auth = { .ble_security.auth_cmpl = { .bd_addr = { 1 }, .success = true } };
    s_gap(ESP_GAP_BLE_AUTH_CMPL_EVT, &auth);
    esp_ble_gatts_cb_param_t mtu = { .mtu = { .conn_id = CONN, .mtu = 498 } };
    s_gatt(ESP_GATTS_MTU_EVT, INTERFACE, &mtu);
}

static uint32_t _authenticate(void)
{
    const uint32_t generation = _connect();
    _authorize();
    return generation;
}

static void _test_subscriptions(uint32_t generation)
{
    uint8_t mode[] = {1, 0};
    esp_ble_gatts_cb_param_t write =
    {
        .write = { .conn_id = CONN, .trans_id = 1, .handle = NETWORK + 1, .len = 2, .value = mode },
    };
    esp_ble_gatts_cb_param_t read =
    {
        .read = { .conn_id = CONN, .trans_id = 2, .handle = NETWORK + 1 },
    };
    s_gatt(ESP_GATTS_WRITE_EVT, INTERFACE, &write);
    assert(!s_subscriptions && !s_responses);
    write.write.need_rsp = true;
    s_store_error = true;
    s_gatt(ESP_GATTS_WRITE_EVT, INTERFACE, &write);
    assert(s_status == ESP_GATT_INSUF_RESOURCE && !s_subscriptions);
    assert(!ble_stream_network_subscribed(CONN, generation));
    s_gatt(ESP_GATTS_READ_EVT, INTERFACE, &read);
    assert(s_status == ESP_GATT_OK && !s_cccd);
    s_store_error = false;
    s_gatt(ESP_GATTS_WRITE_EVT, INTERFACE, &write);
    assert(s_status == ESP_GATT_OK && s_subscriptions == 2);
    s_gatt(ESP_GATTS_READ_EVT, INTERFACE, &read);
    assert(s_cccd == 1 && ble_stream_network_subscribed(CONN, generation));
    mode[0] = 0;
    s_store_error = true;
    s_gatt(ESP_GATTS_WRITE_EVT, INTERFACE, &write);
    assert(s_status == ESP_GATT_INSUF_RESOURCE && ble_stream_network_subscribed(CONN, generation));
    s_store_error = false;
    mode[0] = 2;
    write.write.handle = ble_link_gatt_server_tx_handle() + 1;
    s_gatt(ESP_GATTS_WRITE_EVT, INTERFACE, &write);
    assert(s_status == ESP_GATT_OK && s_subscriptions == 3);
}

static void _test_channels(uint32_t generation)
{
    for (unsigned i = 0; i < 2; ++i)
    {
        const uint8_t request[] = {1, i ? BLE_STREAM_NETWORK : BLE_STREAM_FILE};
        ble_bd_lock();
        assert(ble_stream_accept(&s_sends[i], CONN, generation, 245, ble_stream_binding_id()) == ESP_OK);
        ble_stream_connected(&s_sends[i]);
        ble_stream_received(&s_sends[i], request, sizeof(request));
        ble_bd_unlock();
    }
    WAIT_UNTIL(s_sends[0] == 1 && s_sends[1] == 1);
    ble_stream_unstalled(&s_sends[1], 0);
    WAIT_UNTIL(s_sends[1] == 2);
    assert(s_sends[0] == 1);
    ble_stream_unstalled(&s_sends[0], 0);
    WAIT_UNTIL(s_sends[0] == 2);
    ble_stream_unstalled(&s_sends[0], 0);
    WAIT_UNTIL(s_sends[0] == 3);
    for (unsigned i = 0; i < 2; ++i)
    {
        ble_stream_disconnected(&s_sends[i]);
        WAIT_UNTIL(eTaskGetState(&s_sessions[i]) == eDeleted);
        vTaskDelete(&s_sessions[i]);
    }
}

static void test_delivery(void)
{
    const uint32_t generation = _authenticate();
    _test_subscriptions(generation);
    _test_channels(generation);
    WAIT_UNTIL(s_notifications == 1);
    const uint8_t value = 1;
    const uint16_t tx = ble_link_gatt_server_tx_handle();
    const ble_link_operation_identity_t identity =
    {
        .generation = generation, .conn_handle = CONN, .kind = BLE_LINK_OPERATION_TX_INDICATE,
    };
    assert(tx && ble_tx_scheduler_submit(BLE_TX_SCHEDULER_KIND_INDICATE, &identity, tx, &value, 1, true) == ESP_OK);
    const uint32_t token = ble_tx_scheduler_get_in_flight_token();
    assert(token);
    struct gatts_conf_evt_param conf = { .conn_id = CONN, .handle = tx, .status = ESP_GATT_CONGESTED };
    ble_bd_confirmed(&conf);
    assert(ble_tx_scheduler_get_in_flight_token() == token);
    conf.handle = NETWORK;
    conf.status = ESP_GATT_BUSY;
    ble_bd_confirmed(&conf);
    WAIT_UNTIL(s_notifications == 2);
    assert(ble_tx_scheduler_get_in_flight_token() == token);
    /* Bluedroid may lose the notification completion entirely. */
    _advance(1000);
    WAIT_UNTIL(s_notifications == 3);
    conf.status = ESP_GATT_OK;
    ble_bd_confirmed(&conf);
    /* A late success for the lost event can precede the current failure. */
    conf.status = ESP_GATT_BUSY;
    ble_bd_confirmed(&conf);
    WAIT_UNTIL(s_notifications == 4);
    conf.status = ESP_GATT_OK;
    ble_bd_confirmed(&conf);
    assert(ble_tx_scheduler_get_in_flight_token() == token);
    conf.handle = tx;
    ble_bd_confirmed(&conf);
    assert(!ble_tx_scheduler_is_busy());
    assert(ble_tx_scheduler_submit(BLE_TX_SCHEDULER_KIND_INDICATE, &identity, tx, &value, 1, true) == ESP_OK);
    conf.status = ESP_GATT_CONGESTED;
    ble_bd_confirmed(&conf);
    _advance(2000);
    WAIT_UNTIL(s_disconnects == 5 && !ble_tx_scheduler_is_busy());
    assert(s_notifications == 4);
    _disconnect(ESP_GATT_CONN_TERMINATE_LOCAL_HOST);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
    const uint32_t next = _authenticate();
    assert(ble_stream_network_subscribed(CONN, next));
    WAIT_UNTIL(s_notifications == 5);
    esp_ble_gatts_cb_param_t read =
    {
        .read = { .conn_id = CONN, .trans_id = 3, .handle = NETWORK + 1 },
    };
    s_response_result = ESP_FAIL;
    s_gatt(ESP_GATTS_READ_EVT, INTERFACE, &read);
    assert(s_disconnects == 6 && !ble_stream_authorized_generation(CONN, false));
    _disconnect(ESP_GATT_CONN_TERMINATE_LOCAL_HOST);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
}

static void _test_missing_disconnect(const ble_runtime_host_port_t *port)
{
    const uint32_t generation = _authenticate();
    ble_gap_manager_snapshot_t gap;
    const unsigned disconnects = s_disconnects;
    unsigned queries = s_conn_queries;
    _advance(30000);
    WAIT_UNTIL(s_conn_queries > queries);
    assert(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_STOPPED);
    assert(ble_gap_manager_get_snapshot(&gap) == ESP_OK && gap.connected);
    assert(gap.generation == generation && s_disconnects == disconnects);

    s_conn_params_result = ESP_ERR_INVALID_STATE;
    queries = s_conn_queries;
    _advance(30000);
    WAIT_UNTIL(s_conn_queries > queries);
    assert(ble_gap_manager_get_snapshot(&gap) == ESP_OK);
    assert(gap.connected && gap.generation == generation && s_disconnects == disconnects);

    s_conn_params_result = ESP_ERR_NOT_FOUND;
    _advance(30000);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
    assert(ble_gap_manager_get_snapshot(&gap) == ESP_OK && !gap.connected);
    assert(s_disconnects == disconnects);

    s_conn_params_result = ESP_OK;
    const uint32_t next = _authenticate();
    assert(next != generation);
    assert(port->request_disconnect() == ESP_OK);
    assert(s_disconnects == disconnects + 1);
    s_conn_params_result = ESP_ERR_NOT_FOUND;
    _advance(1000);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
    assert(ble_gap_manager_get_snapshot(&gap) == ESP_OK && !gap.connected);
    assert(s_disconnects == disconnects + 1);

    s_conn_params_result = ESP_OK;
    const uint32_t reused = _authenticate();
    assert(reused != next);
    const struct gatts_disconnect_evt_param stale = { .conn_id = CONN, .remote_bda = { 2 } };
    ble_bd_disconnected(&stale);
    assert(ble_stream_authorized_generation(CONN, false) == reused);
    _timeout_and_resume();
    assert(ble_gap_manager_get_snapshot(&gap) == ESP_OK && !gap.connected);
}

static void test_database_indication(void)
{
    const uint8_t old = 2;
    uint8_t binding[16];
    memcpy(binding, ble_stream_binding_id(), sizeof(binding));
    assert(nv_storage_set_blob("ble.stream.db", &old, sizeof(old)) == ESP_OK);
    ble_stream_binding_commit(false);
    assert(!ble_stream_database_current());
    const unsigned changes = s_service_changes;

    s_service_change_result = ESP_FAIL;
    _connect();
    assert(s_service_changes == changes && !ble_stream_database_current());
    _authorize();
    ble_bd_database_confirmed(s_connect.remote_bda);
    assert(s_service_changes == changes + 1 && !ble_stream_database_current());
    _timeout_and_resume();

    s_service_change_result = ESP_OK;
    _authenticate();
    assert(s_service_changes == changes + 2 && !ble_stream_database_current());
    const uint8_t wrong[ESP_BD_ADDR_LEN] = { 2 };
    ble_bd_database_confirmed(wrong);
    assert(!ble_stream_database_current());
    _timeout_and_resume();
    ble_bd_database_confirmed(s_connect.remote_bda);
    assert(!ble_stream_database_current());

    _authenticate();
    assert(s_service_changes == changes + 3);
    nv_storage_fake_fail_next_write();
    ble_bd_database_confirmed(s_connect.remote_bda);
    assert(!ble_stream_database_current());
    _timeout_and_resume();

    _authenticate();
    assert(s_service_changes == changes + 4);
    ble_bd_database_confirmed(s_connect.remote_bda);
    assert(ble_stream_database_current());
    assert(!memcmp(ble_stream_binding_id(), binding, sizeof(binding)));
    _timeout_and_resume();

    _authenticate();
    assert(s_service_changes == changes + 4 && ble_stream_database_current());
    _timeout_and_resume();
}

static void test_authenticated_link_loss(void)
{
    _advance(300000);
    _connect();
    _disconnect(ESP_HCI_ERR_TERM_DUE_TO_MIC_FAIL);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);

    _authenticate();
    _disconnect(ESP_HCI_ERR_TERM_DUE_TO_MIC_FAIL);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_FAST);
    assert(!ble_adv_manager_bindable_requested());

    _authenticate();
    _disconnect(ESP_HCI_ERR_TERM_DUE_TO_MIC_FAIL);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
}

int main(void)
{
    const ble_runtime_host_port_t *port = ble_runtime_port_get();
    const ble_runtime_recovery_policy_t recovery =
    {
        .authentication_timeout_ms = 1000, .authentication_grace_ms = 100,
        .reconnect_cooldown_ms = 300000,
    };
    static const device_stream_network_t network =
    {
        .snapshot = _snapshot, .control = _control, .ticket = _ticket, .session = _session,
        .lost = _lost, .wake = _wake,
    };
    assert(device_stream_set_network(&network) == ESP_OK);
    assert(device_stream_set_file_handler(_file, NULL) == ESP_OK);
    ble_link_gatt_prepare_owner();
    assert(port->init() == ESP_OK);
    port->configure_recovery(&recovery, ble_bd_store_bound);
    assert(port->start() == ESP_OK);
    ble_adv_lease_t lease;
    assert(ble_adv_manager_acquire_lease(&lease, BLE_ADV_MANAGER_MODE_SLOW, false) == ESP_OK);
    WAIT_UNTIL(ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_SLOW);
    _test_rejection(port);
    test_recovery();
    assert(!s_service_changes);
    test_delivery();
    _test_missing_disconnect(port);
    test_database_indication();
    test_authenticated_link_loss();
    assert(port->stop() == ESP_OK);
    vTaskDelete(&s_worker);
    assert(port->deinit() == ESP_OK);
    assert(device_stream_set_network(NULL) == ESP_OK);
    return 0;
}
