#ifndef __HOST_BT_HEADSET_RATE_CVT_H__
#define __HOST_BT_HEADSET_RATE_CVT_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_AE_ERR_OK 0
#define ESP_AE_RATE_CVT_PERF_TYPE_SPEED 0

typedef void *esp_ae_rate_cvt_handle_t;
typedef struct esp_ae_rate_cvt_cfg
{
    uint32_t src_rate;
    uint32_t dest_rate;
    uint8_t channel;
    uint8_t bits_per_sample;
    uint8_t complexity;
    uint8_t perf_type;
} esp_ae_rate_cvt_cfg_t;

/* Exercise native-rate PCM and the converter failure cleanup path. */
static inline int esp_ae_rate_cvt_open(esp_ae_rate_cvt_cfg_t *cfg, esp_ae_rate_cvt_handle_t *handle)
{
    (void)cfg;
    (void)handle;
    return -1;
}

#define esp_ae_rate_cvt_get_max_out_sample_num(handle, frames, max_frames) (-1)
#define esp_ae_rate_cvt_process(handle, pcm, frames, converted, produced) (-1)
#define esp_ae_rate_cvt_close(handle) ((void)0)

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BT_HEADSET_RATE_CVT_H__ */
