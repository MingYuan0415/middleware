#ifndef __BLE_BLUEDROID_PORT_H__
#define __BLE_BLUEDROID_PORT_H__

#include "ble_port_ops.h"
#include "ble_bluedroid_store.h"
#include "esp_gatts_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The BTC callbacks and the port worker serialize link and channel mutations.
 * The Device Link service and stream workers query the live generation without
 * taking this lock. Never wait for a BTC completion while holding it. */
void ble_bd_lock(void);
void ble_bd_unlock(void);
void ble_bd_wake(void);
/* Under the link lock, including before authentication completes. */
bool ble_bd_link_current(uint16_t conn);
void ble_bd_gatt_ready(esp_err_t result);
void ble_bd_connected(const struct gatts_connect_evt_param *connection);
void ble_bd_disconnected(const struct gatts_disconnect_evt_param *connection);
void ble_bd_confirmed(const struct gatts_conf_evt_param *confirmation);

void ble_bd_adv_init(const ble_port_ops_t *ops);
esp_err_t ble_bd_adv_start(const ble_port_adv_config_t *config);
esp_err_t ble_bd_adv_stop(uint32_t generation);
void ble_bd_adv_connected(void);
void ble_bd_adv_event(esp_gap_ble_cb_event_t event, const esp_ble_gap_cb_param_t *param);
uint32_t ble_bd_adv_poll(void);

esp_err_t ble_bd_gatt_init(void);
esp_err_t ble_bd_send(uint16_t conn, uint16_t attr, const uint8_t *bytes, size_t length, bool confirm);
void ble_bd_restore_subscriptions(uint16_t conn, uint32_t generation);
void ble_bd_stream_detach(void);
/* Under the link lock. Return microseconds to the next rejected-channel
 * deadline, UINT64_MAX if idle, or zero to retire the ACL. */
uint64_t ble_bd_stream_poll(int64_t now);

#ifdef __cplusplus
}
#endif

#endif /* __BLE_BLUEDROID_PORT_H__ */
