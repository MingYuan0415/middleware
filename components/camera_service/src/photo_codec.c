#include "photo_codec.h"

#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "camera_service.h"
#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"
#include "png.h"

#define PHOTO_MAX_DIMENSION 2048U
#define PHOTO_MAX_PIXELS (2U * 1024U * 1024U)

static bool _photo_png_signature(const uint8_t *data, size_t size)
{
    static const uint8_t signature[8] =
    {
        0x89U, 'P', 'N', 'G', 0x0DU, 0x0AU, 0x1AU, 0x0AU,
    };
    return size >= sizeof(signature) &&
           memcmp(data, signature, sizeof(signature)) == 0;
}

static bool _photo_jpeg_signature(const uint8_t *data, size_t size)
{
    return size >= 2U && data[0] == 0xFFU && data[1] == 0xD8U;
}

static bool _photo_bad_dimensions(uint32_t width, uint32_t height)
{
    return width == 0U || height == 0U ||
           width > PHOTO_MAX_DIMENSION || height > PHOTO_MAX_DIMENSION ||
           width * height > PHOTO_MAX_PIXELS;
}

static void _photo_fit_dimensions(uint32_t source_width,
                                  uint32_t source_height,
                                  uint16_t *width, uint16_t *height)
{
    uint32_t fitted_width = source_width;
    uint32_t fitted_height = source_height;

    if (fitted_width > CAMERA_PREVIEW_WIDTH ||
            fitted_height > CAMERA_PREVIEW_HEIGHT)
    {
        if (fitted_width * CAMERA_PREVIEW_HEIGHT > fitted_height * CAMERA_PREVIEW_WIDTH)
        {
            fitted_width = CAMERA_PREVIEW_WIDTH;
            fitted_height = source_height * CAMERA_PREVIEW_WIDTH / source_width;
        }
        else
        {
            fitted_height = CAMERA_PREVIEW_HEIGHT;
            fitted_width = source_width * CAMERA_PREVIEW_HEIGHT / source_height;
        }
        if (fitted_width == 0U)
        {
            fitted_width = 1U;
        }
        if (fitted_height == 0U)
        {
            fitted_height = 1U;
        }
    }
    *width = (uint16_t)fitted_width;
    *height = (uint16_t)fitted_height;
}

static esp_err_t _photo_decode_png(const uint8_t *data, size_t size,
                                   uint16_t **pixels, uint16_t *width,
                                   uint16_t *height)
{
    esp_err_t err = ESP_OK;
    png_image png = {.version = PNG_IMAGE_VERSION};
    uint8_t *rgba = NULL;
    uint16_t *out = NULL;

    if (!png_image_begin_read_from_memory(&png, data, size))
    {
        err = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    if (_photo_bad_dimensions(png.width, png.height))
    {
        err = ESP_ERR_INVALID_SIZE;
        goto exit;
    }
    png.format = PNG_FORMAT_RGBA;
    const size_t rgba_size = PNG_IMAGE_SIZE(png);
    rgba = malloc(rgba_size);
    if (rgba == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    if (!png_image_finish_read(&png, NULL, rgba, 0, NULL))
    {
        err = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }

    uint16_t out_width = 0U;
    uint16_t out_height = 0U;
    _photo_fit_dimensions(png.width, png.height, &out_width, &out_height);
    out = malloc((size_t)out_width * out_height * sizeof(*out));
    if (out == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    for (uint32_t y = 0U; y < out_height; ++y)
    {
        const uint32_t source_y = y * png.height / out_height;
        for (uint32_t x = 0U; x < out_width; ++x)
        {
            const uint32_t source_x = x * png.width / out_width;
            const uint8_t *pixel = rgba +
                                   ((size_t)source_y * png.width + source_x) * 4U;
            const uint32_t alpha = pixel[3];
            const uint32_t red = (uint32_t)pixel[0] * alpha / 255U;
            const uint32_t green = (uint32_t)pixel[1] * alpha / 255U;
            const uint32_t blue = (uint32_t)pixel[2] * alpha / 255U;
            out[(size_t)y * out_width + x] =
                (uint16_t)(((red & 0xF8U) << 8) |
                           ((green & 0xFCU) << 3) |
                           (blue >> 3));
        }
    }
    *pixels = out;
    out = NULL;
    *width = out_width;
    *height = out_height;

exit:
    free(out);
    free(rgba);
    png_image_free(&png);
    return err;
}

static esp_err_t _photo_decode_jpeg(const uint8_t *data, size_t size,
                                    uint16_t **pixels, uint16_t *width,
                                    uint16_t *height)
{
    esp_err_t err = ESP_OK;
    jpeg_dec_handle_t decoder = NULL;
    uint8_t *decoded = NULL;
    uint16_t *out = NULL;
    jpeg_dec_config_t config =
    {
        .output_type = JPEG_PIXEL_FORMAT_RGB565_LE,
        .scale = {0, 0},
        .clipper = {0, 0},
        .rotate = JPEG_ROTATE_0D,
        .block_enable = false,
    };

    if (size > (size_t)INT_MAX)
    {
        err = ESP_ERR_INVALID_SIZE;
        goto exit;
    }
    if (jpeg_dec_open(&config, &decoder) != JPEG_ERR_OK)
    {
        decoder = NULL;
        err = ESP_ERR_NOT_SUPPORTED;
        goto exit;
    }
    jpeg_dec_io_t io =
    {
        .inbuf = (uint8_t *)data,
        .inbuf_len = (int)size,
        .inbuf_remain = 0,
    };
    jpeg_dec_header_info_t header;
    memset(&header, 0, sizeof(header));
    if (jpeg_dec_parse_header(decoder, &io, &header) != JPEG_ERR_OK)
    {
        err = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    if (_photo_bad_dimensions(header.width, header.height))
    {
        err = ESP_ERR_INVALID_SIZE;
        goto exit;
    }
    const size_t expected_size =
        (size_t)header.width * header.height * sizeof(uint16_t);
    int output_size = 0;
    if (jpeg_dec_get_outbuf_len(decoder, &output_size) != JPEG_ERR_OK ||
            output_size <= 0 || (size_t)output_size != expected_size)
    {
        err = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    decoded = jpeg_calloc_align((size_t)output_size, 16);
    if (decoded == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    io.outbuf = decoded;
    io.out_size = output_size;
    if (jpeg_dec_process(decoder, &io) != JPEG_ERR_OK ||
            io.out_size != output_size)
    {
        err = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }

    uint16_t out_width = 0U;
    uint16_t out_height = 0U;
    _photo_fit_dimensions(header.width, header.height, &out_width,
                          &out_height);
    out = malloc((size_t)out_width * out_height * sizeof(*out));
    if (out == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    if (out_width == header.width && out_height == header.height)
    {
        memcpy(out, decoded, expected_size);
    }
    else
    {
        for (uint32_t y = 0U; y < out_height; ++y)
        {
            const uint32_t source_y = y * header.height / out_height;
            for (uint32_t x = 0U; x < out_width; ++x)
            {
                const uint32_t source_x = x * header.width / out_width;
                const size_t source_offset =
                    ((size_t)source_y * header.width + source_x) * 2U;
                out[(size_t)y * out_width + x] =
                    (uint16_t)(decoded[source_offset] |
                               ((uint16_t)decoded[source_offset + 1U] << 8));
            }
        }
    }
    *pixels = out;
    out = NULL;
    *width = out_width;
    *height = out_height;

exit:
    free(out);
    if (decoded != NULL)
    {
        jpeg_free_align(decoded);
    }
    if (decoder != NULL)
    {
        jpeg_dec_close(decoder);
    }
    return err;
}

esp_err_t photo_codec_encode(const uint16_t *pixels, uint8_t **data,
                             size_t *size)
{
    esp_err_t err = ESP_OK;
    png_image png;
    uint8_t *rgb = NULL;
    uint8_t *png_data = NULL;

    if (data == NULL || size == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *data = NULL;
    *size = 0U;
    if (pixels == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    memset(&png, 0, sizeof(png));
    png.version = PNG_IMAGE_VERSION;
    png.width = CAMERA_PREVIEW_WIDTH;
    png.height = CAMERA_PREVIEW_HEIGHT;
    png.format = PNG_FORMAT_RGB;
    png.flags = PNG_IMAGE_FLAG_FAST;
    const size_t pixel_count =
        (size_t)CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT;
    const size_t rgb_size = PNG_IMAGE_SIZE(png);
    rgb = malloc(rgb_size);
    if (rgb == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    for (size_t index = 0U; index < pixel_count; ++index)
    {
        const uint16_t pixel = pixels[index];
        const uint8_t red = (uint8_t)((pixel >> 11) & 0x1FU);
        const uint8_t green = (uint8_t)((pixel >> 5) & 0x3FU);
        const uint8_t blue = (uint8_t)(pixel & 0x1FU);
        rgb[index * 3U] = (uint8_t)((red << 3) | (red >> 2));
        rgb[index * 3U + 1U] = (uint8_t)((green << 2) | (green >> 4));
        rgb[index * 3U + 2U] = (uint8_t)((blue << 3) | (blue >> 2));
    }

    const size_t capacity = (size_t)PNG_IMAGE_PNG_SIZE_MAX(png);
    png_data = malloc(capacity);
    if (png_data == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    png_alloc_size_t written = (png_alloc_size_t)capacity;
    if (!png_image_write_to_memory(&png, png_data, &written, 0, rgb, 0, NULL) ||
            written == 0U || (size_t)written > capacity)
    {
        err = ESP_FAIL;
        goto exit;
    }
    *data = png_data;
    *size = (size_t)written;
    png_data = NULL;

exit:
    free(png_data);
    free(rgb);
    return err;
}

esp_err_t photo_codec_decode(const uint8_t *data, size_t size,
                             uint16_t **pixels, uint16_t *width,
                             uint16_t *height)
{
    if (pixels == NULL || width == NULL || height == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *pixels = NULL;
    *width = 0U;
    *height = 0U;
    if (data == NULL || size == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (_photo_png_signature(data, size))
    {
        return _photo_decode_png(data, size, pixels, width, height);
    }
    if (_photo_jpeg_signature(data, size))
    {
        return _photo_decode_jpeg(data, size, pixels, width, height);
    }
    return ESP_ERR_INVALID_RESPONSE;
}
