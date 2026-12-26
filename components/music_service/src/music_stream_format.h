#ifndef __MUSIC_STREAM_FORMAT_H__
#define __MUSIC_STREAM_FORMAT_H__

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Match the path suffix before a signed URL's query or fragment. */
static inline bool _music_stream_is_flac(const char *url)
{
    const size_t length = strcspn(url, "?#");
    return length >= 5U && strncasecmp(url + length - 5U, ".flac", 5U) == 0;
}

/** @brief Discard the low byte of each little-endian 24-bit sample in place. */
static inline size_t _music_stream_pcm24_to_pcm16(uint8_t *pcm, size_t bytes)
{
    if (bytes % 3U != 0U)
    {
        return 0U;
    }
    size_t written = 0U;
    for (size_t offset = 0U; offset < bytes; offset += 3U)
    {
        pcm[written++] = pcm[offset + 1U];
        pcm[written++] = pcm[offset + 2U];
    }
    return written;
}

#ifdef __cplusplus
}
#endif

#endif /* __MUSIC_STREAM_FORMAT_H__ */
