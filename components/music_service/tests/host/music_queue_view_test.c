#include "music_queue_view.h"

#include "music_snapshot.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define FAKE_MAX_CALLS 64U

void *heap_caps_calloc(size_t count, size_t size, uint32_t caps)
{
    (void)caps;
    return calloc(count, size);
}

void heap_caps_free(void *memory)
{
    free(memory);
}

typedef struct fake_page_source
{
    uint16_t total;
    uint16_t page_size;
    uint16_t calls;
    uint16_t offsets[FAKE_MAX_CALLS];
    uint16_t last_count;
    esp_err_t result;
    uint16_t empty_offset;
    uint32_t empty_total;
} fake_page_source_t;

static music_playlist_snapshot_t *_alloc_page(uint32_t total, uint16_t offset,
        uint16_t count)
{
    const size_t bytes = offsetof(music_playlist_snapshot_t, songs) +
                         (size_t)count * sizeof(music_song_t);
    music_playlist_snapshot_t *page = music_snapshot_alloc(bytes, NULL);
    assert(page != NULL);
    page->total = total;
    page->offset = offset;
    page->count = count;
    return page;
}

static esp_err_t _fake_fetch(void *context, uint16_t offset, uint16_t count,
                             music_playlist_snapshot_t **page)
{
    fake_page_source_t *source = context;
    assert(source->calls < FAKE_MAX_CALLS);
    source->offsets[source->calls++] = offset;
    source->last_count = count;
    *page = NULL;
    if (source->result != ESP_OK)
    {
        return source->result;
    }
    if (source->empty_offset != UINT16_MAX &&
            offset == source->empty_offset)
    {
        *page = _alloc_page(source->empty_total, offset, 0U);
        return ESP_OK;
    }
    assert(offset < source->total);
    uint16_t available = (uint16_t)(source->total - offset);
    uint16_t produced = count < available ? count : available;
    if (produced > source->page_size)
    {
        produced = source->page_size;
    }
    music_playlist_snapshot_t *snapshot = _alloc_page(source->total, offset,
        produced);
    for (uint16_t index = 0U; index < produced; ++index)
    {
        snapshot->songs[index].songid = (uint64_t)offset + index;
    }
    *page = snapshot;
    return ESP_OK;
}

static void _test_snapshot_alloc(void)
{
    const music_playlist_ref_t ref =
    {
        .id = 7U,
        .dirid = 201U,
        .tid = 9U,
        .kind = 2U,
    };
    assert(music_queue_snapshot_alloc(NULL, 5U, 0U, 1U) == NULL);
    assert(music_queue_snapshot_alloc(&ref, 0U, 0U, 1U) == NULL);
    assert(music_queue_snapshot_alloc(&ref, 5U, 5U, 1U) == NULL);
    assert(music_queue_snapshot_alloc(&ref, 5U, 1U, 5U) == NULL);
    assert(music_queue_snapshot_alloc(&ref, 5U, 1U, 0U) == NULL);

    music_queue_snapshot_t *queue = music_queue_snapshot_alloc(&ref, 5U, 1U,
        2U);
    assert(queue != NULL);
    assert(queue->generation == 0U);
    assert(queue->ref.id == ref.id);
    assert(queue->ref.dirid == ref.dirid);
    assert(queue->ref.tid == ref.tid);
    assert(queue->ref.kind == ref.kind);
    assert(queue->total == 5U);
    assert(queue->offset == 1U);
    assert(queue->count == 2U);
    assert(queue->songs[0].songid == 0U);
    music_snapshot_release(queue);
}

static void _test_snapshot_from_playlist(void)
{
    const music_playlist_ref_t ref =
    {
        .id = 11U,
        .dirid = 201U,
        .tid = 12U,
        .kind = 1U,
    };
    music_playlist_snapshot_t *playlist = _alloc_page(0U, 2U, 3U);
    playlist->playlist.ref = ref;
    for (uint16_t index = 0U; index < playlist->count; ++index)
    {
        playlist->songs[index].songid = 100U + index;
    }
    music_queue_snapshot_t *queue =
        music_queue_snapshot_from_playlist(playlist);
    assert(queue != NULL);
    assert(queue->generation == 0U);
    assert(queue->ref.id == ref.id);
    assert(queue->total == 5U);
    assert(queue->offset == 2U);
    assert(queue->count == 3U);
    assert(queue->songs[0].songid == 100U);
    assert(queue->songs[2].songid == 102U);
    music_snapshot_release(queue);

    playlist->total = 4U;
    queue = music_queue_snapshot_from_playlist(playlist);
    assert(queue != NULL);
    assert(queue->total == 4U);
    assert(queue->count == 2U);
    assert(queue->songs[1].songid == 101U);
    music_snapshot_release(queue);

    playlist->total = 2U;
    playlist->offset = 2U;
    assert(music_queue_snapshot_from_playlist(playlist) == NULL);
    playlist->total = 70000U;
    playlist->offset = 0U;
    assert(music_queue_snapshot_from_playlist(playlist) == NULL);
    playlist->count = 0U;
    assert(music_queue_snapshot_from_playlist(playlist) == NULL);
    assert(music_queue_snapshot_from_playlist(NULL) == NULL);
    music_snapshot_release(playlist);
}

static void _test_fill_filters_removed(void)
{
    const music_playlist_ref_t ref = {.id = 3U};
    uint8_t removed[1] = {(uint8_t)((1U << 2U) | (1U << 5U))};
    const uint16_t expected[] = {0U, 1U, 3U, 4U, 6U, 7U};
    fake_page_source_t source =
    {
        .total = 8U,
        .page_size = 4U,
        .result = ESP_OK,
        .empty_offset = UINT16_MAX,
    };
    music_queue_snapshot_t *view = music_queue_snapshot_alloc(&ref, 6U, 0U,
        6U);
    assert(view != NULL);
    assert(music_queue_view_fill(view, 8U, removed, _fake_fetch,
                                 &source) == ESP_OK);
    assert(view->count == 6U);
    for (uint16_t index = 0U; index < view->count; ++index)
    {
        assert(view->songs[index].songid == expected[index]);
    }
    assert(source.calls == 2U);
    assert(source.offsets[0] == 0U);
    assert(source.offsets[1] == 4U);
    music_snapshot_release(view);
}

static void _test_fill_offset_window(void)
{
    const music_playlist_ref_t ref = {.id = 4U};
    uint8_t removed[1] = {(uint8_t)((1U << 2U) | (1U << 5U))};
    const uint16_t expected[] = {4U, 6U, 7U};
    fake_page_source_t source =
    {
        .total = 8U,
        .page_size = 8U,
        .result = ESP_OK,
        .empty_offset = UINT16_MAX,
    };
    music_queue_snapshot_t *view = music_queue_snapshot_alloc(&ref, 6U, 3U,
        3U);
    assert(view != NULL);
    assert(music_queue_view_fill(view, 8U, removed, _fake_fetch,
                                 &source) == ESP_OK);
    assert(view->count == 3U);
    for (uint16_t index = 0U; index < view->count; ++index)
    {
        assert(view->songs[index].songid == expected[index]);
    }
    assert(source.calls == 1U);
    assert(source.offsets[0] == 4U);
    music_snapshot_release(view);
}

static void _test_window_before_last_track(void)
{
    const music_playlist_ref_t ref = {.id = 4U};
    const uint8_t removed[6] = {1U};
    fake_page_source_t source =
    {
        .total = 42U,
        .page_size = 42U,
        .empty_offset = UINT16_MAX,
    };
    music_queue_snapshot_t *view = music_queue_snapshot_alloc(&ref, 41U, 20U, 20U);
    assert(view != NULL);
    assert(music_queue_view_fill(view, 42U, removed, _fake_fetch,
                                 &source) == ESP_OK);
    assert(view->count == 20U);
    assert(view->songs[0].songid == 21U);
    assert(view->songs[19].songid == 40U);
    assert(source.last_count == 20U);
    music_snapshot_release(view);
}

static void _test_fill_errors(void)
{
    const music_playlist_ref_t ref = {.id = 5U};
    uint8_t removed[1] = {0};
    fake_page_source_t source =
    {
        .total = 8U,
        .page_size = 4U,
        .result = ESP_ERR_TIMEOUT,
        .empty_offset = UINT16_MAX,
    };
    music_queue_snapshot_t *view = music_queue_snapshot_alloc(&ref, 6U, 0U,
        6U);
    assert(view != NULL);
    assert(music_queue_view_fill(NULL, 8U, removed, _fake_fetch,
                                 &source) == ESP_ERR_INVALID_ARG);
    assert(music_queue_view_fill(view, 8U, NULL, _fake_fetch,
                                 &source) == ESP_ERR_INVALID_ARG);
    assert(music_queue_view_fill(view, 8U, removed, NULL,
                                 &source) == ESP_ERR_INVALID_ARG);
    assert(music_queue_view_fill(view, 5U, removed, _fake_fetch,
                                 &source) == ESP_ERR_INVALID_ARG);
    assert(music_queue_view_fill(view, 8U, removed, _fake_fetch,
                                 &source) == ESP_ERR_TIMEOUT);
    music_snapshot_release(view);

    source.result = ESP_OK;
    source.empty_offset = 0U;
    source.empty_total = 8U;
    view = music_queue_snapshot_alloc(&ref, 6U, 0U, 6U);
    assert(view != NULL);
    assert(music_queue_view_fill(view, 8U, removed, _fake_fetch,
                                 &source) == ESP_ERR_INVALID_RESPONSE);
    music_snapshot_release(view);

    source.empty_offset = 4U;
    source.empty_total = 4U;
    view = music_queue_snapshot_alloc(&ref, 8U, 0U, 6U);
    assert(view != NULL);
    assert(music_queue_view_fill(view, 8U, removed, _fake_fetch,
                                 &source) == ESP_ERR_INVALID_RESPONSE);
    music_snapshot_release(view);

    uint8_t removed_all[1] = {0x03U};
    view = music_queue_snapshot_alloc(&ref, 4U, 2U, 2U);
    assert(view != NULL);
    assert(music_queue_view_fill(view, 4U, removed_all, _fake_fetch,
                                 &source) == ESP_ERR_INVALID_ARG);
    music_snapshot_release(view);
}

static void _test_last_source_track(void)
{
    const music_playlist_ref_t ref = {.id = 6U};
    const uint8_t removed[(UINT16_MAX + 7U) / 8U] = {1U};
    fake_page_source_t source =
    {
        .total = UINT16_MAX,
        .page_size = 20U,
        .empty_offset = UINT16_MAX,
    };
    music_queue_snapshot_t *view = music_queue_snapshot_alloc(
                                       &ref, UINT16_MAX - 1U, UINT16_MAX - 2U, 1U);
    assert(view != NULL);
    assert(music_queue_view_fill(view, UINT16_MAX, removed, _fake_fetch,
                                 &source) == ESP_OK);
    assert(source.calls == 1U);
    assert(source.last_count == 1U);
    assert(view->songs[0].songid == UINT16_MAX - 1U);
    music_snapshot_release(view);
}

static void _test_fill_page_limit(void)
{
    const music_playlist_ref_t ref = {.id = 6U};
    uint8_t removed[(100U + 7U) / 8U] = {0};
    fake_page_source_t source =
    {
        .total = 100U,
        .page_size = 1U,
        .result = ESP_OK,
        .empty_offset = UINT16_MAX,
    };
    music_queue_snapshot_t *view = music_queue_snapshot_alloc(&ref, 100U, 0U,
        100U);
    assert(view != NULL);
    assert(music_queue_view_fill(view, 100U, removed, _fake_fetch,
                                 &source) == ESP_ERR_INVALID_RESPONSE);
    assert(source.calls == 32U);
    music_snapshot_release(view);
}

int main(void)
{
    _test_snapshot_alloc();
    _test_snapshot_from_playlist();
    _test_fill_filters_removed();
    _test_fill_offset_window();
    _test_window_before_last_track();
    _test_fill_errors();
    _test_last_source_track();
    _test_fill_page_limit();
    return 0;
}
