#ifndef __DEVICE_LINK_FILE_H__
#define __DEVICE_LINK_FILE_H__

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Native display and committed Home selection, independent of SD availability. */
typedef struct device_link_wallpaper_info
{
    uint16_t width;
    uint16_t height;
    bool active;        /**< True when the photo clock is selected. */
    char filename[256]; /**< Bare DCIM filename, empty for the built-in image. */
} device_link_wallpaper_info_t;

/** @brief Application callbacks invoked on the authenticated File worker. */
typedef struct device_link_file_config
{
    void (*activity)(bool active); /**< Optional, nonblocking channel occupancy signal. */
    esp_err_t (*wallpaper_info)(device_link_wallpaper_info_t *info);
    /** Decode at native size and commit the selection. An empty name resets to built-in. */
    esp_err_t (*wallpaper_apply)(const char *filename, uint32_t generation, uint32_t revision);
} device_link_file_config_t;

/**
 * @brief Configure File Transfer v1 while the BLE host is stopped.
 * @param config Copied after file_service init. Pass NULL to drain after BLE shutdown.
 * @return ESP_OK, ESP_ERR_INVALID_ARG for missing callbacks, ESP_ERR_INVALID_STATE for
 *         late registration or ESP_ERR_TIMEOUT on drain timeout.
 */
esp_err_t device_link_file_register(const device_link_file_config_t *config);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_LINK_FILE_H__ */
