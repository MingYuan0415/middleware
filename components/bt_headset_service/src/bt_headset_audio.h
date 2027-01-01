#ifndef __BT_HEADSET_AUDIO_H__
#define __BT_HEADSET_AUDIO_H__

#include "audio_service.h"

#ifdef __cplusplus
extern "C" {
#endif

extern const audio_service_output_t bt_headset_output;
void bt_headset_audio_configure(uint32_t rate, uint8_t channels);
int32_t bt_headset_audio_read(uint8_t *data, int32_t length);
/** @brief Current PCM lease, or zero while released. */
uint32_t bt_headset_audio_request_id(void);
void bt_headset_media_changed(void);

#ifdef __cplusplus
}
#endif

#endif /* __BT_HEADSET_AUDIO_H__ */
