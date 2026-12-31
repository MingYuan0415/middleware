#ifndef __ESP_A2DP_API_H__
#define __ESP_A2DP_API_H__

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    ESP_A2D_MEDIA_CTRL_NONE = 0,
    ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY,
    ESP_A2D_MEDIA_CTRL_START,
    ESP_A2D_MEDIA_CTRL_SUSPEND
} esp_a2d_media_ctrl_t;

typedef enum
{
    ESP_A2D_MEDIA_CTRL_ACK_SUCCESS = 0,
    ESP_A2D_MEDIA_CTRL_ACK_FAILURE,
    ESP_A2D_MEDIA_CTRL_ACK_BUSY
} esp_a2d_media_ctrl_ack_t;

esp_err_t esp_a2d_media_ctrl(esp_a2d_media_ctrl_t ctrl);

#ifdef __cplusplus
}
#endif

#endif /* __ESP_A2DP_API_H__ */
