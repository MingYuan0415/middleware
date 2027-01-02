#ifndef __HOST_BLUEDROID_ESP_BT_H__
#define __HOST_BLUEDROID_ESP_BT_H__

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_BT_MODE_BTDM 3
#define ESP_BT_CONTROLLER_STATUS_INITED 1
#define ESP_BT_CONTROLLER_STATUS_ENABLED 2

typedef int esp_bt_controller_config_t;
#define BT_CONTROLLER_INIT_CONFIG_DEFAULT() 0
#define esp_bt_controller_init(config) ((void)(config), ESP_OK)
#define esp_bt_controller_enable(mode) ESP_OK
#define esp_bt_controller_disable() ESP_OK
#define esp_bt_controller_deinit() ESP_OK
#define esp_bt_controller_get_status() ESP_BT_CONTROLLER_STATUS_ENABLED

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_ESP_BT_H__ */
