#ifndef __MUSIC_STREAM_SOURCE_H__
#define __MUSIC_STREAM_SOURCE_H__

#include "music_service_internal.h"
#include "music_stream_buffer.h"
#include "music_stream_range.h"
#include "network_request.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define MUSIC_STREAM_READ_BYTES 4096U

/* One decoder-owned source per track. Only the registered HTTP handle is
 * shared with the control task. Keep it pinned under lock during cancel. */
typedef struct music_stream_io
{
    SemaphoreHandle_t lock;
    EventGroupHandle_t events;
    network_http_t *active;
    atomic_bool stop;
} music_stream_io_t;

typedef struct music_stream_source
{
    music_stream_io_t *io;
    network_request_t request;
    TaskHandle_t producer;
    music_stream_buffer_t *buffer;
    music_stream_headers_t original;
    music_stream_headers_t headers;
    char resource[MUSIC_SERVICE_URL_BYTES];
    char location[MUSIC_SERVICE_URL_BYTES];
    uint32_t playback_id;
    uint64_t offset;
    size_t threshold;
    uint32_t duration_ms;
    music_service_failure_t open_failure;
    bool started;
    bool eof;
    atomic_bool cancelled;
    atomic_bool done;
    music_service_failure_t failure;
    esp_err_t transfer;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    uint32_t longest_read_ms;
    uint32_t histogram[12];
    uint32_t reads;
    uint32_t rebuffers;
    size_t min_heap;
    size_t min_dma_block;
#endif
} music_stream_source_t;

music_service_failure_t music_stream_source_open(music_stream_source_t *source, const char *url,
        uint32_t duration_ms);
void music_stream_source_abort(music_stream_io_t *io);
bool music_stream_source_empty(const music_stream_source_t *source);
int music_stream_source_read(music_stream_source_t *source, uint8_t *input);
void music_stream_source_close(music_stream_source_t *source);

#endif /* __MUSIC_STREAM_SOURCE_H__ */
