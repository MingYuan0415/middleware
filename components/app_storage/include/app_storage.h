#ifndef __APP_STORAGE_H__
#define __APP_STORAGE_H__

#include "esp_err.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Visit one stored key during directory enumeration. */
typedef bool (*app_storage_visit_fn_t)(const char *key, void *context);

/**
 * @brief Initialize application file storage without touching the filesystem.
 *
 * @param root_directory is copied and stored; trailing slashes are removed.
 *        The supplied path must be 1 to 239 bytes.
 *
 * @return ESP_OK on success; ESP_ERR_INVALID_ARG for an invalid root path;
 *         ESP_ERR_INVALID_STATE when already initialized; ESP_ERR_NO_MEM when
 *         the internal mutex cannot be created.
 *
 * @note app_storage_deinit() must run before the component is initialized
 *       again.
 */
esp_err_t app_storage_init(const char *root_directory);

/**
 * @brief Release the active component state and stop file operations.
 *
 * The internal recursive mutex is retained for a later initialization; no
 * filesystem files are removed.
 *
 * @return ESP_OK on success; ESP_ERR_INVALID_STATE when not initialized.
 */
esp_err_t app_storage_deinit(void);

/**
 * @brief Atomically store one payload under an application key.
 *
 * The payload is prefixed with a versioned header carrying its length and
 * CRC-32, written to a temporary sibling file, flushed, closed, and renamed
 * over the previous file. On any failure the temporary file is removed and
 * the previous file stays unchanged.
 *
 * @param app_id is 1 to 16 characters from [a-z0-9_].
 * @param key is 1 to 32 characters from [a-z0-9_-].
 * @param data is the payload; NULL is allowed only when length is zero.
 * @param length is the payload byte count, at most 16384 bytes.
 *
 * @return ESP_OK on success; ESP_ERR_INVALID_STATE when not initialized;
 *         ESP_ERR_INVALID_ARG for an invalid name or data pointer;
 *         ESP_ERR_INVALID_SIZE when length exceeds 16384 bytes; otherwise the
 *         underlying filesystem error.
 */
esp_err_t app_storage_write(const char *app_id, const char *key,
                            const void *data, size_t length);

/**
 * @brief Read one stored payload after validating its envelope and CRC.
 *
 * When data is NULL and capacity is zero, only the payload length is queried.
 * When the buffer is too small, no payload bytes are written, the required
 * length is stored in *length, and ESP_ERR_INVALID_SIZE is returned.
 *
 * @param app_id is a valid application identifier.
 * @param key is a valid key.
 * @param data receives the payload, or NULL for a length query.
 * @param capacity is the size of data in bytes.
 * @param length receives the payload size; must not be NULL.
 *
 * @return ESP_OK on success; ESP_ERR_INVALID_STATE when not initialized;
 *         ESP_ERR_INVALID_ARG for an invalid name or buffer combination;
 *         ESP_ERR_NOT_FOUND when the key does not exist;
 *         ESP_ERR_INVALID_CRC when the CRC check fails;
 *         ESP_ERR_INVALID_RESPONSE for a malformed envelope;
 *         ESP_ERR_INVALID_SIZE when capacity is too small; otherwise the
 *         underlying filesystem error.
 */
esp_err_t app_storage_read(const char *app_id, const char *key,
                           void *data, size_t capacity, size_t *length);

/**
 * @brief Remove one stored payload and any pending temporary file.
 *
 * @param app_id is a valid application identifier.
 * @param key is a valid key.
 *
 * @return ESP_OK on success; ESP_ERR_INVALID_STATE when not initialized;
 *         ESP_ERR_INVALID_ARG for an invalid name; ESP_ERR_NOT_FOUND when no
 *         stored file exists; otherwise the underlying filesystem error.
 */
esp_err_t app_storage_remove(const char *app_id, const char *key);

/**
 * @brief Enumerate every stored key for an application.
 *
 * Pending temporary files are validated first: valid ones are promoted over
 * their final file, invalid ones are removed. The visitor is then called once
 * per legal key file; returning false stops enumeration early. A missing
 * application directory is treated as an empty store.
 *
 * @param app_id is a valid application identifier.
 * @param visit is called for each key.
 * @param context is passed through to visit.
 *
 * @return ESP_OK on success; ESP_ERR_INVALID_STATE when not initialized;
 *         ESP_ERR_INVALID_ARG for an invalid name or NULL visitor; otherwise
 *         the underlying filesystem error.
 */
esp_err_t app_storage_list(const char *app_id,
                           app_storage_visit_fn_t visit, void *context);

#ifdef __cplusplus
}
#endif

#endif /* __APP_STORAGE_H__ */
