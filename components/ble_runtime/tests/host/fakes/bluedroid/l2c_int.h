#ifndef __HOST_BLUEDROID_L2C_INT_H__
#define __HOST_BLUEDROID_L2C_INT_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define L2CAP_DW_FAILED 0
#define L2CAP_DW_SUCCESS 1
#define CST_OPEN 1

typedef struct
{
    uint16_t event;
    uint16_t len;
    uint16_t offset;
    uint16_t layer_specific;
} BT_HDR;

typedef struct
{
    uint16_t psm;
    uint16_t real_psm;
    struct
    {
        void (*pL2CA_ConnectInd_Cb)(uint8_t *, uint16_t, uint16_t, uint8_t);
        void (*pL2CA_DataInd_Cb)(uint16_t, BT_HDR *);
        void (*pL2CA_CongestionStatus_Cb)(uint16_t, bool);
    } api;
} tL2C_RCB;

typedef struct
{
    bool le_coc_active;
    bool le_coc_no_auto_credit;
    uint16_t le_coc_rx_manual_owed;
    uint16_t le_coc_rx_avail;
    uint8_t chnl_state;
    tL2C_RCB *p_rcb;
    struct
    {
        uint16_t credits;
    } peer_conn_cfg;
    BT_HDR *le_coc_tx_sdu;
    uint16_t le_coc_tx_offset;
    bool le_coc_tx_len_sent;
} tL2C_CCB;

typedef struct l2c_lcb tL2C_LCB;
tL2C_RCB *l2cu_find_ble_rcb_by_psm(uint16_t psm);
tL2C_CCB *l2cu_find_ccb_by_cid(tL2C_LCB *link, uint16_t cid);
void l2cble_send_flow_control_credit(tL2C_CCB *channel, uint16_t credits);
bool L2CA_LECocDisconnect(uint16_t cid);
bool L2CA_LECocIsCongested(uint16_t cid);
uint8_t L2CA_LECocDataWrite(uint16_t cid, BT_HDR *packet);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_L2C_INT_H__ */
