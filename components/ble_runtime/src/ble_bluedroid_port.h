#ifndef __BLE_BLUEDROID_PORT_H__
#define __BLE_BLUEDROID_PORT_H__

#include "ble_port_ops.h"
#include "ble_bluedroid_store.h"
#include "esp_ble_l2cap_api.h"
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
/* GATT and CoC registration run consecutively before advertising starts. */
void ble_bd_profile_ready(esp_err_t result);
esp_err_t ble_bd_wait_profile(void);
void ble_bd_connected(const struct gatts_connect_evt_param *connection);
void ble_bd_disconnected(const struct gatts_disconnect_evt_param *connection);
void ble_bd_confirmed(const struct gatts_conf_evt_param *confirmation);
void ble_bd_database_confirmed(const uint8_t *peer);
void ble_bd_response_failed(uint16_t conn);

void ble_bd_adv_init(const ble_port_ops_t *ops);
esp_err_t ble_bd_adv_start(const ble_port_adv_config_t *config);
esp_err_t ble_bd_adv_stop(uint32_t generation);
void ble_bd_adv_connected(void);
void ble_bd_reconnect_started(void);
void ble_bd_adv_event(esp_gap_ble_cb_event_t event, const esp_ble_gap_cb_param_t *param);
uint32_t ble_bd_adv_poll(void);

esp_err_t ble_bd_gatt_init(void);
esp_err_t ble_bd_service_changed(esp_bd_addr_t peer);
esp_err_t ble_bd_send(uint16_t conn, uint16_t attr, const uint8_t *bytes, size_t length, bool confirm);
void ble_bd_restore_subscriptions(uint16_t conn, uint32_t generation);
esp_err_t ble_bd_host_configure(void);
esp_err_t ble_bd_coc_grant(uint16_t cid, uint16_t credits);
esp_err_t ble_bd_coc_send(uint16_t cid, const uint8_t *data, size_t len);
void ble_bd_stream_event(esp_ble_l2cap_evt_t event, esp_ble_l2cap_cb_param_t *param);
void ble_bd_stream_detach(void);
/* Under the link lock. Return microseconds to the next channel close
 * deadline, UINT64_MAX if idle, or zero to retire the ACL. */
uint64_t ble_bd_stream_poll(int64_t now);

#ifdef __cplusplus
}
#endif

#endif /* __BLE_BLUEDROID_PORT_H__ */
