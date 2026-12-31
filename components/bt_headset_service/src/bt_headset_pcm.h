#ifndef __BT_HEADSET_PCM_H__
#define __BT_HEADSET_PCM_H__

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One music writer converts a whole number of packed little-endian signed
 * PCM frames. The output always uses native signed 16-bit samples. */
void bt_headset_pcm_convert(const uint8_t *input, int16_t *output, size_t frames,
                            uint8_t bits, uint8_t input_channels, uint8_t output_channels);

/* Gain is 0..100 percent, applied when the SDK consumes the buffer. */
void bt_headset_pcm_gain(int16_t *samples, size_t count, uint8_t gain);

#ifdef __cplusplus
}
#endif

#endif /* __BT_HEADSET_PCM_H__ */
