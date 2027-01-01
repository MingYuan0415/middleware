#define DBG_TAG "ble_bd_stream"
#include "mt_log.h"

#include "ble_bluedroid_port.h"
#include "ble_stream.h"
#include "esp_gatt_common_api.h"
#include "esp_ble_l2cap_api.h"
#include "esp_timer.h"

#include <string.h>

#define CLOSE_RETRY_US 50000
#define REJECT_TIMEOUT_US 2000000
/* Give an established channel time for the IDF 10 s disconnect RTX. */
#define CLOSE_TIMEOUT_US 12000000
#define CLOSE_ATTEMPTS 3U

typedef struct coc_channel
{
    int64_t close_deadline;
    uint16_t cid;
    uint16_t conn;
    uint32_t generation;
    unsigned outstanding;
    uint8_t close_attempts;
    bool connected;
} coc_channel_t;

static coc_channel_t s_channels[BLE_STREAM_CHANNELS];
static bool s_online;
static bool s_orphaned;

static coc_channel_t *_channel(uint16_t cid)
{
    for (unsigned i = 0; i < BLE_STREAM_CHANNELS; ++i)
    {
        if (s_channels[i].cid == cid)
        {
            return &s_channels[i];
        }
    }
    return NULL;
}

static void _release(coc_channel_t *channel)
{
    if (channel->connected)
    {
        ble_stream_disconnected(channel);
    }
    memset(channel, 0, sizeof(*channel));
}

void ble_bd_stream_detach(void)
{
    s_orphaned = false;
    for (unsigned i = 0; i < BLE_STREAM_CHANNELS; ++i)
    {
        _release(&s_channels[i]);
    }
}

static void _orphaned(uint16_t conn)
{
    if (ble_bd_link_current(conn))
    {
        s_orphaned = true;
        ble_bd_wake();
    }
}

static void _accept(const esp_ble_l2cap_cb_param_t *param)
{
    const uint16_t conn = param->coc_accept.conn_id;
    const uint16_t cid = param->coc_accept.chan_handle;
    const uint32_t generation = ble_stream_authorized_generation(conn, true);
    coc_channel_t *slot = _channel(0);
    const bool accept = slot && generation && cid && !_channel(cid) && param->coc_accept.psm == BLE_STREAM_PSM;
    esp_err_t result = esp_ble_l2cap_accept(conn, param->coc_accept.l2cap_id, cid, accept, BLE_STREAM_MTU);
    if (result != ESP_OK)
    {
        /* BTU never received our decision. A pending incoming CID has no
         * response timer or DISCONNECTED callback. Retire its ACL. */
        _orphaned(conn);
    }
    else if (accept)
    {
        slot->cid = cid;
        slot->conn = conn;
        slot->generation = generation;
    }
}

/* The port owns the close even if stream_io could not start. A successful
 * post reserves the CID until DISCONNECTED or ACL teardown. */
static void _close_channel(coc_channel_t *slot, int64_t now)
{
    if (esp_ble_l2cap_disconnect(slot->cid) == ESP_OK)
    {
        slot->close_attempts = CLOSE_ATTEMPTS;
        slot->close_deadline = now + (slot->connected ? CLOSE_TIMEOUT_US : REJECT_TIMEOUT_US);
    }
    else
    {
        ++slot->close_attempts;
        slot->close_deadline = now + CLOSE_RETRY_US;
    }
}

uint64_t ble_bd_stream_poll(int64_t now)
{
    if (s_orphaned)
    {
        return 0;
    }
    uint64_t wait = UINT64_MAX;
    for (unsigned i = 0; i < BLE_STREAM_CHANNELS; ++i)
    {
        coc_channel_t *slot = &s_channels[i];
        if (!slot->close_attempts)
        {
            continue;
        }
        if (now >= slot->close_deadline)
        {
            if (slot->close_attempts == CLOSE_ATTEMPTS)
            {
                return 0;
            }
            _close_channel(slot, now);
        }
        const uint64_t remaining = slot->close_deadline - now;
        if (remaining < wait)
        {
            wait = remaining;
        }
    }
    return wait;
}

static void _connected(const esp_ble_l2cap_cb_param_t *param)
{
    const uint16_t cid = param->coc_connected.chan_handle;
    if (!cid)
    {
        /* An asynchronous accept failure can be reported with CID zero. */
        for (unsigned i = 0; i < BLE_STREAM_CHANNELS; ++i)
        {
            if (s_channels[i].cid && !s_channels[i].connected && !s_channels[i].close_attempts &&
                    s_channels[i].conn == param->coc_connected.conn_id)
            {
                _release(&s_channels[i]);
                break;
            }
        }
        return;
    }
    coc_channel_t *slot = _channel(cid);
    if (slot && (slot->connected || slot->close_attempts))
    {
        return;
    }
    if (param->coc_connected.status)
    {
        if (slot)
        {
            _release(slot);
        }
        return;
    }
    const esp_ble_l2cap_chan_info_t *info = &param->coc_connected.chan_info;
    size_t limit = info->peer_mps > 2 ? info->peer_mps - 2 : 0;
    if (limit > info->peer_mtu)
    {
        limit = info->peer_mtu;
    }
    if (limit > BLE_STREAM_TX_MAX)
    {
        limit = BLE_STREAM_TX_MAX;
    }
    if (!slot || slot->conn != param->coc_connected.conn_id)
    {
        /* Without a reservation there is no safe CID to retry after reuse. */
        if (esp_ble_l2cap_disconnect(cid) != ESP_OK)
        {
            _orphaned(param->coc_connected.conn_id);
        }
        return;
    }
    if (slot->generation != ble_stream_authorized_generation(slot->conn, true) ||
            !limit || esp_ble_l2cap_set_auto_credit(cid, false) != ESP_OK ||
            ble_stream_accept(slot, slot->conn, slot->generation, limit, ble_stream_binding_id()) != ESP_OK)
    {
        ble_stream_disconnect(slot);
        return;
    }
    slot->connected = true;
    ble_stream_connected(slot);
    LOG_I("CoC opened cid=%u mtu=%u mps=%u", cid, info->peer_mtu, info->peer_mps);
}

static void _callback(esp_ble_l2cap_evt_t event, esp_ble_l2cap_cb_param_t *param)
{
    ble_bd_lock();
    if (!s_online)
    {
        ble_bd_unlock();
        return;
    }
    coc_channel_t *slot;
    switch (event)
    {
    case ESP_BLE_L2CAP_COC_ACCEPT_EVT:
        _accept(param);
        break;
    case ESP_BLE_L2CAP_COC_CONNECTED_EVT:
        _connected(param);
        break;
    case ESP_BLE_L2CAP_COC_DISCONNECTED_EVT:
        slot = _channel(param->coc_disconnected.chan_handle);
        if (slot)
        {
            _release(slot);
        }
        break;
    case ESP_BLE_L2CAP_COC_DATA_RECEIVED_EVT:
        slot = _channel(param->data_received.chan_handle);
        if (slot && slot->connected)
        {
            ++slot->outstanding;
            ble_stream_received(slot, param->data_received.data, param->data_received.len);
        }
        break;
    case ESP_BLE_L2CAP_COC_TX_UNSTALLED_EVT:
        slot = _channel(param->tx_unstalled.chan_handle);
        if (slot && slot->connected)
        {
            ble_stream_unstalled(slot, 0);
        }
        break;
    default:
        break;
    }
    ble_bd_unlock();
}

esp_err_t ble_stream_start(void)
{
    esp_err_t result = esp_ble_l2cap_register_callback(_callback);
    if (result == ESP_OK)
    {
        result = esp_ble_l2cap_init();
    }
    if (result != ESP_OK)
    {
        return result;
    }
    result = esp_ble_l2cap_create_server(BLE_STREAM_PSM, BLE_STREAM_MTU);
    if (result != ESP_OK)
    {
        esp_ble_l2cap_deinit();
        return result;
    }
    ble_stream_host_online(true);
    s_online = true;
    return ESP_OK;
}

void ble_stream_release(void)
{
    if (s_online)
    {
        s_online = false;
        ble_stream_host_online(false);
        s_orphaned = false;
        memset(s_channels, 0, sizeof(s_channels));
        esp_ble_l2cap_delete_server(BLE_STREAM_PSM);
        esp_ble_l2cap_deinit();
    }
    ble_stream_binding_release();
}

bool ble_stream_arm(void *channel)
{
    /* Bluedroid owns receive buffers and keeps delivering until credits run out. */
    return ((coc_channel_t *)channel)->cid != 0;
}

unsigned ble_stream_rx_credits(void *channel)
{
    const coc_channel_t *slot = channel;
    return slot->outstanding < BLE_STREAM_RX_SLOTS ? BLE_STREAM_RX_SLOTS - slot->outstanding : 0;
}

esp_err_t ble_stream_grant(void *channel, unsigned credits)
{
    coc_channel_t *slot = channel;
    /* IDF 6.1.1 returns the entire accumulated window with one call.
     * All slots, including the directly handled OPEN, have been consumed. */
    if (credits != slot->outstanding)
    {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = esp_ble_l2cap_recv_ready(slot->cid);
    if (result != ESP_OK)
    {
        /* A rejected BTU queue post leaves the complete window pending. */
        return result == ESP_FAIL ? ESP_ERR_NO_MEM : result;
    }
    slot->outstanding = 0;
    return ESP_OK;
}

bool ble_stream_disconnect(void *channel)
{
    coc_channel_t *slot = channel;
    if (!slot->close_attempts)
    {
        _close_channel(slot, esp_timer_get_time());
        ble_bd_wake();
    }
    return true;
}

ble_stream_send_result_t ble_stream_send(void *channel, const uint8_t *bytes, size_t size)
{
    coc_channel_t *slot = channel;
    /* TX_UNSTALLED means the host consumed the SDU. The controller can
     * still be full, starving ATT responses and their confirmations. Keep
     * two ACL packets for the 498-byte ATT bearer on this shared link. */
    if (esp_ble_get_sendable_packets_num() <= 2)
    {
        return BLE_STREAM_BUSY;
    }
    const esp_err_t result = esp_ble_l2cap_send(slot->cid, (uint8_t *)bytes, size);
    if (result == ESP_OK)
    {
        /* Submission copies the SDU into the host queue. Wait for the channel's own
         * TX_UNSTALLED before posting another SDU, even with ample credits. */
        return BLE_STREAM_STALLED;
    }
    return result == ESP_ERR_NO_MEM || result == ESP_FAIL ? BLE_STREAM_NO_MEMORY : BLE_STREAM_FAILED;
}
