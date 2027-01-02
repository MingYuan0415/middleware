#ifndef __HOST_ESP_GAP_BLE_API_H__
#define __HOST_ESP_GAP_BLE_API_H__

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_BD_ADDR_LEN 6
#define ESP_BLE_ENC_KEY_MASK 1U
#define ESP_BLE_ID_KEY_MASK 2U
#define ESP_LE_AUTH_REQ_SC_MITM_BOND 0x0dU
#define ESP_BT_STATUS_SUCCESS 0

#define ESP_IO_CAP_IO 1U
#define ESP_BLE_ONLY_ACCEPT_SPECIFIED_AUTH_ENABLE 1U
#define ESP_BLE_SEC_ENCRYPT_MITM 3U
#define ESP_BLE_SM_AUTHEN_REQ_MODE 1
#define ESP_BLE_SM_IOCAP_MODE 2
#define ESP_BLE_SM_SET_INIT_KEY 3
#define ESP_BLE_SM_SET_RSP_KEY 4
#define ESP_BLE_SM_MAX_KEY_SIZE 5
#define ESP_BLE_SM_MIN_KEY_SIZE 6
#define ESP_BLE_SM_ONLY_ACCEPT_SPECIFIED_SEC_AUTH 9

#define ADV_CHNL_ALL 0x07U
#define ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY 0U
#define BLE_ADDR_TYPE_PUBLIC 0U
#define ESP_BLE_GAP_PRI_PHY_1M 1U
#define ESP_BLE_GAP_PHY_1M 1U
#define ESP_BLE_GAP_SET_EXT_ADV_PROP_LEGACY_IND 0x13U

#define ESP_GAP_BLE_EXT_ADV_SET_PARAMS_COMPLETE_EVT 0x100
#define ESP_GAP_BLE_EXT_ADV_DATA_SET_COMPLETE_EVT 0x101
#define ESP_GAP_BLE_EXT_ADV_START_COMPLETE_EVT 0x102
#define ESP_GAP_BLE_EXT_ADV_STOP_COMPLETE_EVT 0x103
#define ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT 0x104
#define ESP_GAP_BLE_SET_PKT_LENGTH_COMPLETE_EVT 0x105
#define ESP_GAP_BLE_PHY_UPDATE_COMPLETE_EVT 0x106
#define ESP_GAP_BLE_SEC_REQ_EVT 0x107
#define ESP_GAP_BLE_NC_REQ_EVT 0x108
#define ESP_GAP_BLE_PASSKEY_REQ_EVT 0x109
#define ESP_GAP_BLE_AUTH_CMPL_EVT 0x10a
#define ESP_GAP_BLE_REMOVE_BOND_DEV_COMPLETE_EVT 0x10b

typedef int esp_bt_status_t;
typedef int esp_gap_ble_cb_event_t;
typedef int esp_ble_sm_param_t;
typedef int esp_ble_sec_act_t;
typedef uint8_t esp_bd_addr_t[ESP_BD_ADDR_LEN];

typedef struct
{
    uint8_t type;
    uint32_t interval_min;
    uint32_t interval_max;
    uint8_t channel_map;
    uint8_t own_addr_type;
    uint8_t filter_policy;
    uint8_t tx_power;
    uint8_t primary_phy;
    uint8_t secondary_phy;
} esp_ble_gap_ext_adv_params_t;

typedef struct
{
    uint8_t instance;
} esp_ble_gap_ext_adv_t;

typedef struct
{
    uint8_t ltk[16];
    uint8_t rand[8];
    uint16_t ediv;
    uint8_t sec_level;
    uint8_t key_size;
} esp_ble_penc_keys_t;

typedef struct
{
    uint8_t key_mask;
    esp_ble_penc_keys_t penc_key;
    struct
    {
        uint8_t irk[16];
        uint8_t addr_type;
        esp_bd_addr_t static_addr;
    } pid_key;
} esp_ble_bond_key_info_t;

typedef struct
{
    esp_bd_addr_t bd_addr;
    esp_ble_bond_key_info_t bond_key;
} esp_ble_bond_dev_t;

typedef struct
{
    uint16_t interval;
    uint16_t latency;
    uint16_t timeout;
} esp_gap_conn_params_t;

typedef struct
{
    esp_bd_addr_t bd_addr;
    uint32_t passkey;
} esp_ble_sec_key_notif_t;

typedef struct
{
    esp_bd_addr_t bd_addr;
    uint8_t auth_mode;
    bool success;
    uint8_t addr_type;
    uint8_t fail_reason;
} esp_ble_auth_cmpl_t;

typedef union
{
    struct
    {
        esp_bd_addr_t bd_addr;
        esp_bt_status_t status;
    } remove_bond_dev_cmpl;
    struct
    {
        esp_bt_status_t status;
    } ext_adv_set_params;
    struct
    {
        esp_bt_status_t status;
    } ext_adv_data_set;
    struct
    {
        esp_bt_status_t status;
    } ext_adv_start;
    struct
    {
        esp_bt_status_t status;
    } ext_adv_stop;
    struct
    {
        esp_bt_status_t status;
        uint16_t conn_int;
        uint16_t latency;
        uint16_t timeout;
    } update_conn_params;
    struct
    {
        esp_bt_status_t status;
        struct
        {
            uint16_t tx_len;
            uint16_t rx_len;
        } params;
    } pkt_data_length_cmpl;
    struct
    {
        esp_bt_status_t status;
        uint8_t tx_phy;
        uint8_t rx_phy;
    } phy_update;
    struct
    {
        struct
        {
            esp_bd_addr_t bd_addr;
        } ble_req;
        esp_ble_sec_key_notif_t key_notif;
        esp_ble_auth_cmpl_t auth_cmpl;
    } ble_security;
} esp_ble_gap_cb_param_t;

esp_err_t esp_ble_gap_ext_adv_set_params(
    uint8_t instance, const esp_ble_gap_ext_adv_params_t *params);
esp_err_t esp_ble_gap_config_ext_adv_data_raw(
    uint8_t instance, uint16_t length, const uint8_t *data);
esp_err_t esp_ble_gap_ext_adv_start(
    uint8_t num_adv, const esp_ble_gap_ext_adv_t *ext_adv);
esp_err_t esp_ble_gap_ext_adv_stop(
    uint8_t num_adv, const uint8_t *ext_adv_inst);

int esp_ble_get_bond_device_num(void);
esp_err_t esp_ble_get_bond_device_list(int *count, esp_ble_bond_dev_t *devices);
esp_err_t esp_ble_remove_bond_device(esp_bd_addr_t address);

esp_err_t esp_ble_gap_register_callback(
    void (*callback)(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param));
esp_err_t esp_ble_gap_set_device_name(const char *name);
esp_err_t esp_ble_gap_set_security_param(
    esp_ble_sm_param_t type, void *value, uint8_t length);
esp_err_t esp_ble_gap_security_rsp(esp_bd_addr_t bd_addr, bool accept);
esp_err_t esp_ble_gap_disconnect(esp_bd_addr_t remote_bda);
esp_err_t esp_ble_get_current_conn_params(
    esp_bd_addr_t address, esp_gap_conn_params_t *params);
esp_err_t esp_ble_gap_set_pkt_data_len(
    esp_bd_addr_t remote_bda, uint16_t tx_data_length);
esp_err_t esp_ble_confirm_reply(esp_bd_addr_t bd_addr, bool accept);
esp_err_t esp_ble_passkey_reply(
    esp_bd_addr_t bd_addr, bool accept, uint32_t passkey);
esp_err_t esp_ble_set_encryption(esp_bd_addr_t bd_addr, esp_ble_sec_act_t sec_act);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_ESP_GAP_BLE_API_H__ */
