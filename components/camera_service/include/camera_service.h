#ifndef __CAMERA_SERVICE_H__
#define __CAMERA_SERVICE_H__

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

struct bsp_camera_ops;

#if MT_CAMERA_SQUARE
#define CAMERA_PREVIEW_WIDTH 480U
#else
#define CAMERA_PREVIEW_WIDTH 320U
#endif
#define CAMERA_PREVIEW_HEIGHT 480U

typedef enum camera_service_state
{
    CAMERA_SERVICE_UNAVAILABLE = 0,
    CAMERA_SERVICE_IDLE,
    CAMERA_SERVICE_STARTING,
    CAMERA_SERVICE_STREAMING,
    CAMERA_SERVICE_ERROR,
} camera_service_state_t;

typedef struct camera_service_status
{
    camera_service_state_t state;
    esp_err_t error;
} camera_service_status_t;

/** @brief Preview controls, board connection and suggested polling intervals. */
typedef struct camera_service_capabilities
{
    const char *left_connector; /**< Static expansion socket label, or NULL for a ribbon cable. */
    bool mirror; /**< Both conversion paths support mirrored output. */
    bool flash; /**< The camera backend supplies a controllable fill light. */
    uint32_t initial_poll_ms; /**< Until the first frame of a new session. */
    uint32_t next_frame_ms; /**< After a successful preview acquisition. */
    uint32_t retry_frame_ms; /**< While waiting for a subsequent frame. */
} camera_service_capabilities_t;

typedef struct camera_preview
{
    const uint16_t *pixels;
    uint32_t sequence;
    bool flash; /**< One-shot illuminated capture, retained until borrowed. */
} camera_preview_t;

/**
 * @brief Initialize the camera service with a BSP operations table.
 *
 * init/deinit are called by runtime, and start/stop by UI. Each lifecycle stage
 * is serialized; calls from different stages must never overlap.
 *
 * @param ops Operations table, must remain valid until deinit. Not copied.
 * @return ESP_OK on success or when already initialized with the same ops,
 *         ESP_ERR_INVALID_ARG for NULL/incomplete ops,
 *         ESP_ERR_INVALID_STATE if initialized with different ops.
 */
esp_err_t camera_service_init(const struct bsp_camera_ops *ops);

/**
 * @brief Deinitialize the camera service.
 *
 * Called by runtime. Idempotent when not initialized.
 * Never force-releases borrowed preview slots: if a preview is still borrowed
 * or stop fails, the underlying session/buffers are preserved and the failure
 * is returned for a later retry.
 *
 * @return ESP_OK on success, or the stop error (borrowed slot, timeout, BSP stop error).
 */
esp_err_t camera_service_deinit(void);

/**
 * @brief Start streaming in a background worker.
 *
 * Called by UI, serialized with and never overlapping runtime lifecycle calls.
 * Idempotent when *session matches the active session
 * and streaming is running. *session must be 0 to request a new start.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG for NULL session,
 *         ESP_ERR_NOT_FOUND if camera unavailable, ESP_ERR_NO_MEM on allocation/task failure,
 *         ESP_ERR_INVALID_STATE on stale session or active conflicting session.
 */
esp_err_t camera_service_start(uint32_t *session);

/**
 * @brief Stop streaming and release preview buffers.
 *
 * Called by UI under the same non-overlapping stage contract as start.
 * Never frees buffers while a preview slot is borrowed.
 *
 * @return ESP_OK on success (or stale/zero session), ESP_ERR_INVALID_STATE if a frame is borrowed,
 *         ESP_ERR_TIMEOUT if the worker does not exit within 500 ms,
 *         or the BSP stop error if stopping the sensor fails (session kept for retry).
 */
esp_err_t camera_service_stop(uint32_t session);

/**
 * @brief Stop sensor DMA for a power action without revoking the UI's preview.
 * Call resume even on timeout when the power action is cancelled.
 * An interrupted flash requires a fresh start, including after a timeout.
 * Borrowed previews and completed flash captures survive a rollback. Ordinary
 * queued previews are discarded when the stream is cancelled.
 */
esp_err_t camera_service_suspend(uint32_t timeout_ms);

/** @brief Reopen admission and resume a parked worker after a cancelled shutdown. */
void camera_service_resume(void);

/**
 * @brief Read the preview contract without starting a session.
 * @return Board connection and timing even when the camera is unavailable.
 */
camera_service_capabilities_t camera_service_get_capabilities(void);

/**
 * @brief Mirror subsequent previews and their saved pixels horizontally.
 * @param session Active streaming session.
 * @param enabled Whether to mirror subsequent frames.
 * @return ESP_OK, ESP_ERR_NOT_SUPPORTED, or ESP_ERR_INVALID_STATE for a stale or busy session.
 */
esp_err_t camera_service_set_mirror(uint32_t session, bool enabled);

/**
 * @brief Request one illuminated preview. Completion is indicated by view.flash.
 * @param session Active streaming session. The capture worker owns the LED.
 * @return ESP_OK, ESP_ERR_NOT_SUPPORTED, or ESP_ERR_INVALID_STATE for a stale or busy session.
 */
esp_err_t camera_service_request_flash(uint32_t session);

/**
 * @brief Query current state and last error. Safe to call from UI task.
 */
esp_err_t camera_service_get_status(camera_service_status_t *status);

/**
 * @brief Borrow or swap a preview frame (in/out parameter).
 *
 * UI serial contract: call from the serialized LVGL timer context. On the first
 * borrow pass *view = {0} (view->pixels == NULL). While holding a frame, pass the
 * exact same view back on subsequent calls; any other concurrently borrowed view
 * is rejected with ESP_ERR_INVALID_STATE.
 *
 * Borrowing new frames is rejected once stop is requested or the service is in
 * CAMERA_SERVICE_ERROR. No new frame returns ESP_ERR_NOT_FOUND and leaves *view
 * unchanged and valid for continued display.
 *
 * @return ESP_OK when *view now references a (possibly new) frame,
 *         ESP_ERR_NOT_FOUND if no new frame is ready (old view unchanged),
 *         ESP_ERR_INVALID_ARG for NULL view, ESP_ERR_INVALID_STATE otherwise.
 */
esp_err_t camera_service_acquire_preview(uint32_t session, camera_preview_t *view);

/**
 * @brief Return a borrowed preview and clear *view to {0}.
 *
 * Allowed even after stop is requested or the service entered ERROR, as long as
 * session is still active. Matches slot by pointer, sequence and session.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG on NULL/unmatched view,
 *         ESP_ERR_INVALID_STATE on session mismatch.
 */
esp_err_t camera_service_release_preview(uint32_t session, camera_preview_t *view);

#ifdef __cplusplus
}
#endif

#endif /* __CAMERA_SERVICE_H__ */
