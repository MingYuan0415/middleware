#ifndef __PHOTO_SERVICE_H__
#define __PHOTO_SERVICE_H__

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PHOTO_DIRECTORY "DCIM"
#define PHOTO_NAME_BYTES 256U
#if MT_CAMERA_SQUARE
#define PHOTO_CAPTURE_WIDTH 480U
#else
#define PHOTO_CAPTURE_WIDTH 320U
#endif
#define PHOTO_CAPTURE_HEIGHT 480U

typedef struct photo_job photo_job_t;

/** @brief File metadata sorted by decreasing modification time, then decreasing name. */
typedef struct photo_entry
{
    const char *name;
    int64_t modified;
} photo_entry_t;

/** @brief Immutable job result. All referenced storage belongs to the job. */
typedef struct photo_result
{
    esp_err_t error;
    uint32_t generation;
    uint32_t revision;
    const photo_entry_t *entries;
    uint32_t count;
    char name[PHOTO_NAME_BYTES];
    uint16_t width;
    uint16_t height;
    const uint16_t *pixels;
} photo_result_t;

/** @brief Return the current media mount generation, or zero when unavailable. */
uint32_t photo_service_generation(void);

/** @brief Return the current media content revision without performing I/O. */
uint32_t photo_service_revision(void);

/**
 * @brief Build a validated path relative to the media mount directory.
 *
 * The name must be a single visible image file name without path separators.
 * A failed call leaves the destination empty when it has usable capacity and
 * never returns a truncated path.
 *
 * @param name Exact image file name inside PHOTO_DIRECTORY.
 * @param path Destination buffer receiving "DCIM/name" on success.
 * @param capacity Destination buffer size in bytes.
 * @return ESP_OK on success; ESP_ERR_INVALID_ARG for a null argument or an
 *         invalid name; ESP_ERR_INVALID_SIZE when capacity is insufficient.
 */
esp_err_t photo_service_relative_path(const char *name, char *path, size_t capacity);

/** @brief Copy a PHOTO_CAPTURE_WIDTH x PHOTO_CAPTURE_HEIGHT RGB565 preview for asynchronous PNG publication.
 * The caller supplies an empty job slot. ESP_ERR_TIMEOUT means another job is busy.
 * A successful result includes the published name and volume version.
 */
esp_err_t photo_service_save(photo_job_t **job, const uint16_t *pixels);

/** @brief Start a DCIM metadata scan. An empty album yields count zero. */
esp_err_t photo_service_index(photo_job_t **job);

/** @brief Load an exact indexed name, fitting the image inside the requested bounds.
 * The expected volume version is checked before and after the read. As with save
 * and index, pass an empty job slot and retry ESP_ERR_TIMEOUT after the active job.
 */
esp_err_t photo_service_load(photo_job_t **job, const char *name,
                             uint32_t generation, uint32_t revision,
                             uint16_t max_width, uint16_t max_height);

/**
 * @brief Load an image without resizing. On a dimension mismatch the job returns
 * ESP_ERR_INVALID_SIZE with no pixels and the original dimensions when representable.
 * @param job Empty slot to poll and release as for photo_service_load().
 * @param name Filename in DCIM.
 * @param generation Expected media mount generation.
 * @param revision Expected content revision.
 * @param width Required source width in pixels.
 * @param height Required source height in pixels.
 * @return ESP_OK on admission, ESP_ERR_TIMEOUT when busy, or an admission error.
 */
esp_err_t photo_service_load_exact(photo_job_t **job, const char *name,
                                   uint32_t generation, uint32_t revision,
                                   uint16_t width, uint16_t height);

/** @brief Return NULL while pending. Completed results are valid until release. */
const photo_result_t *photo_service_poll(const photo_job_t *job);

/**
 * @brief Share a completed result without copying its pixels or holding a storage lease.
 * @param job A job for which the caller holds a reference.
 * @return An independently releasable reference, or NULL for a missing or pending job.
 */
photo_job_t *photo_service_retain(photo_job_t *job);

/** @brief Drop the caller reference and clear the slot. Accepted saves still finish. */
void photo_service_release(photo_job_t **job);

#ifdef __cplusplus
}
#endif
#endif /* __PHOTO_SERVICE_H__ */
