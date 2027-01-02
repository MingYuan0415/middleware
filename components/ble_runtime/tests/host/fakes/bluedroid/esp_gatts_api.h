#ifndef __HOST_BLUEDROID_ESP_GATTS_API_H__
#define __HOST_BLUEDROID_ESP_GATTS_API_H__

#include <stdint.h>
#include <stdbool.h>
#include "esp_gap_ble_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_UUID_LEN_16 2
#define ESP_UUID_LEN_128 16
#define ESP_GATT_MAX_ATTR_LEN 517
#define ESP_GATT_IF_NONE 0xff

#define ESP_GATT_UUID_PRI_SERVICE 0x2800
#define ESP_GATT_UUID_CHAR_DECLARE 0x2803
#define ESP_GATT_UUID_CHAR_CLIENT_CONFIG 0x2902

typedef uint8_t esp_gatt_if_t;

typedef enum
{
    ESP_GATT_OK = 0,
    ESP_GATT_INVALID_HANDLE = 0x01,
    ESP_GATT_INSUF_AUTHENTICATION = 0x05,
    ESP_GATT_REQ_NOT_SUPPORTED = 0x06,
    ESP_GATT_INVALID_OFFSET = 0x07,
    ESP_GATT_INVALID_ATTR_LEN = 0x0d,
    ESP_GATT_INSUF_RESOURCE = 0x11,
    ESP_GATT_CONN_UNKNOWN = 0,
    ESP_GATT_CONN_TIMEOUT = 8,
    ESP_GATT_CONN_TERMINATE_LOCAL_HOST = 22,
    ESP_GATT_CONN_LMP_TIMEOUT = 34,
    ESP_HCI_ERR_TERM_DUE_TO_MIC_FAIL = 0x3d,
    ESP_GATT_BUSY = 0x84,
    ESP_GATT_CONGESTED = 0x8f,
    ESP_GATT_CCC_CFG_ERR = 0xfd,
} esp_gatt_status_t;

typedef enum
{
    ESP_GATT_RSP_BY_APP = 0,
    ESP_GATT_AUTO_RSP = 1,
} esp_gatt_auto_rsp_en;

typedef enum
{
    ESP_GATT_PERM_READ = 0x01,
    ESP_GATT_PERM_READ_ENC_MITM = 0x04,
    ESP_GATT_PERM_WRITE = 0x10,
    ESP_GATT_PERM_WRITE_ENC_MITM = 0x40,
} esp_gatt_perm_t;

typedef enum
{
    ESP_GATT_CHAR_PROP_BIT_READ = 0x02,
    ESP_GATT_CHAR_PROP_BIT_WRITE_NR = 0x04,
    ESP_GATT_CHAR_PROP_BIT_WRITE = 0x08,
    ESP_GATT_CHAR_PROP_BIT_NOTIFY = 0x10,
    ESP_GATT_CHAR_PROP_BIT_INDICATE = 0x20,
} esp_gatt_char_prop_t;

typedef struct
{
    uint8_t auto_rsp;
} esp_attr_control_t;

typedef struct
{
    uint16_t uuid_length;
    uint8_t *uuid_p;
    uint16_t perm;
    uint16_t max_length;
    uint16_t length;
    uint8_t *value;
} esp_attr_desc_t;

typedef struct
{
    esp_attr_control_t attr_control;
    esp_attr_desc_t att_desc;
} esp_gatts_attr_db_t;

typedef struct
{
    struct
    {
        uint16_t handle;
        uint16_t len;
        uint8_t value[ESP_GATT_MAX_ATTR_LEN];
    } attr_value;
} esp_gatt_rsp_t;

typedef enum
{
    ESP_GATTS_REG_EVT = 0,
    ESP_GATTS_READ_EVT = 1,
    ESP_GATTS_WRITE_EVT = 2,
    ESP_GATTS_EXEC_WRITE_EVT = 3,
    ESP_GATTS_MTU_EVT = 4,
    ESP_GATTS_CONF_EVT = 5,
    ESP_GATTS_START_EVT = 12,
    ESP_GATTS_CONNECT_EVT = 14,
    ESP_GATTS_DISCONNECT_EVT = 15,
    ESP_GATTS_CREAT_ATTR_TAB_EVT = 22,
} esp_gatts_cb_event_t;

struct gatts_connect_evt_param
{
    uint16_t conn_id;
    esp_bd_addr_t remote_bda;
    uint8_t ble_addr_type;
};

struct gatts_disconnect_evt_param
{
    uint16_t conn_id;
    esp_bd_addr_t remote_bda;
    esp_gatt_status_t reason;
};

struct gatts_conf_evt_param
{
    uint16_t conn_id;
    uint16_t handle;
    uint16_t len;
    uint8_t *value;
    esp_gatt_status_t status;
};

struct gatts_reg_evt_param
{
    esp_gatt_status_t status;
};

struct gatts_add_attr_tab_evt_param
{
    esp_gatt_status_t status;
    uint8_t svc_inst_id;
    uint16_t num_handle;
    uint16_t *handles;
};

struct gatts_start_evt_param
{
    esp_gatt_status_t status;
};

struct gatts_mtu_evt_param
{
    uint16_t conn_id;
    uint16_t mtu;
};

struct gatts_read_evt_param
{
    uint16_t conn_id;
    uint32_t trans_id;
    uint16_t handle;
    uint16_t offset;
};

struct gatts_write_evt_param
{
    uint16_t conn_id;
    uint32_t trans_id;
    uint16_t handle;
    uint16_t offset;
    uint16_t len;
    uint8_t *value;
    bool need_rsp;
    bool is_prep;
};

struct gatts_exec_write_evt_param
{
    uint16_t conn_id;
    uint32_t trans_id;
};

typedef union
{
    struct gatts_reg_evt_param reg;
    struct gatts_add_attr_tab_evt_param add_attr_tab;
    struct gatts_start_evt_param start;
    struct gatts_connect_evt_param connect;
    struct gatts_disconnect_evt_param disconnect;
    struct gatts_mtu_evt_param mtu;
    struct gatts_read_evt_param read;
    struct gatts_write_evt_param write;
    struct gatts_exec_write_evt_param exec_write;
    struct gatts_conf_evt_param conf;
} esp_ble_gatts_cb_param_t;

typedef void (*esp_gatts_cb_t)(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if,
                               esp_ble_gatts_cb_param_t *param);

esp_err_t esp_ble_gatts_register_callback(esp_gatts_cb_t callback);
esp_err_t esp_ble_gatts_app_register(uint16_t app_id);
esp_err_t esp_ble_gatts_create_attr_tab(const esp_gatts_attr_db_t *gatts_attr_db,
                                        esp_gatt_if_t gatts_if, uint16_t max_nb_attr,
                                        uint8_t srvc_inst_id);
esp_err_t esp_ble_gatts_start_service(uint16_t service_handle);
esp_err_t esp_ble_gatts_send_service_change_indication(esp_gatt_if_t gatts_if, esp_bd_addr_t remote_bda);
esp_err_t esp_ble_gatts_send_response(esp_gatt_if_t gatts_if, uint16_t conn_id,
                                      uint32_t trans_id, esp_gatt_status_t status,
                                      esp_gatt_rsp_t *rsp);
esp_err_t esp_ble_gatts_send_indicate(esp_gatt_if_t gatts_if, uint16_t conn_id,
                                      uint16_t attr_handle, uint16_t value_len,
                                      uint8_t *value, bool need_confirm);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_ESP_GATTS_API_H__ */
