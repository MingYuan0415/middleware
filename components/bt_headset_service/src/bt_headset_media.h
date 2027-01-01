#ifndef __BT_HEADSET_MEDIA_H__
#define __BT_HEADSET_MEDIA_H__

#include <stdbool.h>
#include <stdint.h>

#include "esp_a2dp_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief One AVDTP stream, driven only by the headset worker. */
typedef struct bt_headset_media
{
    esp_a2d_media_ctrl_t pending;
    uint32_t deadline;
    uint32_t paused_request;
    uint8_t failures;
    bool streaming;
    bool suspending; /**< Local SUSPEND can outlive the command retry deadline. */
} bt_headset_media_t;

/** @brief Reconcile the PCM lease and transport. Return true on start timeout. */
bool bt_headset_media_poll(bt_headset_media_t *media, uint32_t request, uint32_t now);

/** @brief Consume an acknowledgement for the outstanding media command. */
void bt_headset_media_ack(bt_headset_media_t *media, esp_a2d_media_ctrl_t command,
                          esp_a2d_media_ctrl_ack_t status, uint32_t request, uint32_t now);

/** @brief Report an audio state change. Return true only for a remote pause. */
bool bt_headset_media_state(bt_headset_media_t *media, bool streaming, uint32_t request);

#ifdef __cplusplus
}
#endif

#endif /* __BT_HEADSET_MEDIA_H__ */
