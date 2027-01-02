#include "ble_bluedroid_port.h"
#include "ble_stream.h"

#include <string.h>

#include "btc/btc_task.h"
#include "gatt_int.h"
#include "l2c_int.h"
#include "osi/allocator.h"
#include "stack/btu.h"

static tL2C_CCB *_coc_open_channel(uint16_t cid)
{
    tL2C_CCB *channel = l2cu_find_ccb_by_cid(NULL, cid);
    if (!channel || !channel->le_coc_active || channel->chnl_state != CST_OPEN ||
            !channel->p_rcb || channel->p_rcb->psm != BLE_STREAM_PSM)
    {
        return NULL;
    }
    return channel;
}

/* IDF 6.1.1 reassembles a complete SDU into one owned BT_HDR. Transfer
 * that buffer through the existing BTC FIFO. A second allocation here
 * could turn a dropped payload into a legitimate empty SDU. */
static void _coc_deliver_data(void *context)
{
    BT_HDR *packet = context;
    esp_ble_l2cap_cb_param_t event =
    {
        .data_received =
        {
            .chan_handle = packet->layer_specific,
            .len = packet->len,
            .data = (uint8_t *)(packet + 1) + packet->offset,
        },
    };
    ble_bd_stream_event(ESP_BLE_L2CAP_COC_DATA_RECEIVED_EVT, &event);
    osi_free(packet);
}

static void _coc_receive(uint16_t cid, BT_HDR *packet)
{
    osi_thread_t *btc = btc_get_current_thread();
    packet->layer_specific = cid;
    if (!btc || !osi_thread_post(btc, _coc_deliver_data, packet, 0, OSI_THREAD_MAX_TIMEOUT))
    {
        osi_free(packet);
        L2CA_LECocDisconnect(cid);
    }
}

static void _coc_deliver_ready(void *context)
{
    esp_ble_l2cap_cb_param_t event =
    {
        .tx_unstalled.chan_handle = (uint16_t)(uintptr_t)context,
    };
    ble_bd_stream_event(ESP_BLE_L2CAP_COC_TX_UNSTALLED_EVT, &event);
}

static void _coc_congestion(uint16_t cid, BOOLEAN congested)
{
    /* A failed ACL enqueue can close the channel during try_xmit. */
    if (congested || !_coc_open_channel(cid))
    {
        return;
    }
    osi_thread_t *btc = btc_get_current_thread();
    if (!btc || !osi_thread_post(btc, _coc_deliver_ready, (void *)(uintptr_t)cid, 0, OSI_THREAD_MAX_TIMEOUT))
    {
        L2CA_LECocDisconnect(cid);
    }
}

static void _gatt_database_confirmed(void *context)
{
    ble_bd_database_confirmed(context);
    osi_free(context);
}

/* The public SEND_SERVICE_CHANGE event only reports submission. IDF consumes
 * the ATT confirmation internally and clears the bonded client's changed bit.
 * Its default NV callback is a stub. Defer our revision write to BTC. */
static BOOLEAN _gatt_service_changed(tGATTS_SRV_CHG_CMD cmd, tGATTS_SRV_CHG_REQ *request, tGATTS_SRV_CHG_RSP *response)
{
    (void)response;
    if (cmd != GATTS_SRV_CHG_CMD_UPDATE_CLIENT || request->srv_chg.srv_changed)
    {
        return FALSE;
    }
    osi_thread_t *btc = btc_get_current_thread();
    uint8_t *peer = osi_malloc(ESP_BD_ADDR_LEN);
    if (!peer)
    {
        return FALSE;
    }
    memcpy(peer, request->srv_chg.bda, ESP_BD_ADDR_LEN);
    if (!btc || !osi_thread_post(btc, _gatt_database_confirmed, peer, 0, OSI_THREAD_MAX_TIMEOUT))
    {
        osi_free(peer);
        return FALSE;
    }
    return TRUE;
}

static void _host_configure(void *context)
{
    (void)context;
    tL2C_RCB *server = l2cu_find_ble_rcb_by_psm(BLE_STREAM_PSM);
    if (!server || server->real_psm != BLE_STREAM_PSM || !server->api.pL2CA_ConnectInd_Cb)
    {
        ble_bd_profile_ready(ESP_ERR_NOT_FOUND);
        return;
    }
    tGATT_APPL_INFO callbacks = gatt_cb.cb_info;
    callbacks.p_srv_chg_callback = _gatt_service_changed;
    if (GATTS_SetServiceChangeMode(GATTS_SEND_SERVICE_CHANGE_MANUAL) != GATT_SUCCESS ||
            !GATTS_NVRegister(&callbacks))
    {
        ble_bd_profile_ready(ESP_FAIL);
        return;
    }
    server->api.pL2CA_DataInd_Cb = _coc_receive;
    server->api.pL2CA_CongestionStatus_Cb = _coc_congestion;
    ble_bd_profile_ready(ESP_OK);
}

esp_err_t ble_bd_host_configure(void)
{
    /* CREATE_SERVER has no completion event. This runs behind it on BTU,
     * before the phone can discover or connect to the device. */
    osi_thread_t *btu = btu_get_current_thread();
    if (!btu || !osi_thread_post(btu, _host_configure, NULL, 0, 0))
    {
        return ESP_FAIL;
    }
    return ble_bd_wait_profile();
}

static void _coc_grant(void *context)
{
    const uint16_t cid = (uint16_t)(uintptr_t)context;
    const uint16_t credits = (uintptr_t)context >> 16;
    tL2C_CCB *channel = _coc_open_channel(cid);
    if (!channel)
    {
        return;
    }
    /* recv_ready returns every credit owed, including SDUs still in the BTC
     * FIFO. Only the slots released by the reader may be advertised. */
    if (!channel->le_coc_no_auto_credit || credits > channel->le_coc_rx_manual_owed)
    {
        L2CA_LECocDisconnect(cid);
        return;
    }
    channel->le_coc_rx_manual_owed -= credits;
    channel->le_coc_rx_avail += credits;
    l2cble_send_flow_control_credit(channel, credits);
}

esp_err_t ble_bd_coc_grant(uint16_t cid, uint16_t credits)
{
    const uintptr_t request = ((uintptr_t)credits << 16) | cid;
    osi_thread_t *btu = btu_get_current_thread();
    return btu && osi_thread_post(btu, _coc_grant, (void *)request, 0, 0) ? ESP_OK : ESP_ERR_NO_MEM;
}

static void _coc_transmit(void *context)
{
    BT_HDR *packet = context;
    const uint16_t cid = packet->layer_specific;
    tL2C_CCB *channel = _coc_open_channel(cid);
    if (!channel)
    {
        osi_free(packet);
        return;
    }
    if (L2CA_LECocIsCongested(cid))
    {
        /* The application already handed this SDU over. A later ready
         * callback cannot stand in for a write that never took place. */
        osi_free(packet);
        L2CA_LECocDisconnect(cid);
        return;
    }
    packet->layer_specific = 0;
    if (!channel->peer_conn_cfg.credits)
    {
        /* A peer may open with zero credits. Park the sole pending SDU
         * in the CoC transmitter, out of the Classic round-robin queue.
         * The first credit runs try_xmit and teardown frees this buffer. */
        channel->le_coc_tx_sdu = packet;
        channel->le_coc_tx_offset = 0;
        channel->le_coc_tx_len_sent = FALSE;
        return;
    }
    /* Each application SDU fits one K-frame. If it is still pending with
     * credit available, frame allocation failed and no wake is guaranteed.
     * DataWrite owns the packet even on failure. */
    if (L2CA_LECocDataWrite(cid, packet) == L2CAP_DW_FAILED ||
            (channel->le_coc_tx_sdu && channel->peer_conn_cfg.credits))
    {
        L2CA_LECocDisconnect(cid);
    }
}

esp_err_t ble_bd_coc_send(uint16_t cid, const uint8_t *data, size_t len)
{
    BT_HDR *packet = osi_malloc(sizeof(*packet) + len);
    if (!packet)
    {
        return ESP_ERR_NO_MEM;
    }
    *packet = (BT_HDR)
    {
        .layer_specific = cid, .len = len
    };
    memcpy(packet + 1, data, len);
    osi_thread_t *btu = btu_get_current_thread();
    if (!btu || !osi_thread_post(btu, _coc_transmit, packet, 0, 0))
    {
        osi_free(packet);
        return ESP_FAIL;
    }
    return ESP_OK;
}
