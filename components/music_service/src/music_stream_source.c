#define DBG_TAG "music_source"
#include "mt_log.h"

#include "music_stream_source.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* Bit zero is reserved for the decoder's pause/resume notification. */
#define SOURCE_DATA BIT1
#define SOURCE_SPACE BIT2
#define SOURCE_EXIT BIT3
#define SOURCE_READY BIT4
#define SOURCE_ABORT BIT5
#define SOURCE_MAX_REDIRECTS 8U
#define SOURCE_OPEN_TIMEOUT_MS 15000
#define SOURCE_TIMEOUT_MS 5000
#define SOURCE_RECOVERY_US 30000000LL
#define SOURCE_MAX_RETRIES 3U
#define SOURCE_PREFETCH_BYTES (32U * 1024U)

static bool _source_cancelled(const music_stream_source_t *source)
{
    return atomic_load(&source->io->stop) || atomic_load(&source->cancelled);
}

void music_stream_source_abort(music_stream_io_t *io)
{
    xEventGroupSetBits(io->events, SOURCE_DATA | SOURCE_SPACE | SOURCE_ABORT);
    xSemaphoreTake(io->lock, portMAX_DELAY);
    if (io->active)
    {
        network_http_cancel(io->active);
    }
    xSemaphoreGive(io->lock);
}

static void _source_finish(music_stream_source_t *source)
{
    if (!source->request.http)
    {
        return;
    }
    music_stream_io_t *io = source->io;
    xSemaphoreTake(io->lock, portMAX_DELAY);
    io->active = NULL;
    xSemaphoreGive(io->lock);
    network_request_finish(&source->request, _source_cancelled(source) ?
                           ESP_ERR_INVALID_STATE : source->transfer);
    source->request = (network_request_t)
    {
        0
    };
}

static esp_err_t _source_header(esp_http_client_event_t *event)
{
    if (event->event_id != HTTP_EVENT_ON_HEADER)
    {
        return ESP_OK;
    }
    music_stream_source_t *source = event->user_data;
    music_stream_header(&source->headers, event->header_key, event->header_value);
    if (strcasecmp(event->header_key, "Location") == 0)
    {
        /* Pin the final absolute URL including its query. A relative or
         * oversized redirect is playable but cannot be safely reopened. */
        const char *location = event->header_value;
        const size_t length = strlen(location);
        if (length < sizeof(source->location) && strncmp(location, "https://", 8) == 0)
        {
            memcpy(source->location, location, length + 1U);
        }
        else
        {
            source->location[0] = '\0';
        }
    }
    return ESP_OK;
}

static esp_err_t _source_init(music_stream_source_t *source, int timeout_ms)
{
    esp_http_client_config_t config =
    {
        .url = source->resource,
        .method = HTTP_METHOD_GET,
        .timeout_ms = timeout_ms,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .buffer_size = MUSIC_STREAM_READ_BYTES,
        .buffer_size_tx = 1024,
        .user_data = source,
        .event_handler = _source_header,
    };
    network_request_t *request = &source->request;
    esp_err_t result = network_request_init(request, &config, true);
    if (result != ESP_OK)
    {
        return result;
    }
    music_stream_io_t *io = source->io;
    xSemaphoreTake(io->lock, portMAX_DELAY);
    io->active = request->http;
    xSemaphoreGive(io->lock);
    return ESP_OK;
}

static esp_err_t _source_open(music_stream_source_t *source)
{
    network_request_t *request = &source->request;
    esp_http_client_handle_t client = request->client;
    esp_err_t result;
    esp_http_client_set_header(client, "User-Agent",
                               "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                               "AppleWebKit/537.36 (KHTML, like Gecko) "
                               "Chrome/120.0.0.0 Safari/537.36");
    esp_http_client_set_header(client, "Referer", "https://y.qq.com/");
    if (esp_http_client_set_header(client, "Accept-Encoding", "identity") != ESP_OK)
    {
        return ESP_ERR_NO_MEM;
    }
    if (source->offset)
    {
        if (network_http_playback_id(request->http) != source->playback_id)
        {
            return ESP_ERR_NOT_ALLOWED;
        }
        char range[40];
        snprintf(range, sizeof(range), "bytes=%" PRIu64 "-", source->offset);
        if (esp_http_client_set_header(client, "Range", range) != ESP_OK ||
                esp_http_client_set_header(client, "If-Range", source->original.etag) != ESP_OK)
        {
            return ESP_ERR_NO_MEM;
        }
    }
    for (unsigned redirects = 0U; redirects <= SOURCE_MAX_REDIRECTS; ++redirects)
    {
        if (_source_cancelled(source))
        {
            return ESP_ERR_INVALID_STATE;
        }
        source->location[0] = '\0';
        source->headers = (music_stream_headers_t)
        {
            0
        };
        result = esp_http_client_open(client, 0);
        if (result != ESP_OK)
        {
            return result;
        }
        if (esp_http_client_fetch_headers(client) < 0)
        {
            return ESP_ERR_HTTP_FETCH_HEADER;
        }
        const int status = esp_http_client_get_status_code(client);
        if (status == 401 || status == 403)
        {
            source->failure = MUSIC_SERVICE_FAILURE_AUTH;
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (source->offset)
        {
            if (!music_stream_range_valid(&source->original, &source->headers, status, source->offset))
            {
                return ESP_ERR_INVALID_RESPONSE;
            }
        }
        else if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)
        {
            memcpy(source->resource, source->location, sizeof(source->resource));
            result = esp_http_client_set_redirection(client);
            if (result != ESP_OK)
            {
                return result;
            }
            esp_http_client_clear_response_buffer(client);
            esp_http_client_close(client);
            continue;
        }
        else if (status != 200)
        {
            return ESP_ERR_INVALID_RESPONSE;
        }
        if (!source->offset)
        {
            network_request_connected(request);
        }
        return ESP_OK;
    }
    return ESP_ERR_HTTP_MAX_REDIRECT;
}

static int _source_read(music_stream_source_t *source, uint8_t *data)
{
    esp_http_client_handle_t client = source->request.client;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    const int64_t start = esp_timer_get_time();
#endif
    const int count = esp_http_client_read(client, (char *)data, MUSIC_STREAM_READ_BYTES);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    const uint32_t ms = (esp_timer_get_time() - start) / 1000;
    if (ms > source->longest_read_ms)
    {
        source->longest_read_ms = ms;
    }
    unsigned bucket = 0;
    while (bucket < 11U && ms > (1U << bucket))
    {
        ++bucket;
    }
    ++source->histogram[bucket];
    ++source->reads;
    const size_t heap = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t dma = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    source->min_heap = heap < source->min_heap ? heap : source->min_heap;
    source->min_dma_block = dma < source->min_dma_block ? dma : source->min_dma_block;
#endif
    if (count < 0 || (!count && !esp_http_client_is_complete_data_received(client)))
    {
        source->transfer = count < 0 ? ESP_ERR_HTTP_CONNECTION_CLOSED : ESP_ERR_HTTP_INCOMPLETE_DATA;
        return -1;
    }
    return count;
}

static int _source_recover(music_stream_source_t *source, uint8_t *data)
{
    if (!source->resource[0] || !music_stream_can_resume(&source->original) ||
            !source->offset || source->offset >= source->original.length)
    {
        return -1;
    }
    const int64_t deadline = esp_timer_get_time() + SOURCE_RECOVERY_US;
    unsigned attempts = 0;
    while (!_source_cancelled(source) && attempts < SOURCE_MAX_RETRIES &&
            network_http_playback_id(NULL) == source->playback_id)
    {
        const int remaining = (int)((deadline - esp_timer_get_time()) / 1000);
        if (remaining <= 0)
        {
            break;
        }
        if (network_service_get_status().route != NETWORK_ROUTE_PHONE)
        {
            xEventGroupWaitBits(source->io->events, SOURCE_ABORT, pdTRUE, pdFALSE, pdMS_TO_TICKS(100));
            continue;
        }
        ++attempts;
        source->transfer = _source_init(source, remaining < SOURCE_TIMEOUT_MS ?
                                        remaining : SOURCE_TIMEOUT_MS);
        if (source->transfer == ESP_OK)
        {
            source->transfer = _source_open(source);
        }
        if (source->transfer == ESP_OK)
        {
            /* Keep the connect deadline until the first body bytes. A peer
             * that only sends 206 headers must not reset the retry budget. */
            const int count = _source_read(source, data);
            if (count > 0 && esp_timer_get_time() < deadline && !_source_cancelled(source))
            {
                esp_http_client_set_timeout_ms(source->request.client, SOURCE_TIMEOUT_MS);
                network_request_connected(&source->request);
                LOG_I("resumed after %u attempt(s) at byte %" PRIu64, attempts, source->offset);
                return count;
            }
            if (source->transfer == ESP_OK)
            {
                source->transfer = count ? ESP_ERR_TIMEOUT : ESP_ERR_HTTP_INCOMPLETE_DATA;
            }
        }
        const esp_err_t error = source->transfer;
        _source_finish(source);
        if (error == ESP_ERR_INVALID_RESPONSE || error == ESP_ERR_NOT_ALLOWED ||
                error == ESP_ERR_NO_MEM)
        {
            break;
        }
        const int left_ms = (int)((deadline - esp_timer_get_time()) / 1000);
        const int backoff_ms = 200 * (int)attempts;
        if (attempts == SOURCE_MAX_RETRIES || left_ms <= backoff_ms || _source_cancelled(source))
        {
            break;
        }
        xEventGroupWaitBits(source->io->events, SOURCE_ABORT, pdTRUE, pdFALSE,
                            pdMS_TO_TICKS(backoff_ms));
    }
    return -1;
}

static void _source_set_threshold(music_stream_source_t *source)
{
    source->original = source->headers;
    const uint32_t duration_ms = source->duration_ms;
    source->threshold = SOURCE_PREFETCH_BYTES;
    const int64_t length = esp_http_client_get_content_length(source->request.client);
    if (duration_ms && length > 0 && length < INT64_MAX / 800)
    {
        const uint64_t bytes = (uint64_t)length * 800U / duration_ms;
        if (bytes < source->threshold)
        {
            source->threshold = bytes > MUSIC_STREAM_READ_BYTES ? bytes : MUSIC_STREAM_READ_BYTES;
        }
    }
}

static music_service_failure_t _source_open_result(music_stream_source_t *source)
{
    if (source->transfer == ESP_OK)
    {
        return MUSIC_SERVICE_FAILURE_NONE;
    }
    if (!_source_cancelled(source))
    {
        LOG_W("audio request failed err=%d route=%u", source->transfer,
              (unsigned)source->request.path.route);
    }
    if (source->transfer == ESP_ERR_NO_MEM)
    {
        return MUSIC_SERVICE_FAILURE_INTERNAL;
    }
    return source->failure == MUSIC_SERVICE_FAILURE_NONE ?
           MUSIC_SERVICE_FAILURE_NETWORK : source->failure;
}

static void _source_producer(void *argument)
{
    music_stream_source_t *source = argument;
    EventGroupHandle_t events = source->io->events;
    /* The final page of the PSRAM allocation stages transport reads. */
    uint8_t *data = (uint8_t *)(source->buffer + 1);
    /* The phone shares airtime with file transfers. The entire redirect
     * chain, including each TLS handshake, consumes one opening deadline. */
    esp_http_client_set_timeout_ms(source->request.client, SOURCE_OPEN_TIMEOUT_MS);
    source->transfer = _source_open(source);
    esp_http_client_set_timeout_ms(source->request.client, SOURCE_TIMEOUT_MS);
    source->open_failure = _source_open_result(source);
    if (source->transfer == ESP_OK)
    {
        _source_set_threshold(source);
    }
    xEventGroupSetBits(events, SOURCE_READY);
    while (source->transfer == ESP_OK && !_source_cancelled(source))
    {
        if (music_stream_buffer_used(source->buffer) > MUSIC_STREAM_BUFFER_BYTES - MUSIC_STREAM_READ_BYTES)
        {
            xEventGroupWaitBits(events, SOURCE_SPACE, pdTRUE, pdFALSE, portMAX_DELAY);
            continue;
        }
        int count = _source_read(source, data);
        if (count < 0)
        {
            _source_finish(source);
            count = _source_recover(source, data);
        }
        if (count <= 0)
        {
            if (count < 0 && source->failure == MUSIC_SERVICE_FAILURE_NONE)
            {
                source->failure = MUSIC_SERVICE_FAILURE_NETWORK;
            }
            break;
        }
        /* Only the consumer can change the available space, by increasing it. */
        source->offset += music_stream_buffer_write(source->buffer, data, (size_t)count);
        xEventGroupSetBits(events, SOURCE_DATA);
    }
    _source_finish(source);
    atomic_store(&source->done, true);
    xEventGroupSetBits(events, SOURCE_DATA | SOURCE_EXIT);
    _music_service_task_park();
}

music_service_failure_t music_stream_source_open(music_stream_source_t *source, const char *url,
        uint32_t duration_ms)
{
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    source->min_heap = SIZE_MAX;
    source->min_dma_block = SIZE_MAX;
#endif
    snprintf(source->resource, sizeof(source->resource), "%s", url);
    source->transfer = _source_init(source, SOURCE_TIMEOUT_MS);
    if (source->transfer != ESP_OK)
    {
        return _source_open_result(source);
    }
    if (source->request.path.route != NETWORK_ROUTE_PHONE)
    {
        source->transfer = _source_open(source);
        return _source_open_result(source);
    }
    source->duration_ms = duration_ms;
    source->playback_id = network_http_playback_id(source->request.http);
    source->buffer = heap_caps_calloc(1, sizeof(*source->buffer) + MUSIC_STREAM_READ_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    xEventGroupClearBits(source->io->events, SOURCE_DATA | SOURCE_SPACE | SOURCE_EXIT | SOURCE_READY | SOURCE_ABORT);
    if (!source->buffer)
    {
        return MUSIC_SERVICE_FAILURE_INTERNAL;
    }
    if (xTaskCreatePinnedToCoreWithCaps(_source_producer, "music_fetch", 16384U, source,
                                        s_music.config.api_task_priority, &source->producer, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
    {
        return MUSIC_SERVICE_FAILURE_INTERNAL;
    }
    xEventGroupWaitBits(source->io->events, SOURCE_READY, pdTRUE, pdFALSE, portMAX_DELAY);
    return source->open_failure;
}

bool music_stream_source_empty(const music_stream_source_t *source)
{
    return source->buffer && !atomic_load(&source->done) &&
           music_stream_buffer_used(source->buffer) <= MUSIC_STREAM_READ_BYTES;
}

int music_stream_source_read(music_stream_source_t *source, uint8_t *input)
{
    if (!source->buffer)
    {
        const int count = _source_read(source, input);
        source->eof = esp_http_client_is_complete_data_received(source->request.client);
        return count;
    }
    EventGroupHandle_t events = source->io->events;
    const bool empty = music_stream_source_empty(source);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    if (source->started && empty)
    {
        ++source->rebuffers;
    }
#endif
    /* Keep one byte of lookahead so an exact 4 KiB final block also
     * reaches the decoder with EOS, even for chunked responses. */
    const size_t target = (!source->started || empty) && source->threshold > MUSIC_STREAM_READ_BYTES ?
                          source->threshold : MUSIC_STREAM_READ_BYTES + 1U;
    source->started = true;
    while (!_source_cancelled(source))
    {
        const bool done = atomic_load(&source->done);
        if (network_http_playback_id(NULL) != source->playback_id)
        {
            return -1;
        }
        if (done || music_stream_buffer_used(source->buffer) >= target)
        {
            const size_t count = music_stream_buffer_read(source->buffer, input, MUSIC_STREAM_READ_BYTES);
            xEventGroupSetBits(events, SOURCE_SPACE);
            if (done && !music_stream_buffer_used(source->buffer))
            {
                source->eof = source->failure == MUSIC_SERVICE_FAILURE_NONE;
                if (!count && !source->eof)
                {
                    return -1;
                }
            }
            return (int)count;
        }
        xEventGroupWaitBits(events, SOURCE_DATA, pdTRUE, pdFALSE, portMAX_DELAY);
    }
    return 0;
}

void music_stream_source_close(music_stream_source_t *source)
{
    if (source->producer)
    {
        if (!atomic_load(&source->done))
        {
            atomic_store(&source->cancelled, true);
            music_stream_source_abort(source->io);
        }
        xEventGroupWaitBits(source->io->events, SOURCE_EXIT, pdTRUE, pdFALSE, portMAX_DELAY);
        vTaskDeleteWithCaps(source->producer);
    }
    else
    {
        _source_finish(source);
    }
    heap_caps_free(source->buffer);
}
