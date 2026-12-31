#ifndef __HOST_ESP_BLE_L2CAP_API_H__
#define __HOST_ESP_BLE_L2CAP_API_H__

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    ESP_BLE_L2CAP_COC_CONNECTED_EVT,
    ESP_BLE_L2CAP_COC_DISCONNECTED_EVT,
    ESP_BLE_L2CAP_COC_ACCEPT_EVT,
    ESP_BLE_L2CAP_COC_DATA_RECEIVED_EVT,
    ESP_BLE_L2CAP_COC_TX_UNSTALLED_EVT,
} esp_ble_l2cap_evt_t;

typedef struct
{
    uint16_t peer_mtu;
    uint16_t peer_mps;
} esp_ble_l2cap_chan_info_t;

typedef union
{
    struct
    {
        uint16_t conn_id;
        uint16_t chan_handle;
        uint8_t l2cap_id;
        uint16_t psm;
    } coc_accept;
    struct
    {
        uint16_t conn_id;
        uint16_t chan_handle;
        uint16_t status;
        esp_ble_l2cap_chan_info_t chan_info;
    } coc_connected;
    struct
    {
        uint16_t conn_id;
        uint16_t chan_handle;
    } coc_disconnected;
    struct
    {
        uint16_t chan_handle;
        uint16_t len;
        uint8_t *data;
    } data_received;
    struct
    {
        uint16_t chan_handle;
    } tx_unstalled;
} esp_ble_l2cap_cb_param_t;

typedef void (*esp_ble_l2cap_cb_t)(esp_ble_l2cap_evt_t event,
                                   esp_ble_l2cap_cb_param_t *param);

esp_err_t esp_ble_l2cap_register_callback(esp_ble_l2cap_cb_t callback);
esp_err_t esp_ble_l2cap_init(void);
esp_err_t esp_ble_l2cap_deinit(void);
esp_err_t esp_ble_l2cap_create_server(uint16_t psm, uint16_t mtu);
esp_err_t esp_ble_l2cap_delete_server(uint16_t psm);
esp_err_t esp_ble_l2cap_accept(uint16_t conn_id, uint8_t l2cap_id,
                               uint16_t chan_handle, bool accept, uint16_t mtu);
esp_err_t esp_ble_l2cap_set_auto_credit(uint16_t cid, bool enable);
esp_err_t esp_ble_l2cap_disconnect(uint16_t cid);
esp_err_t esp_ble_l2cap_recv_ready(uint16_t cid);
esp_err_t esp_ble_l2cap_send(uint16_t cid, uint8_t *data, uint16_t len);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_ESP_BLE_L2CAP_API_H__ */
