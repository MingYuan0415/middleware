#ifndef __DEVICE_STREAM_H__
#define __DEVICE_STREAM_H__

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Borrowed byte stream valid only during one file handler invocation. */
typedef struct device_stream device_stream_t;

/**
 * @brief Process one accepted file session on a dedicated runtime worker.
 *
 * The runtime owns the stream and binding ID. Copy the ID for resume records.
 * One reader and one writer may run concurrently. Join all helpers before
 * returning. Return after the last write to let the phone drain and close.
 * @param stream Session I/O handle.
 * @param binding_id Opaque persistent identity of this committed bond.
 * @param ctx Registration context.
 */
typedef void (*device_stream_file_handler_t)(device_stream_t *stream,
        const uint8_t binding_id[16], void *ctx);

/**
 * @brief Install the file handler before host startup.
 * @param handler Callback, or NULL to disable file sessions.
 * @param ctx Caller-owned context valid through all callbacks.
 * @return ESP_OK or ESP_ERR_INVALID_STATE during host operation or teardown.
 */
esp_err_t device_stream_set_file_handler(device_stream_file_handler_t handler, void *ctx);

/**
 * @brief Read one or more available bytes independent of SDU boundaries.
 * @param stream Live session.
 * @param buffer Destination.
 * @param capacity Positive destination size in bytes.
 * @param received Byte count, zero on error.
 * @param timeout_ms Wait budget in milliseconds, zero for polling.
 * @return ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE on close.
 */
esp_err_t device_stream_read(device_stream_t *stream, void *buffer, size_t capacity,
                             size_t *received, uint32_t timeout_ms);

/**
 * @brief Write all bytes in order. On failure a prefix may have been queued.
 * @param stream Live session.
 * @param buffer Source bytes.
 * @param size Byte count.
 * @param timeout_ms Wait budget for the entire write, zero for polling.
 * @return ESP_OK when queued, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_ARG or
 *         ESP_ERR_INVALID_STATE on close.
 */
esp_err_t device_stream_write(device_stream_t *stream, const void *buffer, size_t size,
                              uint32_t timeout_ms);

/**
 * @brief Abort the session and interrupt both directions of blocked I/O.
 * @param stream Borrowed session handle. Ownership stays with the runtime.
 */
void device_stream_close(device_stream_t *stream);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_STREAM_H__ */
