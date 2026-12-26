#include "music_stream_range.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static bool _stream_length(const char *value, uint64_t *length)
{
    for (; *value; ++value)
    {
        const unsigned digit = (unsigned)(*value - '0');
        if (digit > 9U || *length > (UINT64_MAX - digit) / 10U)
        {
            return false;
        }
        *length = *length * 10U + digit;
    }
    return *length != 0U;
}

static bool _stream_strong_tag(const char *value, size_t size)
{
    if (size < 2U || value[0] != '"' || value[size - 1U] != '"')
    {
        return false;
    }
    for (size_t i = 1; i < size - 1U; ++i)
    {
        const unsigned char c = value[i];
        if (c <= 32U || c == '"' || c == 127U)
        {
            return false;
        }
    }
    return true;
}

void music_stream_header(music_stream_headers_t *headers, const char *name, const char *value)
{
    if (headers->invalid)
    {
        return;
    }
    if (strcasecmp(name, "Content-Length") == 0)
    {
        headers->invalid = headers->length || !_stream_length(value, &headers->length);
    }
    else if (strcasecmp(name, "Content-Encoding") == 0)
    {
        headers->invalid = headers->encoding_seen || strcasecmp(value, "identity") != 0;
        headers->encoding_seen = true;
    }
    else if (strcasecmp(name, "ETag") == 0)
    {
        const size_t size = strlen(value);
        headers->invalid = headers->etag[0] || size >= sizeof(headers->etag) ||
                           !_stream_strong_tag(value, size);
        if (!headers->invalid)
        {
            memcpy(headers->etag, value, size + 1U);
        }
    }
    else if (strcasecmp(name, "Content-Range") == 0)
    {
        const size_t size = strlen(value);
        headers->invalid = headers->range[0] || size == 0U || size >= sizeof(headers->range);
        if (!headers->invalid)
        {
            memcpy(headers->range, value, size + 1U);
        }
    }
}

bool music_stream_can_resume(const music_stream_headers_t *headers)
{
    return !headers->invalid && headers->etag[0] && headers->length && !headers->range[0];
}

bool music_stream_range_valid(const music_stream_headers_t *original,
                              const music_stream_headers_t *response, int status, uint64_t offset)
{
    if (status != 206 || !music_stream_can_resume(original) || response->invalid ||
            !offset || offset >= original->length || response->length != original->length - offset ||
            strcmp(original->etag, response->etag) != 0)
    {
        return false;
    }
    char expected[sizeof(response->range)];
    snprintf(expected, sizeof(expected), "bytes %" PRIu64 "-%" PRIu64 "/%" PRIu64,
             offset, original->length - 1U, original->length);
    return strcmp(response->range, expected) == 0;
}
