#ifndef __DEVICE_LINK_FILE_H__
#define __DEVICE_LINK_FILE_H__

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Configure the File Transfer v1 handler while the BLE host is stopped.
 * @param enabled Install after file_service init, or clear after BLE shutdown.
 * @return ESP_OK or ESP_ERR_INVALID_STATE on late registration, ESP_ERR_TIMEOUT on drain timeout.
 */
esp_err_t device_link_file_register(bool enabled);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_LINK_FILE_H__ */
