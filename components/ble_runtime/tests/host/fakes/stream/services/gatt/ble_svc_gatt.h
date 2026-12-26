#ifndef __STREAM_HOST_SVC_GATT_H__
#define __STREAM_HOST_SVC_GATT_H__

#include <stdint.h>

#define ble_svc_gatt_init() ((void)0)
void ble_svc_gatt_changed(uint16_t start, uint16_t end);

#endif /* __STREAM_HOST_SVC_GATT_H__ */
