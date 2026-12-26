#ifndef __MUSIC_STREAM_RANGE_H__
#define __MUSIC_STREAM_RANGE_H__

#include <stdbool.h>
#include <stdint.h>

typedef struct music_stream_headers
{
    uint64_t length;
    char etag[128];
    char range[80];
    bool encoding_seen;
    bool invalid;
} music_stream_headers_t;

void music_stream_header(music_stream_headers_t *headers, const char *name, const char *value);
bool music_stream_can_resume(const music_stream_headers_t *headers);
bool music_stream_range_valid(const music_stream_headers_t *original,
                              const music_stream_headers_t *response, int status, uint64_t offset);

#endif /* __MUSIC_STREAM_RANGE_H__ */
