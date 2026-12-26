#ifndef __MUSIC_STREAM_BUFFER_H__
#define __MUSIC_STREAM_BUFFER_H__

#include <stdint.h>
#include <stdatomic.h>
#include <string.h>

/* A full buffer covers about 6.5 seconds of a 320 kbps stream while
 * the phone reconnects, authenticates and opens the range request. */
#define MUSIC_STREAM_BUFFER_BYTES (256U * 1024U)

/* One HTTP writer and one decoder reader. Each publishes its own cursor
 * only after copying. Unsigned distance survives cursor rollover because
 * the power-of-two capacity divides the cursor range. */
typedef struct music_stream_buffer
{
    atomic_uint produced;
    atomic_uint consumed;
    uint8_t data[MUSIC_STREAM_BUFFER_BYTES];
} music_stream_buffer_t;

static inline size_t music_stream_buffer_used(const music_stream_buffer_t *buffer)
{
    const unsigned produced = atomic_load_explicit(&buffer->produced, memory_order_acquire);
    return produced - atomic_load_explicit(&buffer->consumed, memory_order_acquire);
}

static inline size_t music_stream_buffer_write(music_stream_buffer_t *buffer,
        const uint8_t *source, size_t count)
{
    const unsigned cursor = atomic_load_explicit(&buffer->produced, memory_order_relaxed);
    const size_t space = MUSIC_STREAM_BUFFER_BYTES - music_stream_buffer_used(buffer);
    const size_t start = cursor % MUSIC_STREAM_BUFFER_BYTES;
    const size_t tail = MUSIC_STREAM_BUFFER_BYTES - start;
    const size_t size = count < space ? count : space;
    const size_t first = size < tail ? size : tail;
    memcpy(buffer->data + start, source, first);
    memcpy(buffer->data, source + first, size - first);
    atomic_store_explicit(&buffer->produced, cursor + size, memory_order_release);
    return size;
}

static inline size_t music_stream_buffer_read(music_stream_buffer_t *buffer,
        uint8_t *destination, size_t capacity)
{
    const unsigned cursor = atomic_load_explicit(&buffer->consumed, memory_order_relaxed);
    const size_t used = music_stream_buffer_used(buffer);
    const size_t start = cursor % MUSIC_STREAM_BUFFER_BYTES;
    const size_t tail = MUSIC_STREAM_BUFFER_BYTES - start;
    const size_t size = capacity < used ? capacity : used;
    const size_t first = size < tail ? size : tail;
    memcpy(destination, buffer->data + start, first);
    memcpy(destination + first, buffer->data, size - first);
    atomic_store_explicit(&buffer->consumed, cursor + size, memory_order_release);
    return size;
}

#endif /* __MUSIC_STREAM_BUFFER_H__ */
