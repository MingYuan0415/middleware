#ifndef __MUSIC_QUEUE_VIEW_H__
#define __MUSIC_QUEUE_VIEW_H__

#include "music_service.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Fetch one source-playlist page while materializing a queue view.
 *
 * @param context is the caller context passed to music_queue_view_fill().
 * @param offset is the first source-playlist index to fetch.
 * @param count is the maximum number of tracks to request.
 * @param page receives a referenced snapshot owned by the caller.
 */
typedef esp_err_t (*music_queue_page_fetch_fn)(
    void *context, uint16_t offset, uint16_t count,
    music_playlist_snapshot_t **page);

/**
 * @brief Allocate one materialized queue window.
 *
 * The range must already fit within @p total. The generation field is left
 * zero because generation assignment belongs to the service owner.
 *
 * @return snapshot with one caller reference, or NULL on invalid input or
 * allocation failure.
 */
music_queue_snapshot_t *music_queue_snapshot_alloc(
    const music_playlist_ref_t *ref, uint16_t total, uint16_t offset,
    uint16_t count);

/**
 * @brief Convert one loaded playlist page into a queue window.
 *
 * A zero playlist total is treated as offset + count. The copied count is
 * clamped to the playlist total. The generation field is left zero.
 *
 * @return snapshot with one caller reference, or NULL on invalid input or
 * allocation failure.
 */
music_queue_snapshot_t *music_queue_snapshot_from_playlist(
    const music_playlist_snapshot_t *playlist);

/**
 * @brief Materialize a queue window from paged source-playlist responses.
 *
 * Removed source entries are filtered out. The window range and reference are
 * carried by @p view; @p source_total and @p removed describe the source
 * playlist. Each fetched page is released before the function returns.
 * On failure the caller still owns @p view.
 *
 * @return ESP_OK, or a fetch/allocation/validation error.
 */
esp_err_t music_queue_view_fill(
    music_queue_snapshot_t *view, uint16_t source_total,
    const uint8_t *removed,
    music_queue_page_fetch_fn fetch, void *fetch_context);

#ifdef __cplusplus
}
#endif

#endif /* __MUSIC_QUEUE_VIEW_H__ */
