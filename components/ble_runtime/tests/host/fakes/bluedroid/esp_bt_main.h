#ifndef __HOST_BLUEDROID_ESP_BT_MAIN_H__
#define __HOST_BLUEDROID_ESP_BT_MAIN_H__

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_BLUEDROID_STATUS_INITIALIZED 1
#define ESP_BLUEDROID_STATUS_ENABLED 2

typedef int esp_bluedroid_config_t;
#define BT_BLUEDROID_INIT_CONFIG_DEFAULT() 0
#define esp_bluedroid_init_with_cfg(config) ((void)(config), ESP_OK)
#define esp_bluedroid_enable() ESP_OK
#define esp_bluedroid_disable() ESP_OK
#define esp_bluedroid_deinit() ESP_OK
#define esp_bluedroid_get_status() ESP_BLUEDROID_STATUS_ENABLED

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_ESP_BT_MAIN_H__ */
