#ifndef __CAMERA_PHOTO_H__
#define __CAMERA_PHOTO_H__

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAMERA_PHOTO_NAME_BYTES 256U

typedef struct camera_photo camera_photo_t;

/**
 * @brief Immutable result of an asynchronous camera save or album load job.
 *
 * pixels is owned by the job and remains valid until the final release of the
 * job. It is NULL for save jobs and for loads that did not decode an image.
 */
typedef struct camera_photo_result
{
    esp_err_t error;                        /**< ESP_OK on success, or the failure code. */
    char name[CAMERA_PHOTO_NAME_BYTES];      /**< Selected album file name, kept on decode failure. */
    uint32_t count;                         /**< Total visible album image count, when reported. */
    uint16_t width;                         /**< Decoded pixel width, 0 when no pixels are returned. */
    uint16_t height;                        /**< Decoded pixel height, 0 when no pixels are returned. */
    const uint16_t *pixels;                 /**< Decoded RGB565 pixels owned by the job, or NULL. */
    uint32_t generation;                    /**< SD mount generation of the admission lease. */
} camera_photo_result_t;

/**
 * @brief Return the generation of the currently mounted SD volume.
 *
 * @return Mounted SD generation, or 0 when unavailable or unmounted.
 */
uint32_t camera_photo_generation(void);

/**
 * @brief Start an asynchronous save of the 320x480 RGB565 camera preview.
 *
 * Must be called from the serialized UI context with *job == NULL. The full
 * preview is copied into job-owned memory before this call returns, so the
 * caller's pixels buffer is only borrowed for the duration of the call. The
 * worker holds one reference and the caller holds the other until release.
 *
 * @param job in/out handle; receives the new job on success.
 * @param pixels source RGB565 preview of CAMERA_PREVIEW_WIDTH x CAMERA_PREVIEW_HEIGHT.
 * @return ESP_OK on admission; ESP_ERR_INVALID_ARG for NULL arguments;
 *         ESP_ERR_INVALID_STATE when *job is not NULL or SD is unavailable;
 *         ESP_ERR_TIMEOUT when another photo job is active; ESP_ERR_NO_MEM on
 *         allocation or task creation failure.
 */
esp_err_t camera_photo_save(camera_photo_t **job, const uint16_t *pixels);

/**
 * @brief Start an asynchronous album load and decode.
 *
 * Must be called from the serialized UI context with *job == NULL. The cursor
 * (at most 255 bytes, NULL or empty for the highest entry) is copied before
 * return. Paging wraps at either end of the list.
 *
 * @param job in/out handle; receives the new job on success.
 * @param cursor file name cursor, or NULL/empty to start at the highest.
 * @param direction 0 for reload/exact cursor, +1 next lower, -1 previous higher.
 * @return ESP_OK on admission; ESP_ERR_INVALID_ARG for NULL job or a cursor
 *         longer than 255 bytes; ESP_ERR_INVALID_STATE when *job is not NULL or
 *         SD is unavailable; ESP_ERR_TIMEOUT when another photo job is active;
 *         ESP_ERR_NO_MEM on allocation or task creation failure.
 */
esp_err_t camera_photo_load(camera_photo_t **job, const char *cursor, int direction);

/**
 * @brief Poll a photo job for its completed result.
 *
 * Safe to call from the UI thread while the job is still running.
 *
 * @param job job handle, or NULL.
 * @return NULL while pending or when job is NULL; otherwise a pointer to the
 *         job-owned result that stays immutable until the final release.
 */
const camera_photo_result_t *camera_photo_poll(const camera_photo_t *job);

/**
 * @brief Release the caller's reference to a photo job and clear *job.
 *
 * Safe to call while the job is still running. An accepted save continues to
 * completion, and the worker frees the job and its buffers once the last
 * reference is dropped.
 *
 * @param job address of the caller's job handle, or NULL.
 */
void camera_photo_release(camera_photo_t **job);

#ifdef __cplusplus
}
#endif

#endif /* __CAMERA_PHOTO_H__ */
