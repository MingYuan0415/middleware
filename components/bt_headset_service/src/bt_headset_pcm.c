#include "bt_headset_pcm.h"

static int16_t _read_upper16(const uint8_t *sample, uint8_t bytes)
{
    const uint8_t *high = sample + bytes - 2;
    uint16_t raw = (uint16_t)high[0] | (uint16_t)((uint16_t)high[1] << 8);
    return (int16_t)raw;
}

static int16_t _downmix(int16_t left, int16_t right)
{
    int32_t sum = (int32_t)left + (int32_t)right;
    return (int16_t)(sum / 2);
}

void bt_headset_pcm_convert(const uint8_t *input, int16_t *output, size_t frames,
                            uint8_t bits, uint8_t input_channels, uint8_t output_channels)
{
    uint8_t sample_bytes = bits / 8;
    size_t input_stride = (size_t)input_channels * sample_bytes;

    for (size_t frame = 0; frame < frames; ++frame)
    {
        const uint8_t *source = input + frame * input_stride;
        int16_t first = _read_upper16(source, sample_bytes);
        int16_t *dest = output + frame * output_channels;

        if (input_channels == output_channels)
        {
            if (input_channels == 2)
            {
                dest[1] = _read_upper16(source + sample_bytes, sample_bytes);
            }
            dest[0] = first;
        }
        else if (input_channels == 1)
        {
            dest[0] = first;
            dest[1] = first;
        }
        else
        {
            int16_t second = _read_upper16(source + sample_bytes, sample_bytes);
            dest[0] = _downmix(first, second);
        }
    }
}

void bt_headset_pcm_gain(int16_t *samples, size_t count, uint8_t gain)
{
    if (gain == 100)
    {
        return;
    }
    if (gain == 0)
    {
        for (size_t i = 0; i < count; ++i)
        {
            samples[i] = 0;
        }
        return;
    }
    for (size_t i = 0; i < count; ++i)
    {
        int32_t scaled = (int32_t)samples[i] * gain;
        samples[i] = (int16_t)(scaled / 100);
    }
}
