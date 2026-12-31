#ifndef __BT_HEADSET_LIST_H__
#define __BT_HEADSET_LIST_H__

#include <stddef.h>
#include "bt_headset_service.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Compare both six-byte Bluetooth addresses. */
bool bt_headset_address_equal(const bt_headset_address_t *a, const bt_headset_address_t *b);

/** @brief Return index in the supplied fixed-size array, or -1 on a miss. */
int bt_headset_find(const bt_headset_device_t *list, uint8_t count, const bt_headset_address_t *address);

/** @brief Adopt a complete UTF-8 prefix of a remote name, replacing invalid/control bytes. */
void bt_headset_set_name(bt_headset_device_t *device, const uint8_t *bytes, size_t length);

/** @brief Update a discovered peer, keeping saved and nearby sets disjoint. */
bool bt_headset_discover(bt_headset_status_t *status, const bt_headset_device_t *peer);

/** @brief Promote peer to MRU after successful connection. Return true on eviction. */
bool bt_headset_remember(bt_headset_status_t *status, const bt_headset_device_t *peer);

/** @brief Remove one saved peer. Return true if present. */
bool bt_headset_remove(bt_headset_status_t *status, const bt_headset_address_t *address);

#ifdef __cplusplus
}
#endif

#endif /* __BT_HEADSET_LIST_H__ */
