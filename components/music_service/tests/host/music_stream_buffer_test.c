#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "music_stream_buffer.h"

#define CHUNK 4096U

static music_stream_buffer_t s_buffer;
static uint8_t _pattern(uint32_t offset)
{
    return (uint8_t)((offset * 37U) ^ (offset >> 8) ^ 0x5AU);
}

static void _fill_pattern(uint8_t *out, uint32_t offset, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        out[i] = _pattern(offset + (uint32_t)i);
    }
}

static size_t _write_pattern(music_stream_buffer_t *buffer, uint32_t *position, size_t count)
{
    static uint8_t source[CHUNK];
    size_t accepted = 0;

    while (accepted < count)
    {
        size_t chunk = count - accepted;
        if (chunk > sizeof(source))
        {
            chunk = sizeof(source);
        }
        _fill_pattern(source, *position + (uint32_t)accepted, chunk);
        const size_t written = music_stream_buffer_write(buffer, source, chunk);
        assert(written <= chunk);
        if (written == 0U)
        {
            break;
        }
        accepted += written;
    }
    *position += (uint32_t)accepted;
    return accepted;
}

static size_t _read_pattern(music_stream_buffer_t *buffer, uint32_t *position, size_t count)
{
    static uint8_t destination[CHUNK];
    size_t received = 0;

    while (received < count)
    {
        size_t chunk = count - received;
        if (chunk > sizeof(destination))
        {
            chunk = sizeof(destination);
        }
        const size_t got = music_stream_buffer_read(buffer, destination, chunk);
        assert(got <= chunk);
        if (got == 0U)
        {
            break;
        }
        for (size_t i = 0; i < got; ++i)
        {
            assert(destination[i] == _pattern(*position + (uint32_t)received + (uint32_t)i));
        }
        received += got;
    }
    *position += (uint32_t)received;
    return received;
}

#define CONCURRENT_BYTES (MUSIC_STREAM_BUFFER_BYTES * 4U + 12345U)

static void *_producer(void *argument)
{
    uint32_t position = 0;
    while (position < CONCURRENT_BYTES)
    {
        const size_t remaining = CONCURRENT_BYTES - position;
        (void)_write_pattern(argument, &position, remaining < CHUNK ? remaining : CHUNK);
    }
    return NULL;
}

static void *_consumer(void *argument)
{
    uint32_t position = 0;
    while (position < CONCURRENT_BYTES)
    {
        (void)_read_pattern(argument, &position, CHUNK - 13U);
    }
    assert(position == CONCURRENT_BYTES);
    return NULL;
}

int main(void)
{
    const size_t capacity = MUSIC_STREAM_BUFFER_BYTES;
    music_stream_buffer_t *buffer = &s_buffer;
    uint32_t written = 0U;
    uint32_t consumed = 0U;

    assert(music_stream_buffer_used(buffer) == 0U);
    uint8_t byte = 0;
    assert(music_stream_buffer_read(buffer, &byte, 1U) == 0U);
    assert(music_stream_buffer_used(buffer) == 0U);

    assert(_write_pattern(buffer, &written, capacity - 1000U) == capacity - 1000U);
    assert(music_stream_buffer_used(buffer) == capacity - 1000U);
    assert(_write_pattern(buffer, &written, 5000U) == 1000U);
    assert(music_stream_buffer_used(buffer) == capacity);

    for (unsigned attempt = 0U; attempt < 8U; ++attempt)
    {
        uint8_t extra[64];
        _fill_pattern(extra, written, sizeof(extra));
        assert(music_stream_buffer_write(buffer, extra, sizeof(extra)) == 0U);
        assert(music_stream_buffer_used(buffer) == capacity);
    }

    assert(_read_pattern(buffer, &consumed, 4000U) == 4000U);
    assert(music_stream_buffer_used(buffer) == capacity - 4000U);
    assert(_write_pattern(buffer, &written, 6000U) == 4000U);
    assert(music_stream_buffer_used(buffer) == capacity);
    assert(_read_pattern(buffer, &consumed, capacity) == capacity);
    assert(music_stream_buffer_used(buffer) == 0U);
    assert(consumed == written);

    const size_t advance = capacity - 5500U;
    assert(_write_pattern(buffer, &written, advance) == advance);
    assert(_read_pattern(buffer, &consumed, advance) == advance);
    assert(music_stream_buffer_used(buffer) == 0U);
    assert(_write_pattern(buffer, &written, 3000U) == 3000U);
    assert(music_stream_buffer_used(buffer) == 3000U);
    assert(_read_pattern(buffer, &consumed, 5000U) == 3000U);
    assert(music_stream_buffer_used(buffer) == 0U);
    assert(music_stream_buffer_read(buffer, &byte, 1U) == 0U);

    assert(_write_pattern(buffer, &written, 777U) == 777U);
    assert(_read_pattern(buffer, &consumed, 2000U) == 777U);
    assert(music_stream_buffer_used(buffer) == 0U);
    assert(music_stream_buffer_read(buffer, &byte, 1U) == 0U);
    assert(consumed == written);

    /* Exercise both ring wrapping and unsigned cursor rollover. */
    atomic_store(&buffer->produced, UINT32_MAX - CHUNK);
    atomic_store(&buffer->consumed, UINT32_MAX - CHUNK);
    pthread_t producer_thread;
    pthread_t consumer_thread;
    assert(pthread_create(&producer_thread, NULL, _producer, buffer) == 0);
    assert(pthread_create(&consumer_thread, NULL, _consumer, buffer) == 0);
    assert(pthread_join(producer_thread, NULL) == 0);
    assert(pthread_join(consumer_thread, NULL) == 0);
    assert(music_stream_buffer_used(buffer) == 0U);
    return 0;
}
