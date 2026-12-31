#include <assert.h>
#include <stdint.h>
#include "bt_headset_pcm.h"

int main(void)
{
    int16_t out[8];
    uint8_t pcm16[] = {0x00, 0x80, 0xFF, 0x7F, 0x00, 0x00, 0x00, 0x00};
    bt_headset_pcm_convert(pcm16, out, 2, 16, 2, 2);
    assert(out[0] == INT16_MIN && out[1] == INT16_MAX);
    assert(out[2] == 0 && out[3] == 0);

    uint8_t pcm24[1 + 6] = {0xA5, 0x00, 0x00, 0x80, 0xFF, 0xFF, 0x7F};
    bt_headset_pcm_convert(pcm24 + 1, out, 2, 24, 1, 2);
    assert(out[0] == INT16_MIN && out[1] == INT16_MIN);
    assert(out[2] == INT16_MAX && out[3] == INT16_MAX);

    uint8_t pcm32[1 + 8] = {0x5A, 0x00, 0x00, 0x00, 0x80, 0xFF, 0xFF, 0xFF, 0x7F};
    bt_headset_pcm_convert(pcm32 + 1, out, 2, 32, 1, 1);
    assert(out[0] == INT16_MIN && out[1] == INT16_MAX);

    uint8_t stereo16[] =
    {
        0x03, 0x00, 0x00, 0x00,
        0xFD, 0xFF, 0x00, 0x00,
        0x00, 0x80, 0xFF, 0x7F,
        0xFF, 0x7F, 0xFF, 0x7F
    };
    bt_headset_pcm_convert(stereo16, out, 4, 16, 2, 1);
    assert(out[0] == 1 && out[1] == -1);
    assert(out[2] == 0 && out[3] == INT16_MAX);

    uint8_t dummy = 0;
    int16_t untouched = 0x1234;
    bt_headset_pcm_convert(&dummy, &untouched, 0, 24, 2, 1);
    assert(untouched == 0x1234);

    int16_t gain_samples[] = {INT16_MIN, INT16_MAX, 101, -101, 1, -1};
    bt_headset_pcm_gain(gain_samples, 6, 100);
    assert(gain_samples[0] == INT16_MIN && gain_samples[1] == INT16_MAX);
    bt_headset_pcm_gain(gain_samples, 6, 50);
    assert(gain_samples[0] == -16384 && gain_samples[1] == 16383);
    assert(gain_samples[2] == 50 && gain_samples[3] == -50);
    assert(gain_samples[4] == 0 && gain_samples[5] == 0);
    bt_headset_pcm_gain(gain_samples, 6, 0);
    for (size_t i = 0; i < 6; ++i)
    {
        assert(gain_samples[i] == 0);
    }

    int16_t zero_gain_count = 42;
    bt_headset_pcm_gain(&zero_gain_count, 0, 25);
    assert(zero_gain_count == 42);

    return 0;
}
