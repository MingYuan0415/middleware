#ifndef __BLE_BLUEDROID_STORE_H__
#define __BLE_BLUEDROID_STORE_H__

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_gap_ble_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A stored phone is admitted only after the SDK and the local confirmation
 * record agree. Classic keys are owned by the headset service. */
esp_err_t ble_bd_store_init(void);
bool ble_bd_store_bound(void);
bool ble_bd_store_matches(const uint8_t address[6]);
esp_err_t ble_bd_store_verify(const esp_ble_auth_cmpl_t *auth, bool fresh);
esp_err_t ble_bd_store_clear(void);
esp_err_t ble_bd_store_reset(void);
esp_err_t ble_bd_store_cleanup(void);
void ble_bd_store_removed(const esp_ble_gap_cb_param_t *param);
uint32_t ble_bd_store_subscriptions(void);
esp_err_t ble_bd_store_subscribe(uint32_t flags);
bool ble_bd_repair_needed(void);

#ifdef __cplusplus
}
#endif

#endif /* __BLE_BLUEDROID_STORE_H__ */
