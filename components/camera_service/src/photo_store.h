#ifndef __PHOTO_STORE_H__
#define __PHOTO_STORE_H__

#include <stddef.h>
#include <stdint.h>

#include "sd_storage_service.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PHOTO_NAME_BYTES 256U

/**
 * @brief Save a PNG image into DCIM on the mounted SD volume.
 *
 * The caller holds a valid generation-checked lease for the whole call. The
 * file is named IMG%05u.PNG, starting after the highest existing number and
 * wrapping to unused numbers after IMG99999.PNG. Existing files are preserved.
 *
 * @param usage is the held storage usage lease.
 * @param data points to the encoded PNG bytes.
 * @param size is the PNG byte count.
 * @return ESP_OK on success; ESP_ERR_NO_MEM when space is exhausted;
 *         ESP_ERR_INVALID_STATE when the volume is not mounted or the lease
 *         generation is stale; ESP_FAIL on another I/O failure.
 */
esp_err_t photo_store_save(const sd_storage_service_usage_t *usage,
                           const uint8_t *data, size_t size);

/**
 * @brief Select and read one album image from DCIM in descending name order.
 *
 * @param usage is the held storage usage lease.
 * @param cursor is the current file name, or NULL/empty to start at the highest.
 * @param direction is 0 for exact cursor (or highest), +1 for next lower name,
 *        and -1 for previous higher name, wrapping cyclically.
 * @param name receives the selected component name even if reading it fails.
 * @param count receives the total number of visible image files.
 * @param data receives a malloc'd buffer owned by the caller (free with free()).
 * @param size receives the byte count of the returned buffer.
 * @return ESP_OK on success; ESP_ERR_NOT_FOUND when DCIM is missing or empty;
 *         ESP_ERR_INVALID_SIZE when the selected file is empty or over 4 MiB;
 *         ESP_ERR_NO_MEM on allocation failure; ESP_FAIL on I/O failure.
 */
esp_err_t photo_store_read(const sd_storage_service_usage_t *usage,
                           const char *cursor, int direction,
                           char name[PHOTO_NAME_BYTES], uint32_t *count,
                           uint8_t **data, size_t *size);

#ifdef __cplusplus
}
#endif

#endif /* __PHOTO_STORE_H__ */
