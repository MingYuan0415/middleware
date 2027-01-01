#define DBG_TAG "music_stream"
#include "mt_log.h"

#include "music_service_internal.h"
#include "music_stream_format.h"

#include "audio_service.h"
#include "music_stream_source.h"
#include "esp_heap_caps.h"
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    #include "music_http.h"
    #include "esp_timer.h"
#endif
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MUSIC_STREAM_QUEUE_DEPTH 4U
#define MUSIC_STREAM_PCM_BYTES 16384U
#define MUSIC_STREAM_PCM_MAX_BYTES (256U * 1024U)
#define MUSIC_STREAM_EVENT_STATE_CHANGED (1U << 0)

typedef struct music_stream_command
{
    char url[MUSIC_SERVICE_URL_BYTES];
    uint32_t duration_ms;
    uint32_t generation;
} music_stream_command_t;

typedef struct music_stream_runtime
{
    bool initialized;
    bool decoders_registered;
    QueueHandle_t queue;
    TaskHandle_t task;
    music_stream_io_t io;
    SemaphoreHandle_t audio_lock;
    music_stream_status_t status;
    audio_service_config_t default_audio;
    audio_service_lease_t lease;
    _Atomic(const audio_service_output_t *) active_output;
    bool lease_held;
    atomic_bool pause;
    atomic_bool audio_released;
    atomic_bool shutdown;
    atomic_bool exited;
    atomic_uint play_generation;
    atomic_uint cancel_generation;
    atomic_int public_state;
} music_stream_runtime_t;

/* Routing may change before the first track lazily creates the decoder. */
static _Atomic(const audio_service_output_t *) s_output;
static atomic_uint s_hold_generation;
static atomic_bool s_output_changed;
static music_stream_runtime_t s_stream;

static void _stream_set_status(music_playback_state_t state,
                               music_service_failure_t failure)
{
    if (xSemaphoreTake(s_stream.io.lock, portMAX_DELAY) == pdTRUE)
    {
        /* A read or codec open can finish just after the control task paused. */
        if ((state == MUSIC_PLAYBACK_PLAYING || state == MUSIC_PLAYBACK_BUFFERING) &&
                atomic_load(&s_stream.pause))
        {
            state = MUSIC_PLAYBACK_PAUSED;
        }
        atomic_store_explicit(&s_stream.public_state, (int)state, memory_order_release);
        s_stream.status.state = state;
        s_stream.status.failure = failure;
        (void)xSemaphoreGive(s_stream.io.lock);
    }
}

static void _stream_update_position(uint32_t position_ms)
{
    if (s_stream.io.lock == NULL)
    {
        return;
    }
    if (xSemaphoreTake(s_stream.io.lock, portMAX_DELAY) == pdTRUE)
    {
        s_stream.status.position_ms = position_ms;
        (void)xSemaphoreGive(s_stream.io.lock);
    }
}

static esp_err_t _stream_open_audio(uint32_t sample_rate, uint8_t bits,
                                    uint8_t channels)
{
    if (s_stream.audio_lock == NULL ||
            xSemaphoreTake(s_stream.audio_lock, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    atomic_store(&s_output_changed, false);
    const audio_service_output_t *output = atomic_load(&s_output);
    if (atomic_load_explicit(&s_stream.pause, memory_order_acquire))
    {
        (void)xSemaphoreGive(s_stream.audio_lock);
        return ESP_ERR_INVALID_STATE;
    }
    audio_service_config_t config =
    {
        .sample_rate_hz = sample_rate,
        .bits_per_sample = bits,
        .channels = channels,
        .mclk_multiple = bits == 24U ? 384U : 256U,
    };
    esp_err_t result;
    if (output)
    {
        result = audio_service_acquire_output(output, &config, &s_stream.lease);
    }
    else
    {
        result = audio_service_configure(&config);
        if (result == ESP_OK)
        {
            result = audio_service_acquire(AUDIO_SERVICE_SESSION_PLAYBACK, &s_stream.lease);
            if (result != ESP_OK)
            {
                (void)audio_service_configure(&s_stream.default_audio);
            }
        }
    }
    if (result == ESP_OK)
    {
        s_stream.active_output = output;
        s_stream.lease_held = true;
        atomic_store(&s_stream.audio_released, false);
    }
    (void)xSemaphoreGive(s_stream.audio_lock);
    return result;
}

/* Called with audio_lock held. The BSP default is restored after every
 * released playback lease so the next consumer (for example Flybirds at
 * 16 kHz) starts from the product configuration rather than the stream rate. */
static esp_err_t _stream_close_audio_locked(void)
{
    esp_err_t result = ESP_OK;
    if (s_stream.lease_held)
    {
        result = audio_service_release(s_stream.lease);
        if (result != ESP_OK)
        {
            LOG_E("audio lease release failed: %s",
                  esp_err_to_name(result));
            return result;
        }
        s_stream.lease_held = false;
        if (!s_stream.active_output)
        {
            (void)audio_service_configure(&s_stream.default_audio);
        }
        s_stream.active_output = NULL;
    }
    return ESP_OK;
}

static esp_err_t _stream_close_audio(bool drain)
{
    if (s_stream.audio_lock == NULL ||
            xSemaphoreTake(s_stream.audio_lock, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    /* A successful write transfers ownership to the output ring. At EOF
     * let the sink consume the tail. Pause and cancellation still cut in. */
    const audio_service_output_t *output = atomic_load(&s_stream.active_output);
    if (drain && output && output->buffered)
    {
        const TickType_t start = xTaskGetTickCount();
        while (!atomic_load(&s_stream.io.stop) && !atomic_load(&s_stream.pause) &&
                !atomic_load(&s_output_changed) && output->buffered() &&
                xTaskGetTickCount() - start < pdMS_TO_TICKS(1000))
        {
            vTaskDelay(1);
        }
    }
    const esp_err_t result = _stream_close_audio_locked();
    (void)xSemaphoreGive(s_stream.audio_lock);
    return result;
}

/* User pause must not keep the exclusive audio lease: another application
 * may open the codec while the music stream is paused. The stream task
 * reopens it with the saved PCM format on resume. */
static esp_err_t _stream_pause_audio(bool only_if_paused)
{
    if (s_stream.audio_lock == NULL ||
            xSemaphoreTake(s_stream.audio_lock, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = ESP_OK;
    if (s_stream.lease_held && (!only_if_paused || atomic_load(&s_stream.pause)))
    {
        result = _stream_close_audio_locked();
        if (result == ESP_OK)
        {
            atomic_store_explicit(&s_stream.audio_released, true,
                                  memory_order_release);
        }
    }
    (void)xSemaphoreGive(s_stream.audio_lock);
    return result;
}

/* Keep both the pending compressed block and the partially written PCM
 * alive while the control task releases the lease for another application. */
static bool _stream_wait_for_resume(void)
{
    while (atomic_load(&s_stream.pause) && !atomic_load(&s_stream.io.stop))
    {
        xEventGroupWaitBits(s_stream.io.events, MUSIC_STREAM_EVENT_STATE_CHANGED,
                            pdTRUE, pdFALSE, portMAX_DELAY);
    }
    return !atomic_load(&s_stream.io.stop);
}

static void _stream_play_url(const char *url, uint32_t duration_ms,
                             uint32_t generation)
{
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    int64_t started = esp_timer_get_time();
    int64_t first_pcm = 0;
    int64_t last_pcm = 0;
    uint32_t max_decode_us = 0;
    uint32_t max_gap_us = 0;
#endif
    bool failed = false;
    music_service_failure_t failure_reason = MUSIC_SERVICE_FAILURE_NONE;
    music_stream_source_t source = {.io = &s_stream.io};
    esp_audio_simple_dec_handle_t decoder = NULL;
    uint8_t *input = NULL;
    uint8_t *pcm = NULL;
    size_t pcm_size = MUSIC_STREAM_PCM_BYTES;
    bool audio_ready = false;
    uint64_t played_bytes = 0U;
    uint32_t sample_rate = 44100U;
    uint8_t channels = 2U;
    uint8_t source_bits = 16U;
    bool convert_24_to_16 = false;

    xSemaphoreTake(s_stream.io.lock, portMAX_DELAY);
    const music_playback_state_t state = _music_stream_start_state(generation,
        atomic_load(&s_stream.cancel_generation), atomic_load(&s_hold_generation));
    if (state == MUSIC_PLAYBACK_IDLE)
    {
        xSemaphoreGive(s_stream.io.lock);
        return;
    }
    atomic_store(&s_stream.pause, state == MUSIC_PLAYBACK_PAUSED);
    s_stream.status = (music_stream_status_t)
    {
        .state = state,
        .duration_ms = duration_ms,
        .generation = generation,
    };
    atomic_store(&s_stream.public_state, s_stream.status.state);
    xSemaphoreGive(s_stream.io.lock);
    if (!_stream_wait_for_resume())
    {
        goto cleanup;
    }
    failure_reason = music_stream_source_open(&source, url, duration_ms);
    if (atomic_load(&s_stream.io.stop))
    {
        goto cleanup;
    }
    if (failure_reason != MUSIC_SERVICE_FAILURE_NONE)
    {
        failed = true;
        _stream_set_status(MUSIC_PLAYBACK_ERROR, failure_reason);
        goto cleanup;
    }

    const esp_audio_simple_dec_type_t type = _music_stream_is_flac(url) ?
        ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC : ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    esp_audio_simple_dec_cfg_t decoder_config =
    {
        .dec_type = type,
    };
    const esp_audio_err_t open_result = esp_audio_simple_dec_open(&decoder_config, &decoder);
    if (open_result != ESP_AUDIO_ERR_OK)
    {
        LOG_E("decoder open failed err=%d type=%d internal=%u dma_block=%u psram=%u",
              (int)open_result, (int)decoder_config.dec_type,
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
              (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        _stream_set_status(MUSIC_PLAYBACK_ERROR,
                           MUSIC_SERVICE_FAILURE_DECODE);
        failure_reason = MUSIC_SERVICE_FAILURE_DECODE;
        failed = true;
        goto cleanup;
    }

    input = heap_caps_malloc(MUSIC_STREAM_READ_BYTES,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    pcm = heap_caps_malloc(pcm_size,
                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (input == NULL || pcm == NULL)
    {
        _stream_set_status(MUSIC_PLAYBACK_ERROR,
                           MUSIC_SERVICE_FAILURE_INTERNAL);
        failure_reason = MUSIC_SERVICE_FAILURE_INTERNAL;
        failed = true;
        goto cleanup;
    }

    while (_stream_wait_for_resume())
    {
        if (music_stream_source_empty(&source))
        {
            _stream_set_status(MUSIC_PLAYBACK_BUFFERING, MUSIC_SERVICE_FAILURE_NONE);
        }
        const int read_length = music_stream_source_read(&source, input);
        if (atomic_load(&s_stream.io.stop))
        {
            break;
        }
        if (read_length < 0)
        {
            const bool done = atomic_load(&source.done);
            failure_reason = done && source.failure != MUSIC_SERVICE_FAILURE_NONE ?
                             source.failure : MUSIC_SERVICE_FAILURE_NETWORK;
            LOG_E("audio transfer failed, playback generation=%u", (unsigned)generation);
            _stream_set_status(MUSIC_PLAYBACK_ERROR, failure_reason);
            failed = true;
            break;
        }
        if (read_length == 0)
        {
            break;
        }
        if (!_stream_wait_for_resume())
        {
            break;
        }
        _stream_set_status(MUSIC_PLAYBACK_PLAYING, MUSIC_SERVICE_FAILURE_NONE);
        esp_audio_simple_dec_raw_t raw =
        {
            .buffer = input,
            .len = (uint32_t)read_length,
            .eos = source.eof,
        };
        bool fatal = false;
        uint32_t stalled_calls = 0U;
        while (raw.len > 0U &&
                !atomic_load_explicit(&s_stream.io.stop, memory_order_acquire))
        {
            esp_audio_simple_dec_out_t output =
            {
                .buffer = pcm,
                .len = (uint32_t)pcm_size,
            };
            raw.consumed = 0U;
            const uint32_t raw_before = raw.len;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
            const int64_t decode_start = esp_timer_get_time();
#endif
            const esp_audio_err_t decode_result =
                esp_audio_simple_dec_process(decoder, &raw, &output);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
            const uint32_t decode_us = esp_timer_get_time() - decode_start;
            max_decode_us = decode_us > max_decode_us ? decode_us : max_decode_us;
#endif
            if (decode_result == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH)
            {
                /* 4 KiB of MP3 expands to far more than the initial 16 KiB
                 * PCM buffer at 44.1 kHz stereo. Grow to the size requested
                 * by the decoder instead of silently continuing. */
                size_t needed_size = output.needed_size;
                if (needed_size <= pcm_size)
                {
                    needed_size = pcm_size * 2U;
                }
                if (needed_size > MUSIC_STREAM_PCM_MAX_BYTES)
                {
                    _stream_set_status(MUSIC_PLAYBACK_ERROR,
                                       MUSIC_SERVICE_FAILURE_DECODE);
                    failure_reason = MUSIC_SERVICE_FAILURE_DECODE;
                    failed = true;
                    fatal = true;
                    break;
                }
                uint8_t *grown = heap_caps_realloc(
                                     pcm, needed_size,
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (grown == NULL)
                {
                    _stream_set_status(MUSIC_PLAYBACK_ERROR,
                                       MUSIC_SERVICE_FAILURE_DECODE);
                    failure_reason = MUSIC_SERVICE_FAILURE_DECODE;
                    failed = true;
                    fatal = true;
                    break;
                }
                pcm = grown;
                pcm_size = needed_size;
                continue;
            }
            if (decode_result != ESP_AUDIO_ERR_OK)
            {
                LOG_E("decode failed: %d raw=%u consumed=%u decoded=%u",
                      (int)decode_result, (unsigned)raw_before,
                      (unsigned)raw.consumed,
                      (unsigned)output.decoded_size);
                _stream_set_status(MUSIC_PLAYBACK_ERROR,
                                   MUSIC_SERVICE_FAILURE_DECODE);
                failure_reason = MUSIC_SERVICE_FAILURE_DECODE;
                failed = true;
                fatal = true;
                break;
            }
            if (output.decoded_size > 0U)
            {
                size_t offset = 0U;
                size_t write_size = output.decoded_size;
                bool converted = false;
                uint32_t write_retries = 0U;
                esp_err_t write_result = ESP_OK;
                while (offset < write_size && _stream_wait_for_resume())
                {
                    /* Reopen on the next unwritten PCM frame, preserving the
                     * decoder, source and byte offset across a route change. */
                    if (audio_ready && !atomic_load(&s_stream.audio_released) &&
                            atomic_load(&s_output_changed) && _stream_pause_audio(false) != ESP_OK)
                    {
                        write_result = ESP_FAIL;
                        break;
                    }
                    if (!audio_ready || atomic_load(&s_stream.audio_released))
                    {
                        if (!audio_ready)
                        {
                            esp_audio_simple_dec_info_t info;
                            if (esp_audio_simple_dec_get_info(decoder, &info) == ESP_AUDIO_ERR_OK)
                            {
                                sample_rate = info.sample_rate;
                                channels = info.channel ? info.channel : 2U;
                                source_bits = info.bits_per_sample ? info.bits_per_sample : 16U;
                            }
                        }
                        const uint8_t bits = convert_24_to_16 ? 16U : source_bits;
                        esp_err_t result = _stream_open_audio(sample_rate, bits, channels);
                        if (result != ESP_OK && bits == 24U && !atomic_load(&s_stream.pause))
                        {
                            result = _stream_open_audio(sample_rate, 16U, channels);
                            convert_24_to_16 = result == ESP_OK;
                        }
                        if (result != ESP_OK)
                        {
                            if (atomic_load(&s_stream.pause) || atomic_load(&s_output_changed))
                            {
                                continue;
                            }
                            LOG_E("audio open failed rate=%lu bits=%u channels=%u err=%s",
                                  (unsigned long)sample_rate, bits, channels, esp_err_to_name(result));
                            failure_reason = MUSIC_SERVICE_FAILURE_AUDIO_BUSY;
                            failed = true;
                            fatal = true;
                            break;
                        }
                        audio_ready = true;
                        _stream_set_status(MUSIC_PLAYBACK_PLAYING, MUSIC_SERVICE_FAILURE_NONE);
                    }
                    if (convert_24_to_16 && !converted)
                    {
                        /* A route change may require 16-bit output partway
                         * through a decoded block. Preserve the sample cursor. */
                        write_size = _music_stream_pcm24_to_pcm16(output.buffer, write_size);
                        if (!write_size || offset % 3U)
                        {
                            failure_reason = MUSIC_SERVICE_FAILURE_DECODE;
                            failed = true;
                            fatal = true;
                            break;
                        }
                        offset = offset / 3U * 2U;
                        converted = true;
                    }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
                    const int64_t now = esp_timer_get_time();
                    if (!first_pcm)
                    {
                        first_pcm = now;
                    }
                    else if (now - last_pcm > max_gap_us)
                    {
                        max_gap_us = now - last_pcm;
                    }
#endif
                    if (atomic_load(&s_stream.pause) || atomic_load(&s_output_changed))
                    {
                        continue;
                    }
                    size_t written = 0;
                    const bool external = atomic_load(&s_stream.active_output) != NULL;
                    write_result = audio_service_write_leased(s_stream.lease, output.buffer + offset,
                        write_size - offset, &written, external ? 50U : 1000U);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
                    last_pcm = esp_timer_get_time();
#endif
                    offset += written;
                    if (atomic_load(&s_stream.pause) || atomic_load(&s_output_changed) ||
                            (write_result == ESP_ERR_INVALID_STATE && atomic_load(&s_stream.audio_released)))
                    {
                        write_result = ESP_OK;
                        continue;
                    }
                    if (write_result != ESP_OK && write_result != ESP_ERR_TIMEOUT)
                    {
                        break;
                    }
                    if (written)
                    {
                        write_retries = 0U;
                    }
                    else if (++write_retries >= (external ? 60U : 3U))
                    {
                        write_result = ESP_ERR_TIMEOUT;
                        break;
                    }
                }
                if (fatal)
                {
                    _stream_set_status(MUSIC_PLAYBACK_ERROR, failure_reason);
                    break;
                }
                const size_t chunk_written = offset;
                if (convert_24_to_16)
                {
                    played_bytes += (chunk_written / 2U) * 3U;
                }
                else
                {
                    played_bytes += chunk_written;
                }
                if (write_result != ESP_OK && write_result != ESP_ERR_TIMEOUT)
                {
                    LOG_W("audio write failed: %s written=%u/%u",
                          esp_err_to_name(write_result), (unsigned)offset, (unsigned)write_size);
                    _stream_set_status(MUSIC_PLAYBACK_ERROR, MUSIC_SERVICE_FAILURE_AUDIO_BUSY);
                    failure_reason = MUSIC_SERVICE_FAILURE_AUDIO_BUSY;
                    failed = true;
                    fatal = true;
                    break;
                }
                if (write_result == ESP_ERR_TIMEOUT && offset < write_size)
                {
                    _stream_set_status(MUSIC_PLAYBACK_ERROR,
                                       MUSIC_SERVICE_FAILURE_AUDIO_BUSY);
                    failure_reason = MUSIC_SERVICE_FAILURE_AUDIO_BUSY;
                    failed = true;
                    fatal = true;
                    break;
                }
                const uint64_t bytes_per_second =
                    (uint64_t)sample_rate * channels * (source_bits / 8U);
                if (bytes_per_second > 0U)
                {
                    _stream_update_position((uint32_t)(played_bytes * 1000U /
                                                       bytes_per_second));
                }
            }
            if (raw.consumed == 0U)
            {
                if (!output.decoded_size && ++stalled_calls >= 8U)
                {
                    LOG_W("decoder made no input progress: decoded=%u",
                          (unsigned)output.decoded_size);
                    failure_reason = MUSIC_SERVICE_FAILURE_DECODE;
                    _stream_set_status(MUSIC_PLAYBACK_ERROR, failure_reason);
                    failed = true;
                    fatal = true;
                    break;
                }
                continue;
            }
            stalled_calls = 0U;
            raw.buffer += raw.consumed;
            raw.len -= raw.consumed;
        }
        if (fatal || atomic_load_explicit(&s_stream.io.stop,
                                          memory_order_acquire))
        {
            break;
        }
    }

cleanup:
    if (audio_ready)
    {
        if (_stream_close_audio(!failed) != ESP_OK)
        {
            failed = true;
            failure_reason = MUSIC_SERVICE_FAILURE_AUDIO_BUSY;
            _stream_set_status(MUSIC_PLAYBACK_ERROR,
                               MUSIC_SERVICE_FAILURE_AUDIO_BUSY);
        }
    }
    if (decoder != NULL)
    {
        esp_audio_simple_dec_close(decoder);
    }
    if (input != NULL)
    {
        heap_caps_free(input);
    }
    if (pcm != NULL)
    {
        heap_caps_free(pcm);
    }
    music_stream_source_close(&source);
    const bool natural_end = !failed &&
                             !atomic_load_explicit(&s_stream.io.stop,
                                 memory_order_acquire) &&
                             !atomic_load_explicit(&s_stream.shutdown,
                                 memory_order_acquire);
    if (!failed)
    {
        _stream_set_status(MUSIC_PLAYBACK_IDLE, MUSIC_SERVICE_FAILURE_NONE);
    }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    const uint32_t longest_read_ms = source.longest_read_ms;
    const size_t min_heap = source.min_heap;
    const size_t min_dma_block = source.min_dma_block;
    uint32_t p95 = 0, p99 = 0, cumulative = 0;
    for (unsigned i = 0; i < 12U; ++i)
    {
        cumulative += source.histogram[i];
        if (!p95 && cumulative * 100 >= source.reads * 95)
        {
            p95 = 1U << i;
        }
        if (!p99 && cumulative * 100 >= source.reads * 99)
        {
            p99 = 1U << i;
        }
    }
    LOG_I("PCM generation=%u bytes=%llu elapsed_ms=%llu max_gap_us=%u decode_us=%u "
          "rebuffer=%u read_p95_ms=%u read_p99_ms=%u",
          (unsigned)generation, (unsigned long long)played_bytes,
          (unsigned long long)((last_pcm - first_pcm) / 1000), (unsigned)max_gap_us,
          (unsigned)max_decode_us, (unsigned)source.rebuffers, (unsigned)p95, (unsigned)p99);
    if (generation == 0U)
    {
        LOG_I("DLN_PROBE id=23 done=1 ok=%u pcm=%lu ms=%lu max_read_ms=%lu failure=%u stack=%u "
              "min_heap=%u dma_block=%u",
              (unsigned)(natural_end && played_bytes != 0), (unsigned long)played_bytes,
              (unsigned long)((esp_timer_get_time() - started) / 1000),
              (unsigned long)longest_read_ms, (unsigned)failure_reason,
              (unsigned)uxTaskGetStackHighWaterMark(NULL), (unsigned)min_heap, (unsigned)min_dma_block);
        return;
    }
    if (min_heap != SIZE_MAX)
    {
        LOG_I("playback generation=%lu min_heap=%u dma_block=%u max_read_ms=%lu",
              (unsigned long)generation, (unsigned)min_heap, (unsigned)min_dma_block,
              (unsigned long)longest_read_ms);
    }
#endif
    if (natural_end)
    {
        music_service_stream_finished(generation);
    }
    else if (failed && failure_reason != MUSIC_SERVICE_FAILURE_NONE &&
             !atomic_load_explicit(&s_stream.io.stop, memory_order_acquire) &&
             !atomic_load_explicit(&s_stream.shutdown, memory_order_acquire))
    {
        music_service_stream_failed(failure_reason,
                                    generation);
    }
}

#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
esp_err_t music_stream_diagnostic(uint32_t kbps)
{
    if (!s_stream.initialized || music_stream_is_playing() || atomic_load(&s_stream.shutdown))
    {
        return ESP_ERR_INVALID_STATE;
    }
    music_stream_command_t command = {.duration_ms = 30000U};
    snprintf(command.url, sizeof(command.url), "https://bench.microtech.test/audio/%lu.mp3",
             (unsigned long)kbps);
    return xQueueSend(s_stream.queue, &command, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

static void _stream_test_requests(void)
{
    static const char *const paths[] = {"account", "catalog", "cover"};
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i)
    {
        char url[96];
        snprintf(url, sizeof(url), "https://bench.microtech.test/%s", paths[i]);
        music_http_result_t response = {0};
        esp_err_t err = music_http_get(url, false, &response, 4096);
        bool ok = err == ESP_OK && response.status == 200 && response.length > 8 &&
                  (i == 2 ? !memcmp(response.body, "\211PNG\r\n\032\n", 8) :
                   strstr(response.body, paths[i]) != NULL);
        LOG_I("DLN_PROBE id=23 request=%s ok=%u http=%d size=%u",
              paths[i], (unsigned)ok, response.status, (unsigned)response.length);
        music_http_result_free(&response);
    }
}
#endif

static void _stream_task(void *argument)
{
    (void)argument;
    for (;;)
    {
        music_stream_command_t command;
        if (xQueueReceive(s_stream.queue, &command, portMAX_DELAY) != pdTRUE)
        {
            continue;
        }
        if (atomic_load_explicit(&s_stream.shutdown, memory_order_acquire))
        {
            break;
        }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        if (command.generation == 0U && command.duration_ms)
        {
            atomic_store(&s_stream.io.stop, false);
            atomic_store(&s_stream.pause, false);
            _stream_test_requests();
            if (!atomic_load(&s_stream.shutdown) && !atomic_load(&s_stream.io.stop))
            {
                _stream_play_url(command.url, command.duration_ms, 0U);
            }
            continue;
        }
#endif
        atomic_store_explicit(&s_stream.io.stop, false, memory_order_release);
        if (atomic_load(&s_stream.shutdown))
        {
            break;
        }
        _stream_play_url(command.url, command.duration_ms, command.generation);
        if (atomic_load_explicit(&s_stream.shutdown, memory_order_acquire))
        {
            break;
        }
    }
    atomic_store_explicit(&s_stream.exited, true, memory_order_release);
    _music_service_task_park();
}

static esp_err_t _stream_register_decoders(void)
{
    esp_audio_err_t result = esp_mp3_dec_register();
    if (result != ESP_AUDIO_ERR_OK)
    {
        LOG_E("register MP3 decoder failed: %d", (int)result);
        return ESP_ERR_NOT_SUPPORTED;
    }
    result = esp_flac_dec_register();
    if (result != ESP_AUDIO_ERR_OK)
    {
        LOG_E("register FLAC decoder failed: %d", (int)result);
        esp_audio_dec_unregister(ESP_AUDIO_TYPE_MP3);
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_stream.decoders_registered = true;
    return ESP_OK;
}

static void _stream_unregister_decoders(void)
{
    if (!s_stream.decoders_registered)
    {
        return;
    }
    esp_audio_dec_unregister(ESP_AUDIO_TYPE_FLAC);
    esp_audio_dec_unregister(ESP_AUDIO_TYPE_MP3);
    s_stream.decoders_registered = false;
}

esp_err_t music_stream_init(uint32_t priority)
{
    if (s_stream.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    memset(&s_stream, 0, sizeof(s_stream));
    if (_stream_register_decoders() != ESP_OK)
    {
        memset(&s_stream, 0, sizeof(s_stream));
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_stream.io.lock = xSemaphoreCreateMutex();
    s_stream.audio_lock = xSemaphoreCreateMutex();
    s_stream.io.events = xEventGroupCreate();
    /* PSRAM-backed queue; delete it with vQueueDeleteWithCaps(). */
    s_stream.queue = xQueueCreateWithCaps(
                         MUSIC_STREAM_QUEUE_DEPTH,
                         sizeof(music_stream_command_t),
                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_stream.io.lock == NULL || s_stream.audio_lock == NULL ||
            s_stream.queue == NULL || s_stream.io.events == NULL)
    {
        if (s_stream.queue != NULL)
        {
            vQueueDeleteWithCaps(s_stream.queue);
        }
        if (s_stream.io.events != NULL)
        {
            vEventGroupDelete(s_stream.io.events);
        }
        if (s_stream.audio_lock != NULL)
        {
            vSemaphoreDelete(s_stream.audio_lock);
        }
        if (s_stream.io.lock != NULL)
        {
            vSemaphoreDelete(s_stream.io.lock);
        }
        _stream_unregister_decoders();
        memset(&s_stream, 0, sizeof(s_stream));
        return ESP_ERR_NO_MEM;
    }
    LOG_I("queue item=%u B", (unsigned)sizeof(music_stream_command_t));
    if (audio_service_get_config(&s_stream.default_audio) != ESP_OK)
    {
        memset(&s_stream.default_audio, 0, sizeof(s_stream.default_audio));
    }
    /* Leave core 0 to Bluetooth, the relay and HTTPS prefetch on dual-core boards. */
    if (xTaskCreatePinnedToCoreWithCaps(_stream_task, "music_stream",
                                        CONFIG_MUSIC_SERVICE_AUDIO_TASK_STACK_SIZE,
                                        NULL, priority, &s_stream.task, CONFIG_FREERTOS_NUMBER_OF_CORES - 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
    {
        vQueueDeleteWithCaps(s_stream.queue);
        vEventGroupDelete(s_stream.io.events);
        s_stream.io.events = NULL;
        vSemaphoreDelete(s_stream.audio_lock);
        s_stream.audio_lock = NULL;
        vSemaphoreDelete(s_stream.io.lock);
        _stream_unregister_decoders();
        memset(&s_stream, 0, sizeof(s_stream));
        return ESP_ERR_NO_MEM;
    }
    s_stream.initialized = true;
    return ESP_OK;
}

esp_err_t music_stream_deinit(void)
{
    atomic_store(&s_hold_generation, 0);
    if (!s_stream.initialized)
    {
        atomic_store(&s_output, NULL);
        return ESP_OK;
    }
    atomic_store_explicit(&s_stream.shutdown, true, memory_order_release);
    atomic_store_explicit(&s_stream.io.stop, true, memory_order_release);
    atomic_store_explicit(&s_stream.cancel_generation,
                          atomic_load_explicit(&s_stream.play_generation,
                                  memory_order_acquire),
                          memory_order_release);
    if (s_stream.io.events != NULL)
    {
        (void)xEventGroupSetBits(s_stream.io.events,
                                 MUSIC_STREAM_EVENT_STATE_CHANGED);
    }
    music_stream_source_abort(&s_stream.io);
    static const music_stream_command_t wake = {0};
    (void)xQueueSend(s_stream.queue, &wake, pdMS_TO_TICKS(100U));
    for (uint32_t wait = 0U; wait < 100U; ++wait)
    {
        if (atomic_load_explicit(&s_stream.exited, memory_order_acquire))
        {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50U));
    }
    if (!atomic_load_explicit(&s_stream.exited, memory_order_acquire))
    {
        music_stream_source_abort(&s_stream.io);
        for (uint32_t wait = 0U; wait < 100U; ++wait)
        {
            if (atomic_load_explicit(&s_stream.exited, memory_order_acquire))
            {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50U));
        }
    }
    esp_err_t result = ESP_OK;
    if (!atomic_load_explicit(&s_stream.exited, memory_order_acquire))
    {
        LOG_E("stream task did not stop cooperatively");
        return ESP_ERR_TIMEOUT;
    }
    if (s_stream.audio_lock != NULL)
    {
        result = _stream_close_audio(false);
        if (result != ESP_OK)
        {
            LOG_E("audio lease release failed during deinit: %s",
                  esp_err_to_name(result));
            return result;
        }
    }
    vTaskDeleteWithCaps(s_stream.task);
    s_stream.task = NULL;
    if (s_stream.queue != NULL)
    {
        vQueueDeleteWithCaps(s_stream.queue);
        s_stream.queue = NULL;
    }
    if (s_stream.io.events != NULL)
    {
        vEventGroupDelete(s_stream.io.events);
        s_stream.io.events = NULL;
    }
    if (s_stream.audio_lock != NULL)
    {
        vSemaphoreDelete(s_stream.audio_lock);
        s_stream.audio_lock = NULL;
    }
    if (s_stream.io.lock != NULL)
    {
        vSemaphoreDelete(s_stream.io.lock);
        s_stream.io.lock = NULL;
    }
    _stream_unregister_decoders();
    memset(&s_stream, 0, sizeof(s_stream));
    atomic_store(&s_output, NULL);
    return result;
}

esp_err_t music_stream_play(const char *url, uint32_t duration_ms,
                            uint32_t generation)
{
    if (!s_stream.initialized || url == NULL || url[0] == '\0' ||
            generation == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }
    music_stream_command_t command;
    memset(&command, 0, sizeof(command));
    (void)snprintf(command.url, sizeof(command.url), "%s", url);
    command.duration_ms = duration_ms;
    command.generation = generation;
    const uint32_t previous_generation = atomic_exchange_explicit(
            &s_stream.play_generation, generation, memory_order_acq_rel);
    if (xQueueSend(s_stream.queue, &command, pdMS_TO_TICKS(100U)) != pdTRUE)
    {
        atomic_store_explicit(&s_stream.play_generation, previous_generation,
                              memory_order_release);
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

bool music_stream_set_paused(uint32_t generation, bool paused)
{
    /* A hold can precede the playlist, URL and even decoder creation. */
    const uint32_t hold = paused ? generation : 0;
    if (!s_stream.initialized)
    {
        atomic_store(&s_hold_generation, hold);
        return false;
    }
    xSemaphoreTake(s_stream.io.lock, portMAX_DELAY);
    atomic_store(&s_hold_generation, hold);
    /* While the new URL resolves, a resume belongs to the new request only.
     * Keep an older decoder asleep and discard its queued start. */
    const uint32_t previous = atomic_load(&s_stream.play_generation);
    if (previous && previous != generation)
    {
        atomic_store(&s_stream.cancel_generation, previous);
    }
    if (paused || s_stream.status.generation == generation)
    {
        atomic_store(&s_stream.pause, paused);
        if (s_stream.status.state != MUSIC_PLAYBACK_IDLE)
        {
            s_stream.status.state = paused ? MUSIC_PLAYBACK_PAUSED : MUSIC_PLAYBACK_BUFFERING;
            s_stream.status.failure = MUSIC_SERVICE_FAILURE_NONE;
            atomic_store(&s_stream.public_state, s_stream.status.state);
        }
    }
    xSemaphoreGive(s_stream.io.lock);
    xEventGroupSetBits(s_stream.io.events, MUSIC_STREAM_EVENT_STATE_CHANGED);
    return paused;
}

bool music_stream_set_output(const audio_service_output_t *output, uint32_t hold_generation)
{
    const bool release = hold_generation && music_stream_set_paused(hold_generation, true);
    atomic_store(&s_output, output);
    atomic_store(&s_output_changed, true);
    return release;
}

void music_stream_release_paused_audio(void)
{
    /* Control already closed admission. A newer resume can overtake this
     * drain, so recheck the request under the audio lock. */
    const esp_err_t result = _stream_pause_audio(true);
    if (result != ESP_OK)
    {
        LOG_W("audio pause release failed: %s", esp_err_to_name(result));
    }
}

esp_err_t music_stream_stop(void)
{
    if (!s_stream.initialized)
    {
        return ESP_OK;
    }
    atomic_store_explicit(&s_stream.cancel_generation,
                          atomic_load_explicit(&s_stream.play_generation,
                                  memory_order_acquire),
                          memory_order_release);
    atomic_store_explicit(&s_stream.io.stop, true, memory_order_release);
    if (s_stream.io.events != NULL)
    {
        (void)xEventGroupSetBits(s_stream.io.events,
                                 MUSIC_STREAM_EVENT_STATE_CHANGED);
    }
    music_stream_source_abort(&s_stream.io);
    return ESP_OK;
}

uint32_t music_stream_get_stack_high_water(void)
{
    return s_stream.task != NULL ? (uint32_t)uxTaskGetStackHighWaterMark(
               s_stream.task) : 0U;
}

bool music_stream_is_playing(void)
{
    const int state = atomic_load_explicit(&s_stream.public_state,
                                           memory_order_acquire);
    return s_stream.initialized &&
           (state == (int)MUSIC_PLAYBACK_PLAYING ||
            state == (int)MUSIC_PLAYBACK_BUFFERING);
}

esp_err_t music_stream_get_status(music_stream_status_t *status)
{
    if (status == NULL || !s_stream.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_stream.io.lock, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    *status = s_stream.status;
    (void)xSemaphoreGive(s_stream.io.lock);
    return ESP_OK;
}
