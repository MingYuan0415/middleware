#ifndef __PHOTO_STORE_H__
#define __PHOTO_STORE_H__

#include <stddef.h>
#include <stdint.h>

#include "photo_service.h"
#include "sd_storage_service.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Save a PNG image into DCIM on the mounted media volume.
 *
 * The caller holds a valid generation-checked lease for the whole call. The
 * file is named IMG%05u.PNG, starting after the highest existing number and
 * wrapping to unused numbers after IMG99999.PNG. Existing files are preserved.
 *
 * @param usage is the held storage usage lease.
 * @param data points to the encoded PNG bytes.
 * @param size is the PNG byte count.
 * @param name receives the published IMG%05u.PNG name on success; empty on
 *             failure.
 * @return ESP_OK on success; ESP_ERR_INVALID_SIZE when space is exhausted;
 *         ESP_ERR_INVALID_STATE when the volume is not mounted or the lease
 *         generation is stale; ESP_FAIL on another I/O failure.
 */
esp_err_t photo_store_save(const sd_storage_service_usage_t *usage,
                           const uint8_t *data, size_t size,
                           char name[PHOTO_NAME_BYTES]);

/**
 * @brief List visible regular image files in DCIM.
 *
 * Entries are sorted by decreasing modification time, then decreasing bytewise
 * name. Symlinks, non-regular files, hidden names, names with path separators,
 * and non-image extensions are excluded. A missing DCIM yields an empty list.
 *
 * @param usage is the held storage usage lease.
 * @param entries receives a heap array owned by the caller; free it with
 *                photo_store_free(). NULL when the album is empty.
 * @param count receives the number of returned entries.
 * @return ESP_OK on success; ESP_ERR_INVALID_STATE when the volume is not
 *         mounted or the lease generation is stale; ESP_ERR_NO_MEM on allocation
 *         failure; ESP_FAIL on I/O failure.
 */
esp_err_t photo_store_index(const sd_storage_service_usage_t *usage,
                            photo_entry_t **entries, uint32_t *count);

/**
 * @brief Read one exact visible regular image file from DCIM.
 *
 * No directory scan is performed. The name must be a single visible image
 * component without path separators; symlinks and non-regular files are
 * rejected.
 *
 * @param usage is the held storage usage lease.
 * @param name is the exact component file name to read.
 * @param data receives a malloc'd buffer owned by the caller (free with free()).
 * @param size receives the byte count of the returned buffer.
 * @return ESP_OK on success; ESP_ERR_INVALID_ARG for an invalid component name;
 *         ESP_ERR_NOT_FOUND when the file does not exist;
 *         ESP_ERR_INVALID_STATE when the volume is not mounted or the lease
 *         generation is stale; ESP_ERR_INVALID_SIZE when the file is empty or
 *         over 4 MiB; ESP_ERR_NO_MEM on allocation failure; ESP_FAIL on I/O
 *         failure.
 */
esp_err_t photo_store_read(const sd_storage_service_usage_t *usage,
                           const char *name, uint8_t **data, size_t *size);

/**
 * @brief Free an index result returned by photo_store_index().
 *
 * @param entries is the entry array to release, or NULL.
 * @param count is the number of entries in the array.
 */
void photo_store_free(const photo_entry_t *entries, uint32_t count);

#ifdef __cplusplus
}
#endif

#endif /* __PHOTO_STORE_H__ */
