#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ble_bluedroid_port.h"
#include "ble_stream.h"
#include "esp_ble_l2cap_api.h"
#include "esp_gatt_common_api.h"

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
    void *channel;
    size_t limit;
    esp_err_t result;
} s_host;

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
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_create_server(uint16_t psm, uint16_t mtu)
{
    assert(psm == BLE_STREAM_PSM && mtu == BLE_STREAM_MTU);
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_delete_server(uint16_t psm)
{
    assert(psm == BLE_STREAM_PSM);
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_accept(uint16_t conn, uint8_t id, uint16_t cid, bool accept, uint16_t mtu)
{
    assert(s_host.locked && conn == 1 && id == 2 && cid && mtu == BLE_STREAM_MTU);
    s_host.accepted = accept;
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_set_auto_credit(uint16_t cid, bool enable)
{
    assert(!enable && (cid == FIRST || cid == SECOND));
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_disconnect(uint16_t cid)
{
    s_host.disconnected = cid;
    return ESP_OK;
}

esp_err_t esp_ble_l2cap_recv_ready(uint16_t cid)
{
    assert(cid == FIRST);
    ++s_host.grants;
    return s_host.result;
}

esp_err_t esp_ble_l2cap_send(uint16_t cid, uint8_t *data, uint16_t len)
{
    assert(data && len == 1);
    s_host.sent = cid;
    return s_host.result;
}

uint32_t ble_stream_authorized_generation(uint16_t handle, bool verify_store)
{
    assert(handle == 1 && verify_store);
    return s_host.generation;
}

esp_err_t ble_stream_accept(void *channel, uint16_t handle, uint32_t generation, size_t tx_limit,
                            const uint8_t *binding)
{
    assert(handle == 1 && generation == s_host.generation && binding == s_binding);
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
    assert(ble_stream_grant(first, BLE_STREAM_RX_SLOTS - 1) == ESP_ERR_INVALID_STATE);
    assert(!s_host.grants);
    s_host.result = ESP_FAIL;
    assert(ble_stream_grant(first, BLE_STREAM_RX_SLOTS) == ESP_ERR_NO_MEM);
    assert(s_host.grants == 1 && ble_stream_rx_credits(first) == 0);
    s_host.result = ESP_OK;
    assert(ble_stream_grant(first, BLE_STREAM_RX_SLOTS) == ESP_OK);
    assert(s_host.grants == 2 && ble_stream_rx_credits(first) == BLE_STREAM_RX_SLOTS);
    ble_bd_stream_detach();
    assert(s_host.closed == 3);
    s_host.cb(ESP_BLE_L2CAP_COC_DATA_RECEIVED_EVT, &param);
    assert(s_host.received == BLE_STREAM_RX_SLOTS);
}

int main(void)
{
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
    ble_stream_release();
    assert(!s_host.online && !s_host.locked);
    return 0;
}
