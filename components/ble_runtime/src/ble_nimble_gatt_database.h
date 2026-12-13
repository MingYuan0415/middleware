#ifndef __BLE_NIMBLE_GATT_DATABASE_H__
#define __BLE_NIMBLE_GATT_DATABASE_H__

#include "esp_err.h"
#include "host/ble_gatt.h"

#ifdef __cplusplus
extern "C" {
#endif

void ble_nimble_gatt_handle_registered(struct ble_gatt_register_ctxt *context, void *arg);
esp_err_t ble_nimble_gatt_database_register(ble_gatt_access_fn *access);

#ifdef __cplusplus
}
#endif

#endif /* __BLE_NIMBLE_GATT_DATABASE_H__ */
