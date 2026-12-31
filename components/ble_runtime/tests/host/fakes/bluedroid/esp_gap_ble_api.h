#ifndef __HOST_ESP_GAP_BLE_API_H__
#define __HOST_ESP_GAP_BLE_API_H__

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_BD_ADDR_LEN 6
#define ESP_BLE_ENC_KEY_MASK 1U
#define ESP_BLE_ID_KEY_MASK 2U
#define ESP_LE_AUTH_REQ_SC_MITM_BOND 0x0dU
#define ESP_BT_STATUS_SUCCESS 0

typedef int esp_bt_status_t;
typedef int esp_gap_ble_cb_event_t;
typedef uint8_t esp_bd_addr_t[ESP_BD_ADDR_LEN];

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
    esp_bd_addr_t bd_addr;
    uint8_t auth_mode;
} esp_ble_auth_cmpl_t;

typedef union
{
    struct
    {
        esp_bd_addr_t bd_addr;
        esp_bt_status_t status;
    } remove_bond_dev_cmpl;
} esp_ble_gap_cb_param_t;

int esp_ble_get_bond_device_num(void);
esp_err_t esp_ble_get_bond_device_list(int *count, esp_ble_bond_dev_t *devices);
esp_err_t esp_ble_remove_bond_device(esp_bd_addr_t address);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_ESP_GAP_BLE_API_H__ */
