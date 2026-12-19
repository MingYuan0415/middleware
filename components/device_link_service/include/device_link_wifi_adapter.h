#ifndef __DEVICE_LINK_WIFI_ADAPTER_H__
#define __DEVICE_LINK_WIFI_ADAPTER_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "device_link_v1.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Install the product compatibility firmware triple for GET_INFO. */
void device_link_wifi_adapter_set_firmware(uint8_t major, uint8_t minor,
        uint8_t patch);

/** @brief Fill GET_INFO firmware fields from the installed product version. */
void device_link_wifi_adapter_fill_info(device_link_v1_info_t *info, void *arg);

/** @brief Submit one admitted Device Link operation to connectivity_manager. */
device_link_v1_status_t device_link_wifi_adapter_submit(
    device_link_v1_operation_t operation,
    const device_link_v1_credentials_t *credentials,
    uint32_t operation_id, void *arg);

esp_err_t device_link_wifi_adapter_bridge_start(void);
/**
 * @brief Detach the subscription, retaining the operation for this boot.
 * @param timeout_ms Remaining time to drain publisher callbacks.
 * @return ESP_OK once drained, or an error allowing a later retry.
 */
esp_err_t device_link_wifi_adapter_bridge_stop(uint32_t timeout_ms);

/** @brief Retry a retained Wi-Fi terminal completion from the owner task. */
void device_link_wifi_adapter_tick(void);

/** @brief Return the next retry delay for a retained terminal, or UINT32_MAX. */
uint32_t device_link_wifi_adapter_next_wait_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_LINK_WIFI_ADAPTER_H__ */
