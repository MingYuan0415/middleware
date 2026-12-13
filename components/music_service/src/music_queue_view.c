#include "music_queue_view.h"

#include "music_queue_model.h"
#include "music_snapshot.h"

#include <stddef.h>
#include <string.h>

#define MUSIC_QUEUE_VIEW_MAX_PAGES 32U

music_queue_snapshot_t *music_queue_snapshot_alloc(
    const music_playlist_ref_t *ref, uint16_t total, uint16_t offset,
    uint16_t count)
{
    if (ref == NULL || count == 0U || total == 0U || offset >= total ||
            count > (uint16_t)(total - offset))
    {
        return NULL;
    }
    const size_t bytes = offsetof(music_queue_snapshot_t, songs) +
                         (size_t)count * sizeof(music_song_t);
    music_queue_snapshot_t *queue = music_snapshot_alloc(bytes, NULL);
    if (queue != NULL)
    {
        queue->ref = *ref;
        queue->total = total;
        queue->offset = offset;
        queue->count = count;
    }
    return queue;
}

music_queue_snapshot_t *music_queue_snapshot_from_playlist(
    const music_playlist_snapshot_t *playlist)
{
    if (playlist == NULL || playlist->count == 0U)
    {
        return NULL;
    }
    uint32_t total = playlist->total;
    if (total == 0U)
    {
        total = (uint32_t)playlist->offset + playlist->count;
    }
    if (total > MUSIC_SERVICE_MAX_QUEUE_TRACKS || playlist->offset >= total)
    {
        return NULL;
    }
    uint16_t count = playlist->count;
    if ((uint32_t)playlist->offset + count > total)
    {
        count = (uint16_t)(total - playlist->offset);
    }
    music_queue_snapshot_t *queue = music_queue_snapshot_alloc(
                                        &playlist->playlist.ref,
                                        (uint16_t)total, playlist->offset,
                                        count);
    if (queue != NULL)
    {
        memcpy(queue->songs, playlist->songs,
               (size_t)count * sizeof(queue->songs[0]));
    }
    return queue;
}

esp_err_t music_queue_view_fill(
    music_queue_snapshot_t *view, uint16_t source_total,
    const uint8_t *removed,
    music_queue_page_fetch_fn fetch, void *fetch_context)
{
    if (view == NULL || removed == NULL || fetch == NULL ||
            view->count == 0U || view->offset >= view->total ||
            view->total > source_total)
    {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t source_cursor = 0U;
    if (!music_queue_logical_to_source(source_total, removed, view->offset,
                                       &source_cursor))
    {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t produced = 0U;
    for (unsigned page_index = 0U; page_index < MUSIC_QUEUE_VIEW_MAX_PAGES; ++page_index)
    {
        while (music_queue_source_is_removed(removed, source_total, source_cursor))
        {
            ++source_cursor;
        }
        uint16_t end = source_cursor;
        uint16_t needed = view->count - produced;
        while (end < source_total && needed > 0U &&
                (uint16_t)(end - source_cursor) < MUSIC_SERVICE_MAX_SONGS)
        {
            if (!music_queue_source_is_removed(removed, source_total, end))
            {
                --needed;
            }
            ++end;
        }
        const uint16_t fetch_count = end - source_cursor;
        if (fetch_count == 0U)
        {
            break;
        }
        music_playlist_snapshot_t *page = NULL;
        const esp_err_t fetch_result = fetch(fetch_context, source_cursor,
                                             fetch_count, &page);
        if (fetch_result != ESP_OK)
        {
            return fetch_result;
        }
        if (page == NULL || page->count == 0U || page->count > fetch_count ||
                page->offset != source_cursor)
        {
            music_snapshot_release(page);
            return ESP_ERR_INVALID_RESPONSE;
        }
        for (uint16_t index = 0U; index < page->count; ++index, ++source_cursor)
        {
            if (!music_queue_source_is_removed(removed, source_total, source_cursor))
            {
                view->songs[produced++] = page->songs[index];
            }
        }
        music_snapshot_release(page);
        if (produced == view->count)
        {
            return ESP_OK;
        }
    }
    return ESP_ERR_INVALID_RESPONSE;
}
