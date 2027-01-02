#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ble_bluedroid_port.h"
#include "ble_stream.h"
#include "esp_ble_l2cap_api.h"
#include "esp_gatt_common_api.h"
#include "esp_timer.h"

#define FIRST 0x40U
#define SECOND 0x41U

static const uint8_t s_binding[16] = {1};
static struct
{
    esp_ble_l2cap_cb_t cb;
    bool accepted;
    bool online;
    bool locked;
    uint32_t generation;
    uint16_t packets;
    uint16_t disconnected;
    uint16_t sent;
    unsigned grants;
    unsigned received;
    unsigned closed;
    unsigned disconnect_calls;
    unsigned wakes;
    unsigned configure_calls;
    unsigned deinit_calls;
    unsigned online_calls;
    int64_t now;
    void *channel;
    size_t limit;
    esp_err_t result;
    esp_err_t create_error;
    esp_err_t configure_error;
    bool fail_auto_credit;
    bool fail_disconnect;
    bool fail_accept;
    bool fail_l2cap_accept;
} s_host;

bool ble_bd_link_current(uint16_t conn)
{
    return conn == 1;
}

void ble_bd_lock(void)
{
    assert(!s_host.locked);
    s_host.locked = true;
}

void ble_bd_unlock(void)
{
    assert(s_host.locked);
    s_host.locked = false;
}

int64_t esp_timer_get_time(void)
{
    return s_host.now;
}

void ble_bd_wake(void)
{
    ++s_host.wakes;
}

uint16_t esp_ble_get_sendable_packets_num(void)
{
    return s_host.packets;
}

esp_err_t esp_ble_l2cap_register_callback(esp_ble_l2cap_cb_t callback)
{
    s_host.cb = callback;
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_init(void)
{
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_deinit(void)
{
    ++s_host.deinit_calls;
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_create_server(uint16_t psm, uint16_t mtu)
{
    assert(psm == BLE_STREAM_PSM && mtu == BLE_STREAM_MTU);
    return s_host.create_error;
}

esp_err_t ble_bd_host_configure(void)
{
    ++s_host.configure_calls;
    return s_host.configure_error;
}

esp_err_t esp_ble_l2cap_delete_server(uint16_t psm)
{
    assert(psm == BLE_STREAM_PSM);
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_accept(uint16_t conn, uint8_t id, uint16_t cid, bool accept, uint16_t mtu)
{
    assert(s_host.locked && (conn == 1 || conn == 7) && id == 2 && cid && mtu == BLE_STREAM_MTU);
    s_host.accepted = accept;
    return s_host.fail_l2cap_accept ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_ble_l2cap_set_auto_credit(uint16_t cid, bool enable)
{
    assert(!enable && (cid == FIRST || cid == SECOND));
    return s_host.fail_auto_credit ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_ble_l2cap_disconnect(uint16_t cid)
{
    s_host.disconnected = cid;
    ++s_host.disconnect_calls;
    return s_host.fail_disconnect ? ESP_FAIL : ESP_OK;
}

esp_err_t ble_bd_coc_grant(uint16_t cid, uint16_t credits)
{
    assert(cid == FIRST && credits == BLE_STREAM_RX_SLOTS / 2);
    ++s_host.grants;
    return s_host.result;
}

esp_err_t ble_bd_coc_send(uint16_t cid, const uint8_t *data, size_t len)
{
    assert(data && len == 1);
    s_host.sent = cid;
    return s_host.result;
}

uint32_t ble_stream_authorized_generation(uint16_t handle, bool verify_store)
{
    assert(verify_store);
    return handle == 1 ? s_host.generation : 0;
}

esp_err_t ble_stream_accept(void *channel, uint16_t handle, uint32_t generation, size_t tx_limit,
                            const uint8_t *binding)
{
    assert(handle == 1 && generation == s_host.generation && binding == s_binding);
    if (s_host.fail_accept)
    {
        return ESP_FAIL;
    }
    s_host.channel = channel;
    s_host.limit = tx_limit;
    return ESP_OK;
}

void ble_stream_connected(void *channel)
{
    assert(channel && channel == s_host.channel);
}

void ble_stream_disconnected(void *channel)
{
    assert(channel);
    ++s_host.closed;
}

void ble_stream_received(void *channel, const uint8_t *bytes, size_t size)
{
    assert(channel && bytes && size == 1);
    ++s_host.received;
}

void ble_stream_unstalled(void *channel, int status)
{
    assert(channel && !status);
}

const uint8_t *ble_stream_binding_id(void)
{
    return s_binding;
}

void ble_stream_binding_release(void)
{
    assert(!s_host.online);
}

void ble_stream_host_online(bool online)
{
    if (online)
    {
        ++s_host.online_calls;
    }
    s_host.online = online;
}

static void _accept(uint16_t cid, uint16_t psm, bool expected)
{
    esp_ble_l2cap_cb_param_t param = { .coc_accept = { .conn_id = 1, .chan_handle = cid, .l2cap_id = 2, .psm = psm } };
    s_host.accepted = !expected;
    s_host.cb(ESP_BLE_L2CAP_COC_ACCEPT_EVT, &param);
    assert(s_host.accepted == expected);
}

static void *_connect(uint16_t cid, uint16_t mtu, uint16_t mps)
{
    esp_ble_l2cap_cb_param_t param =
    {
        .coc_connected = { .conn_id = 1, .chan_handle = cid, .chan_info = { .peer_mtu = mtu, .peer_mps = mps } },
    };
    s_host.channel = NULL;
    s_host.cb(ESP_BLE_L2CAP_COC_CONNECTED_EVT, &param);
    return s_host.channel;
}

static void _test_admission(void)
{
    _accept(FIRST, BLE_STREAM_PSM, false);
    s_host.generation = 1;
    _accept(FIRST, BLE_STREAM_PSM + 1, false);
    _accept(FIRST, BLE_STREAM_PSM, true);
    _accept(FIRST, BLE_STREAM_PSM, false);
    ++s_host.generation;
    assert(!_connect(FIRST, 300, 300) && s_host.disconnected == FIRST);
    ble_bd_stream_detach();
    _accept(FIRST, BLE_STREAM_PSM, true);
    assert(_connect(FIRST, 500, 300) && s_host.limit == 245);
    _accept(SECOND, BLE_STREAM_PSM, true);
    assert(!_connect(SECOND, 500, 2) && s_host.disconnected == SECOND);
    ble_bd_stream_detach();
    assert(s_host.closed == 1);
}

static void _test_send(void *first, void *second)
{
    const uint8_t data = 1;
    s_host.packets = 2;
    assert(ble_stream_send(first, &data, 1) == BLE_STREAM_BUSY && !s_host.sent);
    s_host.packets = 3;
    s_host.result = ESP_FAIL;
    assert(ble_stream_send(first, &data, 1) == BLE_STREAM_NO_MEMORY);
    s_host.result = ESP_OK;
    assert(ble_stream_send(first, &data, 1) == BLE_STREAM_STALLED && s_host.sent == FIRST);
    assert(ble_stream_send(second, &data, 1) == BLE_STREAM_STALLED && s_host.sent == SECOND);
}

static void _test_receive(void *first, void *second)
{
    uint8_t byte = 0x5a;
    esp_ble_l2cap_cb_param_t param = { .data_received = { .chan_handle = FIRST, .len = 1, .data = &byte } };
    for (unsigned i = 0; i < BLE_STREAM_RX_SLOTS; ++i)
    {
        s_host.cb(ESP_BLE_L2CAP_COC_DATA_RECEIVED_EVT, &param);
    }
    assert(s_host.received == BLE_STREAM_RX_SLOTS);
    assert(ble_stream_rx_credits(first) == 0 && ble_stream_rx_credits(second) == BLE_STREAM_RX_SLOTS);
    const unsigned half = BLE_STREAM_RX_SLOTS / 2;
    assert(ble_stream_grant(first, BLE_STREAM_RX_SLOTS + 1) == ESP_ERR_INVALID_STATE);
    assert(ble_stream_grant(first, 0) == ESP_ERR_INVALID_STATE);
    assert(!s_host.grants);
    s_host.result = ESP_ERR_NO_MEM;
    assert(ble_stream_grant(first, half) == ESP_ERR_NO_MEM);
    assert(s_host.grants == 1 && ble_stream_rx_credits(first) == 0);
    s_host.result = ESP_OK;
    assert(ble_stream_grant(first, half) == ESP_OK && ble_stream_rx_credits(first) == half);
    assert(ble_stream_grant(first, half + 1) == ESP_ERR_INVALID_STATE);
    assert(ble_stream_grant(first, half) == ESP_OK);
    assert(s_host.grants == 3 && ble_stream_rx_credits(first) == BLE_STREAM_RX_SLOTS);
    ble_bd_stream_detach();
    assert(s_host.closed == 3);
    s_host.cb(ESP_BLE_L2CAP_COC_DATA_RECEIVED_EVT, &param);
    assert(s_host.received == BLE_STREAM_RX_SLOTS);
}

static uint64_t _poll(int64_t now)
{
    s_host.now = now;
    ble_bd_lock();
    uint64_t remaining = ble_bd_stream_poll(now);
    ble_bd_unlock();
    return remaining;
}

static void _disconnected(uint16_t cid)
{
    esp_ble_l2cap_cb_param_t param = { .coc_disconnected = { .conn_id = 1, .chan_handle = cid } };
    s_host.cb(ESP_BLE_L2CAP_COC_DISCONNECTED_EVT, &param);
}

static void _data(uint16_t cid)
{
    uint8_t byte = 0x5a;
    esp_ble_l2cap_cb_param_t param = { .data_received = { .chan_handle = cid, .len = 1, .data = &byte } };
    s_host.cb(ESP_BLE_L2CAP_COC_DATA_RECEIVED_EVT, &param);
}

static void _test_reject_retry(void)
{
    const unsigned closed = s_host.closed;
    const unsigned received = s_host.received;
    const unsigned wakes = s_host.wakes;
    s_host.fail_auto_credit = true;
    s_host.fail_disconnect = true;
    s_host.disconnect_calls = 0;
    s_host.now = 0;
    _accept(FIRST, BLE_STREAM_PSM, true);
    assert(!_connect(FIRST, 400, 200));
    assert(s_host.disconnected == FIRST && s_host.disconnect_calls == 1 && s_host.wakes > wakes);
    _accept(SECOND, BLE_STREAM_PSM, true);
    _accept(SECOND + 1, BLE_STREAM_PSM, false);
    _data(FIRST);
    assert(s_host.received == received);
    assert(_poll(49999) == 1 && s_host.disconnect_calls == 1);
    s_host.fail_disconnect = false;
    assert(_poll(50000) == 2000000 && s_host.disconnect_calls == 2);
    assert(_poll(51000) == 1999000 && s_host.disconnect_calls == 2);
    _disconnected(FIRST);
    assert(s_host.closed == closed && _poll(52000) == UINT64_MAX);
    s_host.fail_auto_credit = false;
    _accept(FIRST, BLE_STREAM_PSM, true);
    assert(_connect(FIRST, 400, 200));
    assert(_connect(SECOND, 400, 200));
    ble_bd_stream_detach();
    assert(s_host.closed == closed + 2);
}

static void _test_close_escalation(void)
{
    const unsigned closed = s_host.closed;
    s_host.fail_accept = true;
    s_host.fail_disconnect = true;
    s_host.disconnect_calls = 0;
    s_host.now = 0;
    _accept(FIRST, BLE_STREAM_PSM, true);
    assert(!_connect(FIRST, 400, 200));
    assert(_poll(50000) == 50000 && s_host.disconnect_calls == 2);
    assert(_poll(100000) == 50000 && s_host.disconnect_calls == 3);
    assert(_poll(149999) == 1);
    assert(_poll(150000) == 0 && s_host.disconnect_calls == 3);
    ble_bd_stream_detach();
    assert(_poll(200000) == UINT64_MAX);

    assert(!_connect(SECOND, 400, 200));
    assert(_poll(200000) == 0);
    ble_bd_stream_detach();
    assert(_poll(200000) == UINT64_MAX);

    /* BTU accepted the request but never delivered DISCONNECTED. */
    s_host.fail_disconnect = false;
    _accept(FIRST, BLE_STREAM_PSM, true);
    assert(!_connect(FIRST, 400, 200));
    assert(_poll(2199999) == 1);
    assert(_poll(2200000) == 0 && s_host.disconnect_calls == 5);
    ble_bd_stream_detach();
    assert(s_host.closed == closed);
}

static void _test_accept_post_failure(void)
{
    const unsigned closed = s_host.closed;
    unsigned wakes = s_host.wakes;
    s_host.fail_accept = false;
    s_host.generation = 1;
    s_host.fail_l2cap_accept = true;
    _accept(FIRST, BLE_STREAM_PSM, true);
    assert(s_host.wakes == wakes + 1 && _poll(0) == 0);
    ble_bd_stream_detach();
    assert(_poll(0) == UINT64_MAX && s_host.closed == closed);

    s_host.fail_l2cap_accept = false;
    _accept(FIRST, BLE_STREAM_PSM, true);
    assert(_connect(FIRST, 400, 200));

    s_host.fail_l2cap_accept = true;
    wakes = s_host.wakes;
    _accept(SECOND, BLE_STREAM_PSM + 1, false);
    assert(s_host.wakes == wakes + 1 && _poll(0) == 0);
    ble_bd_stream_detach();
    assert(_poll(0) == UINT64_MAX && s_host.closed == closed + 1);

    esp_ble_l2cap_cb_param_t param =
    {
        .coc_accept = { .conn_id = 7, .chan_handle = FIRST, .l2cap_id = 2, .psm = BLE_STREAM_PSM }
    };
    s_host.accepted = true;
    wakes = s_host.wakes;
    s_host.cb(ESP_BLE_L2CAP_COC_ACCEPT_EVT, &param);
    assert(!s_host.accepted && s_host.wakes == wakes);
    assert(_poll(0) == UINT64_MAX);
    ble_bd_stream_detach();
    s_host.fail_l2cap_accept = false;
}

static void test_normal_close(void)
{
    const unsigned closed = s_host.closed;
    const unsigned calls = s_host.disconnect_calls;
    const unsigned wakes = s_host.wakes;
    s_host.now = 1000;
    _accept(FIRST, BLE_STREAM_PSM, true);
    void *channel = _connect(FIRST, 400, 200);
    assert(channel);

    /* No stream_io worker is available to retry a failed first post. */
    s_host.fail_disconnect = true;
    assert(ble_stream_disconnect(channel));
    assert(s_host.wakes > wakes && s_host.disconnect_calls == calls + 1);
    s_host.fail_disconnect = false;
    assert(_poll(50999) == 1);
    uint64_t wait = _poll(51000);
    assert(wait > 0 && wait != UINT64_MAX && s_host.disconnect_calls == calls + 2);
    const int64_t deadline = s_host.now + (int64_t)wait;
    assert(_poll(deadline - 1) == 1);
    assert(_poll(deadline) == 0 && s_host.closed == closed);
    _disconnected(FIRST);
    assert(s_host.closed == closed + 1 && _poll(deadline + 1) == UINT64_MAX);

    /* Normal completion cancels the deadline before the CID is reused. */
    _accept(FIRST, BLE_STREAM_PSM, true);
    channel = _connect(FIRST, 400, 200);
    assert(channel && ble_stream_disconnect(channel));
    assert(_poll(deadline + 1) == wait);
    _disconnected(FIRST);
    assert(s_host.closed == closed + 2 && _poll(deadline + 1) == UINT64_MAX);
}

static void _test_start_failure(void)
{
    const unsigned deinit = s_host.deinit_calls;
    const unsigned configure = s_host.configure_calls;
    esp_ble_l2cap_cb_param_t param =
    {
        .coc_accept = { .conn_id = 1, .chan_handle = FIRST, .l2cap_id = 2, .psm = BLE_STREAM_PSM }
    };

    s_host.create_error = ESP_FAIL;
    assert(ble_stream_start() == ESP_FAIL);
    assert(s_host.configure_calls == configure && s_host.deinit_calls == deinit + 1);
    assert(!s_host.online && s_host.online_calls == 0 && s_host.cb);
    s_host.accepted = true;
    s_host.cb(ESP_BLE_L2CAP_COC_ACCEPT_EVT, &param);
    assert(s_host.accepted);

    const esp_err_t errors[] = { ESP_ERR_NOT_FOUND, ESP_ERR_TIMEOUT };
    for (unsigned i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i)
    {
        s_host.create_error = ESP_OK;
        s_host.configure_error = errors[i];
        assert(ble_stream_start() == errors[i]);
        assert(s_host.configure_calls == configure + i + 1);
        assert(s_host.deinit_calls == deinit + i + 2);
        assert(!s_host.online && s_host.online_calls == 0 && s_host.cb);
        s_host.accepted = true;
        s_host.cb(ESP_BLE_L2CAP_COC_ACCEPT_EVT, &param);
        assert(s_host.accepted);
    }
    s_host.configure_error = ESP_OK;
}

int main(void)
{
    _test_start_failure();
    assert(ble_stream_start() == ESP_OK && s_host.online && s_host.cb);
    _test_admission();
    _accept(FIRST, BLE_STREAM_PSM, true);
    void *first = _connect(FIRST, 400, 200);
    assert(first && s_host.limit == 198);
    _accept(SECOND, BLE_STREAM_PSM, true);
    void *second = _connect(SECOND, 100, 500);
    assert(second && second != first && s_host.limit == 100);
    _accept(SECOND + 1, BLE_STREAM_PSM, false);
    _test_send(first, second);
    _test_receive(first, second);
    _test_reject_retry();
    _test_close_escalation();
    _test_accept_post_failure();
    test_normal_close();
    ble_stream_release();
    assert(!s_host.online && !s_host.locked);
    return 0;
}
