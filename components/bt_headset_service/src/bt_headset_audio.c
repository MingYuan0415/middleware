#define DBG_TAG "headset_audio"
#include "mt_log.h"

#include "bt_headset_audio.h"
#include "bt_headset_pcm.h"
#include "esp_ae_rate_cvt.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <stdatomic.h>
#include <string.h>

#define PCM_FRAMES 256U
#define PCM_RING_BYTES (24U * 1024U)

typedef struct headset_audio
{
    audio_service_config_t input;
    uint8_t channels;
    esp_ae_rate_cvt_handle_t converter;
    uint32_t max_frames;
    int16_t *pcm;
    int16_t *converted;
    uint8_t *ring;
    size_t head;
    size_t used;
} headset_audio_t;

static headset_audio_t s_audio;
static StaticSemaphore_t s_lock_buffer;
static SemaphoreHandle_t s_lock;
static uint32_t s_rate;
static uint8_t s_channels;
static atomic_bool s_flush;
static atomic_uchar s_gain;
static atomic_uint s_request_id;
static uint32_t s_next_request;

void bt_headset_audio_configure(uint32_t rate, uint8_t channels)
{
    if (!s_lock)
    {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buffer);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_channels = channels;
    s_rate = rate;
    xSemaphoreGive(s_lock);
}

static esp_err_t _start_locked(const audio_service_config_t *config)
{
    const uint32_t rate = s_rate;
    s_audio.channels = s_channels;
    if (!rate || (s_audio.channels != 1 && s_audio.channels != 2))
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!config->sample_rate_hz || (config->channels != 1 && config->channels != 2) ||
            (config->bits_per_sample != 16 && config->bits_per_sample != 24 && config->bits_per_sample != 32))
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_audio.input = *config;
    const size_t frame_size = s_audio.channels * sizeof(int16_t);
    s_audio.max_frames = PCM_FRAMES;
    if (config->sample_rate_hz != rate)
    {
        esp_ae_rate_cvt_cfg_t settings =
        {
            .src_rate = config->sample_rate_hz,
            .dest_rate = rate,
            .channel = s_audio.channels,
            .bits_per_sample = 16,
            .complexity = 2,
            .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED,
        };
        if (esp_ae_rate_cvt_open(&settings, &s_audio.converter) != ESP_AE_ERR_OK ||
                esp_ae_rate_cvt_get_max_out_sample_num(s_audio.converter, PCM_FRAMES,
                        &s_audio.max_frames) != ESP_AE_ERR_OK || s_audio.max_frames > PCM_RING_BYTES / frame_size)
        {
            return ESP_ERR_NOT_SUPPORTED;
        }
        s_audio.converted = heap_caps_malloc(s_audio.max_frames * frame_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_audio.converted)
        {
            return ESP_ERR_NO_MEM;
        }
    }
    s_audio.pcm = heap_caps_malloc(PCM_FRAMES * frame_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_audio.ring = heap_caps_malloc(PCM_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_audio.pcm || !s_audio.ring)
    {
        return ESP_ERR_NO_MEM;
    }
    atomic_store(&s_flush, false);
    if (++s_next_request == 0)
    {
        ++s_next_request;
    }
    atomic_store(&s_request_id, s_next_request);
    LOG_I("music PCM %lu/%u/%u -> %lu/16/%u", (unsigned long)config->sample_rate_hz,
          config->bits_per_sample, config->channels, (unsigned long)rate, s_audio.channels);
    return ESP_OK;
}

static esp_err_t _start(const audio_service_config_t *config)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const esp_err_t result = _start_locked(config);
    xSemaphoreGive(s_lock);
    if (result == ESP_OK)
    {
        bt_headset_media_changed();
    }
    return result;
}

static void _stop(void)
{
    atomic_store(&s_request_id, 0);
    bt_headset_media_changed();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_audio.converter)
    {
        esp_ae_rate_cvt_close(s_audio.converter);
    }
    free(s_audio.ring);
    free(s_audio.converted);
    free(s_audio.pcm);
    memset(&s_audio, 0, sizeof(s_audio));
    xSemaphoreGive(s_lock);
}

static void _flush_locked(void)
{
    if (atomic_exchange(&s_flush, false))
    {
        s_audio.used = 0;
        s_audio.head = 0;
    }
}

static esp_err_t _write(void *data, size_t bytes, size_t *written, uint32_t timeout_ms)
{
    const size_t input_frame = s_audio.input.channels * (s_audio.input.bits_per_sample / 8);
    const size_t output_frame = s_audio.channels * sizeof(int16_t);
    if (bytes % input_frame)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    const uint32_t frames = bytes / input_frame > PCM_FRAMES ? PCM_FRAMES : bytes / input_frame;
    const TickType_t start = xTaskGetTickCount();
    /* Only the music lease writes. Reserve room before advancing the rate
     * converter so a backpressure timeout can retry the same input. */
    for (;;)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        _flush_locked();
        const bool room = PCM_RING_BYTES - s_audio.used >= s_audio.max_frames * output_frame;
        const bool connected = s_rate != 0;
        xSemaphoreGive(s_lock);
        if (!connected)
        {
            return ESP_ERR_INVALID_STATE;
        }
        if (room)
        {
            break;
        }
        if (timeout_ms != AUDIO_SERVICE_WAIT_FOREVER &&
                xTaskGetTickCount() - start >= pdMS_TO_TICKS(timeout_ms))
        {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    bt_headset_pcm_convert(data, s_audio.pcm, frames, s_audio.input.bits_per_sample,
                           s_audio.input.channels, s_audio.channels);
    uint32_t produced = frames;
    uint8_t *source = (uint8_t *)s_audio.pcm;
    if (s_audio.converter)
    {
        produced = s_audio.max_frames;
        if (esp_ae_rate_cvt_process(s_audio.converter, s_audio.pcm, frames,
                                    s_audio.converted, &produced) != ESP_AE_ERR_OK)
        {
            return ESP_FAIL;
        }
        source = (uint8_t *)s_audio.converted;
    }
    size_t length = produced * output_frame;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t tail = (s_audio.head + s_audio.used) % PCM_RING_BYTES;
    size_t first = PCM_RING_BYTES - tail;
    if (first > length)
    {
        first = length;
    }
    memcpy(s_audio.ring + tail, source, first);
    memcpy(s_audio.ring, source + first, length - first);
    s_audio.used += length;
    xSemaphoreGive(s_lock);
    if (written)
    {
        *written = frames * input_frame;
    }
    return ESP_OK;
}

static bool _buffered(void)
{
    if (xSemaphoreTake(s_lock, 0) != pdTRUE)
    {
        return true;
    }
    const bool pending = s_rate && s_audio.used && !atomic_load(&s_flush);
    xSemaphoreGive(s_lock);
    return pending;
}

static void _set_gain(uint8_t percent, bool muted)
{
    atomic_store(&s_gain, muted ? 0 : percent);
    bt_headset_media_changed();
}

uint32_t bt_headset_audio_request_id(void)
{
    return atomic_load(&s_request_id);
}

int32_t bt_headset_audio_read(uint8_t *data, int32_t length)
{
    /* The SBC encoder must never wait for the producer, a network request
     * or the system volume service. Flush is signaled with length == -1. */
    if (length == -1)
    {
        /* The producer may own the ring. The next reader or writer consumes
         * the request before exposing any queued audio. */
        atomic_store(&s_flush, true);
        return 0;
    }
    if (!data || length <= 0)
    {
        return 0;
    }
    size_t copied = 0;
    if (atomic_load(&s_request_id) && xSemaphoreTake(s_lock, 0) == pdTRUE)
    {
        _flush_locked();
        if (atomic_load(&s_request_id) && s_audio.used)
        {
            copied = s_audio.used < (size_t)length ? s_audio.used : (size_t)length;
            size_t first = PCM_RING_BYTES - s_audio.head;
            if (first > copied)
            {
                first = copied;
            }
            memcpy(data, s_audio.ring + s_audio.head, first);
            memcpy(data + first, s_audio.ring, copied - first);
            s_audio.used -= copied;
            s_audio.head = (s_audio.head + copied) % PCM_RING_BYTES;
        }
        xSemaphoreGive(s_lock);
        bt_headset_pcm_gain((int16_t *)data, copied / sizeof(int16_t), atomic_load(&s_gain));
    }
    memset(data + copied, 0, (size_t)length - copied);
    return length;
}

const audio_service_output_t bt_headset_output =
{
    .start = _start,
    .stop = _stop,
    .write = _write,
    .buffered = _buffered,
    .set_gain = _set_gain,
};
