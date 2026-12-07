/**
 * @brief  NVS non-volatile storage component API
 *
 * K-V scalar layer: opens an NVS handle per operation and closes it after the
 * read or write.
 * Blob registry layer: fixed 16-slot pool with declaration, default value,
 * validation, and automatic loading.
 */

#ifndef __NV_STORAGE_H__
#define __NV_STORAGE_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Initialization ── */

/**
 * @brief Initialize the NVS storage component (initializes the default NVS
 *        partition).
 *
 * After success, this component exclusively owns the default partition
 * lifecycle until a successful deinit. Other components must not independently
 * init/deinit the default partition or retain an NVS handle across
 * nv_storage_deinit(). Re-entrant init during blob loading returns
 * ESP_ERR_INVALID_STATE.
 *
 * @return ESP_OK on success.
 */
esp_err_t nv_storage_init(void);

/**
 * @brief Deinitialize NVS and clear the blob registry.
 *
 * A failed cleanup retains component ownership and may be retried. While
 * cleanup is pending, all APIs except this function reject access. An active
 * blob load rejects deinit with ESP_ERR_INVALID_STATE instead of blocking.
 *
 * @return ESP_OK when released; ESP_ERR_INVALID_STATE during an active load;
 *         otherwise the retained NVS cleanup error.
 */
esp_err_t nv_storage_deinit(void);

/* ── K-V scalar layer (each operation: open -> read/write -> close) ── */

/**
 * @brief Store one unsigned 8-bit value.
 * @param key is a valid NVS key of at most 15 bytes.
 * @param value is the value to store.
 * @return ESP_OK on success, otherwise an ESP-IDF NVS error.
 */
esp_err_t nv_storage_set_u8(const char *key, uint8_t value);
/**
 * @brief Read one unsigned 8-bit value.
 * @param key is a valid NVS key of at most 15 bytes.
 * @param output receives the stored value.
 * @return ESP_OK on success, otherwise an ESP-IDF NVS error.
 */
esp_err_t nv_storage_get_u8(const char *key, uint8_t *output);

/**
 * @brief Store one unsigned 16-bit value.
 * @param key is a valid NVS key of at most 15 bytes.
 * @param value is the value to store.
 * @return ESP_OK on success, otherwise an ESP-IDF NVS error.
 */
esp_err_t nv_storage_set_u16(const char *key, uint16_t value);
/**
 * @brief Read one unsigned 16-bit value.
 * @param key is a valid NVS key of at most 15 bytes.
 * @param output receives the stored value.
 * @return ESP_OK on success, otherwise an ESP-IDF NVS error.
 */
esp_err_t nv_storage_get_u16(const char *key, uint16_t *output);

/**
 * @brief Store one unsigned 32-bit value.
 * @param key is a valid NVS key of at most 15 bytes.
 * @param value is the value to store.
 * @return ESP_OK on success, otherwise an ESP-IDF NVS error.
 */
esp_err_t nv_storage_set_u32(const char *key, uint32_t value);
/**
 * @brief Read one unsigned 32-bit value.
 * @param key is a valid NVS key of at most 15 bytes.
 * @param output receives the stored value.
 * @return ESP_OK on success, otherwise an ESP-IDF NVS error.
 */
esp_err_t nv_storage_get_u32(const char *key, uint32_t *output);

/**
 * @brief Store a string in NVS.
 * @param key is the key name (NVS keys are at most 15 characters).
 * @param val is the NUL-terminated string value.
 * @return ESP_OK on success.
 */
esp_err_t nv_storage_set_str(const char *key, const char *val);

/**
 * @brief Read a string from NVS.
 * @param key is the key name.
 * @param out is the caller-provided output buffer.
 * @param size is the buffer capacity on input and the actual string length
 *             including '\0' on output. If the buffer is too small, returns
 *             ESP_ERR_NVS_INVALID_LENGTH and writes the required size through
 *             *size.
 * @return ESP_OK on success.
 */
esp_err_t nv_storage_get_str(const char *key, char *out, size_t *size);

/**
 * @brief Store a binary blob in NVS.
 * @param key is the key name.
 * @param data is the data pointer.
 * @param len is the data length.
 * @return ESP_OK on success.
 */
esp_err_t nv_storage_set_blob(const char *key, const void *data, size_t len);

/**
 * @brief Read a binary blob from NVS.
 * @param key is the key name.
 * @param out is the caller-provided output buffer.
 * @param size is the buffer capacity on input and the actual data length on
 *             output. If the buffer is too small, returns
 *             ESP_ERR_NVS_INVALID_LENGTH and writes the required size through
 *             *size.
 * @return ESP_OK on success.
 */
esp_err_t nv_storage_get_blob(const char *key, void *out, size_t *size);

/**
 * @brief Erase the specified key from NVS.
 * @param key is the key name.
 * @return ESP_OK on success; ESP_ERR_NVS_NOT_FOUND when the key is absent.
 */
esp_err_t nv_storage_erase_key(const char *key);

/* ── Blob registry layer (fixed pool of 16 slots) ── */

/**
 * @brief Blob default-value generation callback.
 *        Called on first start or validation failure; writes the default value
 *        into the candidate buffer.
 * @param data is a component-owned temporary candidate buffer, valid only
 *             during the callback and must not be retained.
 * @param size is the buffer size passed at registration.
 * @return ESP_OK on success.
 */
typedef esp_err_t (*nv_storage_blob_default_cb_t)(void *data, size_t size);

/**
 * @brief Blob validation callback.
 * @param data is temporary candidate data read from NVS, valid only during the
 *             callback and must not be retained.
 * @param size is the data size.
 * @return true when the data is valid.
 * @return false when the data is invalid; triggers default-value regeneration.
 */
typedef bool (*nv_storage_blob_validate_cb_t)(const void *data, size_t size);

/**
 * @brief Register a blob in the fixed pool.
 *
 * After registration, call nv_storage_blob_load_all() to run the load logic:
 *   1. present in NVS and valid -> load directly into the data pointer
 *   2. absent from NVS -> call default_cb to generate the initial value ->
 *      write it to NVS
 *   3. present but size mismatch -> call default_cb to regenerate -> write back
 *   4. present but validate_cb returns false -> call default_cb -> write back
 *
 * @param key is the key name (copied at registration; need not remain alive
 *            after the call returns).
 * @param data is the data buffer (blob load/default write target); it must
 *             remain valid until a successful deinit clears the registry.
 * @param size is the data buffer size.
 * @param default_cb is the default-value callback (must not be NULL); it must
 *                   remain valid until a successful deinit.
 * @param validate_cb is the validation callback (may be NULL, meaning
 *                    size-only validation); when non-NULL it must remain valid
 *                    until a successful deinit.
 * The registry is frozen during loading; re-entrant registration returns
 * ESP_ERR_INVALID_STATE.
 *
 * @return ESP_OK on success; ESP_ERR_NO_MEM when the pool is full (all 16 slots
 *         occupied).
 */
esp_err_t nv_storage_blob_register(const char *key, void *data, size_t size,
                                   nv_storage_blob_default_cb_t default_cb,
                                   nv_storage_blob_validate_cb_t validate_cb);

/**
 * @brief Load all registered blobs.
 *
 * For each registered blob entry, runs NVS read -> validation -> default-value
 * fallback. The registry lock is not held while callbacks run; loading,
 * registration, or deinit re-entry returns ESP_ERR_INVALID_STATE, while the
 * scalar NVS API remains usable. Normally called once during system startup.
 *
 * @return ESP_OK when all loads succeed; otherwise the first failing entry's
 *         error.
 */
esp_err_t nv_storage_blob_load_all(void);

#ifdef __cplusplus
}
#endif

#endif /* __NV_STORAGE_H__ */
