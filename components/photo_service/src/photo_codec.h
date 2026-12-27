#ifndef __PHOTO_CODEC_H__
#define __PHOTO_CODEC_H__

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Encode the fixed 320x480 RGB565 preview as a lossless RGB PNG.
 *
 * @param pixels points to the packed RGB565 little-endian preview pixels.
 * @param data receives a malloc'd PNG buffer owned by the caller.
 * @param size receives the encoded PNG byte count.
 * @return ESP_OK on success; ESP_ERR_INVALID_ARG for NULL parameters;
 *         ESP_ERR_NO_MEM on allocation failure; ESP_FAIL on encode failure.
 */
esp_err_t photo_codec_encode(const uint16_t *pixels, uint8_t **data,
                             size_t *size);

/**
 * @brief Decode a PNG or baseline JPEG into a fitted RGB565 image.
 *
 * PNG alpha is composited on black. The output preserves aspect ratio, fits
 * within the given maximum bounds without upscaling. Non-interlaced opaque
 * 8-bit RGB PNGs at an exact 2:1 reduction average quantized RGB565 channels
 * per 2x2 block; other reductions use nearest sampling.
 *
 * @param data points to the encoded image bytes.
 * @param size is the encoded byte count.
 * @param max_width is the maximum output width in pixels; must be non-zero.
 * @param max_height is the maximum output height in pixels; must be non-zero.
 * @param pixels receives malloc'd packed RGB565 little-endian pixels owned by
 *        the caller.
 * @param width receives the output width.
 * @param height receives the output height.
 * @return ESP_OK on success; ESP_ERR_INVALID_ARG for invalid arguments;
 *         ESP_ERR_INVALID_SIZE for unsupported image dimensions;
 *         ESP_ERR_NO_MEM on allocation failure; ESP_ERR_INVALID_RESPONSE for
 *         invalid or unsupported image data.
 */
esp_err_t photo_codec_fit(const uint8_t *data, size_t size,
                          uint16_t max_width, uint16_t max_height,
                          uint16_t **pixels, uint16_t *width,
                          uint16_t *height);

/**
 * @brief Decode a PNG or baseline JPEG only at an exact source resolution.
 *
 * Decoding and RGB565 output match photo_codec_fit when the source dimensions
 * equal exact_width and exact_height. A source with any other dimensions is
 * rejected before scaling or pixel decoding; width and height then report the
 * source dimensions.
 *
 * @param data points to the encoded image bytes.
 * @param size is the encoded byte count.
 * @param exact_width is the required source and output width in pixels.
 * @param exact_height is the required source and output height in pixels.
 * @param pixels receives malloc'd packed RGB565 little-endian pixels owned by
 *        the caller.
 * @param width receives the output width, or the source width on mismatch.
 * @param height receives the output height, or the source height on mismatch.
 * @return ESP_OK on success; ESP_ERR_INVALID_ARG for invalid arguments;
 *         ESP_ERR_INVALID_SIZE for unsupported or mismatched dimensions;
 *         ESP_ERR_NO_MEM on allocation failure; ESP_ERR_INVALID_RESPONSE for
 *         invalid or unsupported image data.
 */
esp_err_t photo_codec_exact(const uint8_t *data, size_t size,
                            uint16_t exact_width, uint16_t exact_height,
                            uint16_t **pixels, uint16_t *width,
                            uint16_t *height);

#ifdef __cplusplus
}
#endif

#endif /* __PHOTO_CODEC_H__ */
