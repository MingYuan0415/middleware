#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "ble_bluedroid_port.h"
#include "ble_stream.h"
#include "btc/btc_task.h"
#include "gatt_int.h"
#include "l2c_int.h"
#include "osi/allocator.h"
#include "stack/btu.h"

#define CID 0x40U

struct osi_thread
{
    osi_thread_func_t callback;
    void *context;
    bool reject;
};

static osi_thread_t s_btc;
static osi_thread_t s_btu;
static tL2C_RCB s_server;
static tL2C_CCB s_channel;
tGATT_CB gatt_cb;

static struct
{
    unsigned allocations;
    unsigned events;
    unsigned confirmations;
    unsigned writes;
    unsigned disconnects;
    bool oom;
    bool congested;
    bool leave_pending;
    bool register_failed;
    uint8_t write_result;
    esp_err_t profile;
} s_host;

static void _drain(osi_thread_t *thread)
{
    osi_thread_func_t callback = thread->callback;
    void *context = thread->context;
    assert(callback);
    thread->callback = NULL;
    thread->context = NULL;
    callback(context);
}

osi_thread_t *btc_get_current_thread(void)
{
    return &s_btc;
}

osi_thread_t *btu_get_current_thread(void)
{
    return &s_btu;
}

bool osi_thread_post(osi_thread_t *thread, osi_thread_func_t func, void *context, int queue, uint32_t timeout)
{
    assert(thread == &s_btc || thread == &s_btu);
    assert(queue == 0 && timeout == (thread == &s_btc ? OSI_THREAD_MAX_TIMEOUT : 0));
    assert(func && !thread->callback);
    if (thread->reject)
    {
        return false;
    }
    thread->callback = func;
    thread->context = context;
    return true;
}

void *osi_malloc(size_t size)
{
    if (s_host.oom)
    {
        return NULL;
    }
    void *ptr = malloc(size);
    assert(ptr);
    ++s_host.allocations;
    return ptr;
}

void osi_free(void *ptr)
{
    assert(ptr && s_host.allocations);
    --s_host.allocations;
    free(ptr);
}

void ble_bd_profile_ready(esp_err_t result)
{
    s_host.profile = result;
}

esp_err_t ble_bd_wait_profile(void)
{
    s_host.profile = ESP_ERR_TIMEOUT;
    _drain(&s_btu);
    return s_host.profile;
}

uint8_t GATTS_SetServiceChangeMode(uint8_t mode)
{
    assert(mode == GATTS_SEND_SERVICE_CHANGE_MANUAL);
    return GATT_SUCCESS;
}

BOOLEAN GATTS_NVRegister(const tGATT_APPL_INFO *info)
{
    assert(info->p_srv_chg_callback);
    gatt_cb.cb_info = *info;
    return !s_host.register_failed;
}

void ble_bd_database_confirmed(const uint8_t *peer)
{
    assert(!memcmp(peer, (const uint8_t[])
    {
        1, 2, 3, 4, 5, 6
    }, ESP_BD_ADDR_LEN));
    ++s_host.confirmations;
}

tL2C_RCB *l2cu_find_ble_rcb_by_psm(uint16_t psm)
{
    assert(psm == BLE_STREAM_PSM);
    return s_server.psm == psm ? &s_server : NULL;
}

tL2C_CCB *l2cu_find_ccb_by_cid(tL2C_LCB *link, uint16_t cid)
{
    assert(!link && cid == CID);
    return &s_channel;
}

bool L2CA_LECocDisconnect(uint16_t cid)
{
    assert(cid == CID);
    ++s_host.disconnects;
    if (s_channel.le_coc_tx_sdu)
    {
        osi_free(s_channel.le_coc_tx_sdu);
        s_channel.le_coc_tx_sdu = NULL;
    }
    return true;
}

bool L2CA_LECocIsCongested(uint16_t cid)
{
    assert(cid == CID);
    return s_host.congested;
}

uint8_t L2CA_LECocDataWrite(uint16_t cid, BT_HDR *packet)
{
    assert(cid == CID && !packet->layer_specific && !packet->offset);
    assert(packet->len == 3 && !memcmp(packet + 1, "abc", 3));
    ++s_host.writes;
    if (s_host.leave_pending)
    {
        s_channel.le_coc_tx_sdu = packet;
    }
    else
    {
        osi_free(packet);
    }
    return s_host.write_result;
}

static void _connect_ind(uint8_t *peer, uint16_t cid, uint16_t psm, uint8_t id)
{
    (void)peer;
    (void)cid;
    (void)psm;
    (void)id;
}

static void test_configure(void)
{
    assert(ble_bd_host_configure() == ESP_ERR_NOT_FOUND);
    s_server.psm = BLE_STREAM_PSM;
    s_server.real_psm = BLE_STREAM_PSM + 1;
    s_server.api.pL2CA_ConnectInd_Cb = _connect_ind;
    assert(ble_bd_host_configure() == ESP_ERR_NOT_FOUND);
    s_server.real_psm = BLE_STREAM_PSM;
    s_server.api.pL2CA_ConnectInd_Cb = NULL;
    assert(ble_bd_host_configure() == ESP_ERR_NOT_FOUND);
    s_server.api.pL2CA_ConnectInd_Cb = _connect_ind;
    s_btu.reject = true;
    assert(ble_bd_host_configure() == ESP_FAIL);
    s_btu.reject = false;
    s_host.register_failed = true;
    assert(ble_bd_host_configure() == ESP_FAIL);
    assert(!s_server.api.pL2CA_DataInd_Cb && !s_server.api.pL2CA_CongestionStatus_Cb);
    s_host.register_failed = false;
    assert(ble_bd_host_configure() == ESP_OK);
    assert(s_server.api.pL2CA_DataInd_Cb && s_server.api.pL2CA_CongestionStatus_Cb);
}

static void test_service_changed(void)
{
    tGATTS_SRV_CHG_REQ request = {.srv_chg = {.bda = {1, 2, 3, 4, 5, 6}, .srv_changed = TRUE}};
    tGATTS_SRV_CHG_RSP response;
    assert(!gatt_cb.cb_info.p_srv_chg_callback(GATTS_SRV_CHG_CMD_READ_NUM_CLENTS, NULL, &response));
    assert(!gatt_cb.cb_info.p_srv_chg_callback(GATTS_SRV_CHG_CMD_UPDATE_CLIENT, &request, NULL));
    request.srv_chg.srv_changed = FALSE;
    s_host.oom = true;
    assert(!gatt_cb.cb_info.p_srv_chg_callback(GATTS_SRV_CHG_CMD_UPDATE_CLIENT, &request, NULL));
    s_host.oom = false;
    s_btc.reject = true;
    assert(!gatt_cb.cb_info.p_srv_chg_callback(GATTS_SRV_CHG_CMD_UPDATE_CLIENT, &request, NULL));
    s_btc.reject = false;
    assert(!s_host.allocations && !s_btc.callback && !s_host.confirmations);
    assert(gatt_cb.cb_info.p_srv_chg_callback(GATTS_SRV_CHG_CMD_UPDATE_CLIENT, &request, NULL));
    request.srv_chg.bda[0] = 0xff;
    _drain(&s_btc);
    assert(s_host.confirmations == 1 && !s_host.allocations);
}

void ble_bd_stream_event(esp_ble_l2cap_evt_t event, esp_ble_l2cap_cb_param_t *param)
{
    if (event == ESP_BLE_L2CAP_COC_DATA_RECEIVED_EVT)
    {
        assert(param->data_received.chan_handle == CID);
        assert(param->data_received.len == (s_host.events ? 0 : 3));
        assert(!memcmp(param->data_received.data, "abc", param->data_received.len));
    }
    else
    {
        assert(event == ESP_BLE_L2CAP_COC_TX_UNSTALLED_EVT && param->tx_unstalled.chan_handle == CID);
    }
    ++s_host.events;
}

static BT_HDR *_packet(uint16_t len)
{
    BT_HDR *packet = osi_malloc(sizeof(*packet) + 2 + len);
    *packet = (BT_HDR)
    {
        .len = len, .offset = 2
    };
    memcpy((uint8_t *)(packet + 1) + packet->offset, "abc", len);
    return packet;
}

static void test_callbacks(void)
{
    BT_HDR *packet = _packet(3);
    s_host.oom = true;
    s_server.api.pL2CA_DataInd_Cb(CID, packet);
    assert(s_host.allocations == 1 && s_btc.context == packet);
    _drain(&s_btc);
    s_host.oom = false;
    s_server.api.pL2CA_DataInd_Cb(CID, _packet(0));
    _drain(&s_btc);
    assert(s_host.events == 2 && !s_host.allocations);
    s_server.api.pL2CA_CongestionStatus_Cb(CID, TRUE);
    assert(!s_btc.callback);
    s_channel.chnl_state = 0;
    s_server.api.pL2CA_CongestionStatus_Cb(CID, FALSE);
    assert(!s_btc.callback);
    s_channel.chnl_state = CST_OPEN;
    s_server.api.pL2CA_CongestionStatus_Cb(CID, FALSE);
    _drain(&s_btc);
    assert(s_host.events == 3 && !s_host.disconnects);
    s_btc.reject = true;
    s_server.api.pL2CA_DataInd_Cb(CID, _packet(3));
    s_server.api.pL2CA_CongestionStatus_Cb(CID, FALSE);
    assert(s_host.disconnects == 2 && s_host.events == 3 && !s_host.allocations);
    s_btc.reject = false;
}

static void _send(void)
{
    uint8_t source[] = "abc";
    assert(ble_bd_coc_send(CID, source, 3) == ESP_OK && s_host.allocations == 1);
    source[0] = 0;
    _drain(&s_btu);
}

void l2cble_send_flow_control_credit(tL2C_CCB *channel, uint16_t credits)
{
    assert(channel == &s_channel && credits == 12);
    assert(channel->le_coc_rx_avail + channel->le_coc_rx_manual_owed == BLE_STREAM_RX_SLOTS);
}

static void test_grant(void)
{
    s_channel.le_coc_no_auto_credit = true;
    s_channel.le_coc_rx_manual_owed = 12;
    s_channel.le_coc_rx_avail = 12;
    s_btu.reject = true;
    assert(ble_bd_coc_grant(CID, 12) == ESP_ERR_NO_MEM && !s_btu.callback);
    s_btu.reject = false;
    assert(ble_bd_coc_grant(CID, 12) == ESP_OK);
    /* Four more SDUs reached BTU but the reader has not released them. */
    s_channel.le_coc_rx_manual_owed += 4;
    s_channel.le_coc_rx_avail -= 4;
    _drain(&s_btu);
    assert(s_channel.le_coc_rx_manual_owed == 4 && s_channel.le_coc_rx_avail == 20);
    const unsigned disconnects = s_host.disconnects;
    assert(ble_bd_coc_grant(CID, 5) == ESP_OK);
    _drain(&s_btu);
    assert(s_host.disconnects == disconnects + 1 && s_channel.le_coc_rx_avail == 20);
}

static void test_send(void)
{
    const unsigned disconnects = s_host.disconnects;
    s_host.write_result = L2CAP_DW_SUCCESS;
    _send();
    assert(s_host.writes == 1 && !s_host.allocations);

    const uint8_t one = 1;
    s_host.oom = true;
    assert(ble_bd_coc_send(CID, &one, 1) == ESP_ERR_NO_MEM);
    s_host.oom = false;
    s_btu.reject = true;
    assert(ble_bd_coc_send(CID, &one, 1) == ESP_FAIL);
    s_btu.reject = false;
    assert(!s_host.allocations && !s_btu.callback && s_host.disconnects == disconnects);

    s_channel.chnl_state = 0;
    _send();
    assert(!s_host.allocations && s_host.writes == 1 && s_host.disconnects == disconnects);
    s_channel.chnl_state = CST_OPEN;
    s_host.congested = true;
    _send();
    assert(s_host.writes == 1 && s_host.disconnects == disconnects + 1);
    s_host.congested = false;
    s_host.write_result = L2CAP_DW_FAILED;
    _send();
    assert(s_host.writes == 2 && s_host.disconnects == disconnects + 2);
    s_host.write_result = L2CAP_DW_SUCCESS;
    s_host.leave_pending = true;
    _send();
    assert(s_host.writes == 3 && s_host.disconnects == disconnects + 3 && !s_host.allocations);
    s_host.leave_pending = false;

    s_channel.peer_conn_cfg.credits = 0;
    _send();
    assert(s_channel.le_coc_tx_sdu && s_host.allocations == 1);
    assert(!s_channel.le_coc_tx_offset && !s_channel.le_coc_tx_len_sent);
    assert(s_host.writes == 3 && s_host.disconnects == disconnects + 3);
    L2CA_LECocDisconnect(CID);
}

int main(void)
{
    test_configure();
    test_service_changed();
    s_channel = (tL2C_CCB)
    {
        .le_coc_active = true,
        .chnl_state = CST_OPEN,
        .p_rcb = &s_server,
        .peer_conn_cfg.credits = 1,
    };
    test_callbacks();
    test_send();
    test_grant();
    assert(!s_host.allocations && !s_btc.callback && !s_btu.callback);
    return 0;
}
