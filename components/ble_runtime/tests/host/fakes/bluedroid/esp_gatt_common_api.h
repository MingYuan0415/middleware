#ifndef __HOST_BLUEDROID_ESP_GATT_COMMON_API_H__
#define __HOST_BLUEDROID_ESP_GATT_COMMON_API_H__

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

uint16_t esp_ble_get_sendable_packets_num(void);
esp_err_t esp_ble_gatt_set_local_mtu(uint16_t mtu);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_ESP_GATT_COMMON_API_H__ */
