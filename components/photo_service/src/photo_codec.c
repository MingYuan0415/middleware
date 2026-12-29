#include "photo_codec.h"
#include "photo_service.h"

#include <limits.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"
#include "png.h"
#include "zlib.h"

#define PHOTO_MAX_DIMENSION 2048U
#define PHOTO_MAX_PIXELS (2U * 1024U * 1024U)

typedef struct photo_png_memory
{
    const uint8_t *data;
    size_t size;
    size_t offset;
} photo_png_memory_t;

typedef struct photo_png_writer
{
    uint8_t *data;
    size_t capacity;
    size_t written;
} photo_png_writer_t;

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

static bool _photo_bad_dimensions(uint32_t width, uint32_t height,
                                  uint16_t max_width, uint16_t max_height,
                                  bool exact, uint16_t *actual_width, uint16_t *actual_height)
{
    if (exact && (width != max_width || height != max_height))
    {
        if (width <= UINT16_MAX && height <= UINT16_MAX)
        {
            *actual_width = (uint16_t)width;
            *actual_height = (uint16_t)height;
        }
        return true;
    }
    return width == 0U || height == 0U ||
           width > PHOTO_MAX_DIMENSION || height > PHOTO_MAX_DIMENSION ||
           width * height > PHOTO_MAX_PIXELS;
}

static void _photo_fit_dimensions(uint32_t source_width,
                                  uint32_t source_height,
                                  uint32_t max_width,
                                  uint32_t max_height,
                                  uint16_t *width, uint16_t *height)
{
    /* Source axes are limited to 2048, so products with uint16_t bounds fit. */
    uint32_t fitted_width = source_width;
    uint32_t fitted_height = source_height;

    if (fitted_width > max_width || fitted_height > max_height)
    {
        if (fitted_width * max_height > fitted_height * max_width)
        {
            fitted_width = max_width;
            fitted_height =
                source_height * max_width / source_width;
        }
        else
        {
            fitted_height = max_height;
            fitted_width =
                source_width * max_height / source_height;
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

static void _photo_png_read(png_structp png_ptr, png_bytep out,
                            png_size_t length)
{
    photo_png_memory_t *memory = png_get_io_ptr(png_ptr);

    if (memory == NULL || memory->offset > memory->size ||
            length > memory->size - memory->offset)
    {
        png_error(png_ptr, "truncated PNG");
        return;
    }
    memcpy(out, memory->data + memory->offset, (size_t)length);
    memory->offset += (size_t)length;
}

static inline uint16_t _photo_rgb565(uint32_t red, uint32_t green, uint32_t blue)
{
    return (uint16_t)(((red & 0xF8U) << 8) | ((green & 0xFCU) << 3) | (blue >> 3));
}

static void _photo_half_rgb_row(const uint8_t *top_row, const uint8_t *bottom_row,
                                uint16_t *out, uint32_t out_width)
{
    for (uint32_t out_x = 0U; out_x < out_width; ++out_x)
    {
        const uint8_t *top = top_row + (size_t)(out_x * 2U) * 3U;
        const uint8_t *bottom = bottom_row + (size_t)(out_x * 2U) * 3U;
        const uint8_t *samples[4] = {top, top + 3U, bottom, bottom + 3U};
        uint32_t red = 0U;
        uint32_t green = 0U;
        uint32_t blue = 0U;
        for (uint32_t sample = 0U; sample < 4U; ++sample)
        {
            red += samples[sample][0] >> 3;
            green += samples[sample][1] >> 2;
            blue += samples[sample][2] >> 3;
        }
        out[out_x] = (uint16_t)(((red / 4U) << 11) |
                                ((green / 4U) << 5) | (blue / 4U));
    }
}

static esp_err_t _photo_decode_png(const uint8_t *data, size_t size,
                                   uint16_t max_width, uint16_t max_height,
                                   bool exact, uint16_t **pixels,
                                   uint16_t *width, uint16_t *height)
{
    esp_err_t volatile err = ESP_OK;
    png_structp png_ptr = NULL;
    png_infop info_ptr = NULL;
    png_bytep volatile row = NULL;
    uint16_t *volatile out = NULL;
    photo_png_memory_t memory = {data, size, 0U};
    png_uint_32 png_width = 0U;
    png_uint_32 png_height = 0U;
    int bit_depth = 0;
    int color_type = 0;
    int interlace_type = 0;
    int compression_type = 0;
    int filter_method = 0;
    int channels = 0;
    uint16_t out_width = 0U;
    uint16_t out_height = 0U;
    bool has_alpha = false;

    png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (png_ptr == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    info_ptr = png_create_info_struct(png_ptr);
    if (info_ptr == NULL)
    {
        png_destroy_read_struct(&png_ptr, NULL, NULL);
        return ESP_ERR_NO_MEM;
    }
    if (setjmp(png_jmpbuf(png_ptr)) != 0)
    {
        err = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    png_set_read_fn(png_ptr, &memory, _photo_png_read);
    png_read_info(png_ptr, info_ptr);
    png_get_IHDR(png_ptr, info_ptr, &png_width, &png_height, &bit_depth,
                 &color_type, &interlace_type, &compression_type,
                 &filter_method);
    if (_photo_bad_dimensions(png_width, png_height, max_width, max_height, exact, width, height))
    {
        err = ESP_ERR_INVALID_SIZE;
        goto exit;
    }
    _photo_fit_dimensions(png_width, png_height, max_width, max_height,
                          &out_width, &out_height);
    if (color_type == PNG_COLOR_TYPE_PALETTE)
    {
        png_set_palette_to_rgb(png_ptr);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
    {
        png_set_expand_gray_1_2_4_to_8(png_ptr);
    }
    has_alpha = (color_type & PNG_COLOR_MASK_ALPHA) != 0 ||
                png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS) != 0U;
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS) != 0U)
    {
        png_set_tRNS_to_alpha(png_ptr);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY ||
            color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
    {
        png_set_gray_to_rgb(png_ptr);
    }
    if (bit_depth == 16)
    {
        png_set_strip_16(png_ptr);
    }
    const bool interlaced = interlace_type == PNG_INTERLACE_ADAM7;
    const int passes = png_set_interlace_handling(png_ptr);
    png_read_update_info(png_ptr, info_ptr);
    channels = png_get_channels(png_ptr, info_ptr);
    const png_size_t row_bytes = png_get_rowbytes(png_ptr, info_ptr);
    if ((has_alpha && channels != 4) || (!has_alpha && channels != 3) ||
            (size_t)row_bytes != (size_t)png_width * (size_t)channels)
    {
        err = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    const bool full_rgb = !interlaced && !has_alpha &&
                          out_width == png_width && out_height == png_height;
    const bool half_rgb = !interlaced && !has_alpha && bit_depth == 8 &&
                          color_type == PNG_COLOR_TYPE_RGB &&
                          out_width * 2U == png_width &&
                          out_height * 2U == png_height;
    row = calloc(half_rgb ? 2U : 1U, row_bytes);
    if (row == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    out = calloc((size_t)out_width * out_height, sizeof(*out));
    if (out == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    for (int pass = 0; pass < passes; ++pass)
    {
        for (uint32_t y = 0U; y < png_height; ++y)
        {
            png_read_row(png_ptr, row, NULL);
            if (full_rgb)
            {
                /* The transformed row is already opaque RGB888 at the output size. */
                const uint8_t *src = row;
                uint16_t *dst = out + (size_t)y * out_width;
                for (uint32_t x = 0U; x < out_width; ++x, src += 3)
                {
                    dst[x] = _photo_rgb565(src[0], src[1], src[2]);
                }
                continue;
            }
            if (half_rgb)
            {
                png_bytep bottom_row = row + row_bytes;
                png_read_row(png_ptr, bottom_row, NULL);
                _photo_half_rgb_row(row, bottom_row,
                                    out + (size_t)(y / 2U) * out_width,
                                    out_width);
                ++y;
                continue;
            }
            if (interlaced && !PNG_ROW_IN_INTERLACE_PASS(y, pass))
            {
                continue;
            }
            /* Only sample rows used by the output. Do not retain a source-sized RGBA frame. */
            const uint32_t out_y_begin = (y * out_height + png_height - 1U) / png_height;
            const uint32_t out_y_end = ((y + 1U) * out_height + png_height - 1U) / png_height;
            for (uint32_t out_y = out_y_begin; out_y < out_y_end; ++out_y)
            {
                for (uint32_t out_x = 0U; out_x < out_width; ++out_x)
                {
                    const uint32_t source_x = out_x * png_width / out_width;
                    if (interlaced &&
                            !PNG_COL_IN_INTERLACE_PASS(source_x, pass))
                    {
                        continue;
                    }
                    const uint8_t *pixel = row +
                                           (size_t)source_x * (size_t)channels;
                    const uint32_t alpha =
                        has_alpha ? (uint32_t)pixel[3] : 255U;
                    const uint32_t red = (uint32_t)pixel[0] * alpha / 255U;
                    const uint32_t green = (uint32_t)pixel[1] * alpha / 255U;
                    const uint32_t blue = (uint32_t)pixel[2] * alpha / 255U;
                    out[(size_t)out_y * out_width + out_x] = _photo_rgb565(red, green, blue);
                }
            }
        }
    }
    png_read_end(png_ptr, NULL);
    *pixels = out;
    out = NULL;
    *width = out_width;
    *height = out_height;

exit:
    free((void *)out);
    free((void *)row);
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
    return err;
}

static void _photo_jpeg_scale_dimensions(uint32_t source_width,
        uint32_t source_height,
        uint16_t fit_width,
        uint16_t fit_height,
        uint16_t *scale_width,
        uint16_t *scale_height)
{
    *scale_width = 0U;
    *scale_height = 0U;
    if (source_width < 8U || source_height < 8U ||
            (fit_width == source_width && fit_height == source_height))
    {
        return;
    }
    const uint32_t min_width = 8U * ((source_width + 63U) / 64U);
    const uint32_t min_height = 8U * ((source_height + 63U) / 64U);
    const uint32_t max_width = 8U * (source_width / 8U);
    const uint32_t max_height = 8U * (source_height / 8U);
    uint32_t width = ((uint32_t)fit_width + 7U) & ~7U;
    uint32_t height = ((uint32_t)fit_height + 7U) & ~7U;

    if (width < min_width)
    {
        width = min_width;
    }
    if (height < min_height)
    {
        height = min_height;
    }
    if (width > max_width || height > max_height ||
            (width == source_width && height == source_height))
    {
        return;
    }
    *scale_width = (uint16_t)width;
    *scale_height = (uint16_t)height;
}

static esp_err_t _photo_decode_jpeg(const uint8_t *data, size_t size,
                                    uint16_t max_width, uint16_t max_height,
                                    bool exact, uint16_t **pixels,
                                    uint16_t *width, uint16_t *height)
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
    jpeg_dec_header_info_t header;
    jpeg_dec_io_t io =
    {
        .inbuf = (uint8_t *)data,
        .inbuf_len = 0,
        .inbuf_remain = 0,
        .outbuf = NULL,
        .out_size = 0,
    };

    if (size > (size_t)INT_MAX)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    io.inbuf_len = (int)size;
    if (jpeg_dec_open(&config, &decoder) != JPEG_ERR_OK)
    {
        decoder = NULL;
        return ESP_ERR_NOT_SUPPORTED;
    }
    memset(&header, 0, sizeof(header));
    if (jpeg_dec_parse_header(decoder, &io, &header) != JPEG_ERR_OK)
    {
        err = ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    if (_photo_bad_dimensions(header.width, header.height, max_width, max_height,
                              exact, width, height))
    {
        err = ESP_ERR_INVALID_SIZE;
        goto exit;
    }

    uint16_t out_width = 0U;
    uint16_t out_height = 0U;
    _photo_fit_dimensions(header.width, header.height, max_width, max_height,
                          &out_width, &out_height);
    uint16_t scale_width = 0U;
    uint16_t scale_height = 0U;
    _photo_jpeg_scale_dimensions(header.width, header.height,
                                 out_width, out_height,
                                 &scale_width, &scale_height);
    uint16_t decoded_width = header.width;
    uint16_t decoded_height = header.height;
    if (scale_width != 0U && scale_height != 0U)
    {
        jpeg_dec_close(decoder);
        decoder = NULL;
        config.scale.width = scale_width;
        config.scale.height = scale_height;
        if (jpeg_dec_open(&config, &decoder) != JPEG_ERR_OK)
        {
            decoder = NULL;
            err = ESP_ERR_NOT_SUPPORTED;
            goto exit;
        }
        memset(&io, 0, sizeof(io));
        io.inbuf = (uint8_t *)data;
        io.inbuf_len = (int)size;
        memset(&header, 0, sizeof(header));
        if (jpeg_dec_parse_header(decoder, &io, &header) != JPEG_ERR_OK)
        {
            err = ESP_ERR_INVALID_RESPONSE;
            goto exit;
        }
        decoded_width = scale_width;
        decoded_height = scale_height;
    }

    const size_t expected_size =
        (size_t)decoded_width * decoded_height * sizeof(uint16_t);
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
    out = malloc((size_t)out_width * out_height * sizeof(*out));
    if (out == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    if (decoded_width == out_width && decoded_height == out_height)
    {
        memcpy(out, decoded, expected_size);
    }
    else
    {
        for (uint32_t y = 0U; y < out_height; ++y)
        {
            const uint32_t source_y = y * decoded_height / out_height;
            for (uint32_t x = 0U; x < out_width; ++x)
            {
                const uint32_t source_x = x * decoded_width / out_width;
                const size_t source_offset =
                    ((size_t)source_y * decoded_width + source_x) * 2U;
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

static void _photo_png_write(png_structp png_ptr, png_bytep bytes, png_size_t length)
{
    photo_png_writer_t *writer = png_get_io_ptr(png_ptr);
    if (writer == NULL || writer->written > writer->capacity ||
            length > writer->capacity - writer->written)
    {
        png_error(png_ptr, "PNG output exceeds buffer");
        return;
    }
    memcpy(writer->data + writer->written, bytes, length);
    writer->written += length;
}

static esp_err_t _photo_encode_rows(const uint16_t *pixels, uint8_t *row,
                                    photo_png_writer_t *writer)
{
    png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (png_ptr == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (info_ptr == NULL)
    {
        png_destroy_write_struct(&png_ptr, NULL);
        return ESP_ERR_NO_MEM;
    }
    if (setjmp(png_jmpbuf(png_ptr)) != 0)
    {
        png_destroy_write_struct(&png_ptr, &info_ptr);
        return ESP_FAIL;
    }
    png_set_write_fn(png_ptr, writer, _photo_png_write, NULL);
    png_set_IHDR(png_ptr, info_ptr, PHOTO_CAPTURE_WIDTH, PHOTO_CAPTURE_HEIGHT,
                 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_set_sRGB(png_ptr, info_ptr, PNG_sRGB_INTENT_PERCEPTUAL);
    /* Adjacent pixels tend to share channel values. Code their differences
     * without spending time searching noisy frames for repeated strings. */
    png_set_filter(png_ptr, PNG_FILTER_TYPE_BASE, PNG_FILTER_SUB);
    png_set_compression_level(png_ptr, 1);
    png_set_compression_strategy(png_ptr, Z_HUFFMAN_ONLY);
    png_write_info(png_ptr, info_ptr);

    for (size_t y = 0U; y < PHOTO_CAPTURE_HEIGHT; ++y)
    {
        for (size_t x = 0U; x < PHOTO_CAPTURE_WIDTH; ++x)
        {
            const uint16_t pixel = pixels[y * PHOTO_CAPTURE_WIDTH + x];
            const uint8_t red = (uint8_t)(pixel >> 11);
            const uint8_t green = (pixel >> 5) & 0x3FU;
            const uint8_t blue = pixel & 0x1FU;
            row[3U * x] = (uint8_t)((red << 3) | (red >> 2));
            row[3U * x + 1U] = (uint8_t)((green << 2) | (green >> 4));
            row[3U * x + 2U] = (uint8_t)((blue << 3) | (blue >> 2));
        }
        png_write_row(png_ptr, row);
    }
    png_write_end(png_ptr, info_ptr);
    png_destroy_write_struct(&png_ptr, &info_ptr);
    return ESP_OK;
}

esp_err_t photo_codec_encode(const uint16_t *pixels, uint8_t **data,
                             size_t *size)
{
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

    /* Keep both allocations in the caller of setjmp so that a libpng error
     * can unwind without invalidating their ownership. */
    const png_image image =
    {
        .width = PHOTO_CAPTURE_WIDTH,
        .height = PHOTO_CAPTURE_HEIGHT,
        .format = PNG_FORMAT_RGB,
    };
    photo_png_writer_t writer = {.capacity = PNG_IMAGE_PNG_SIZE_MAX(image)};
    writer.data = malloc(writer.capacity);
    uint8_t *row = malloc(PNG_IMAGE_ROW_STRIDE(image));
    if (writer.data == NULL || row == NULL)
    {
        free(writer.data);
        free(row);
        return ESP_ERR_NO_MEM;
    }
    const esp_err_t result = _photo_encode_rows(pixels, row, &writer);
    free(row);
    if (result != ESP_OK)
    {
        free(writer.data);
        return result;
    }
    *data = writer.data;
    *size = writer.written;
    return ESP_OK;
}

static esp_err_t _photo_codec_decode(const uint8_t *data, size_t size,
                                     uint16_t max_width, uint16_t max_height,
                                     bool exact, uint16_t **pixels,
                                     uint16_t *width, uint16_t *height)
{
    if (pixels == NULL || width == NULL || height == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *pixels = NULL;
    *width = 0U;
    *height = 0U;
    if (data == NULL || size == 0U ||
            max_width == 0U || max_height == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (_photo_png_signature(data, size))
    {
        return _photo_decode_png(data, size, max_width, max_height, exact,
                                 pixels, width, height);
    }
    if (_photo_jpeg_signature(data, size))
    {
        return _photo_decode_jpeg(data, size, max_width, max_height, exact,
                                  pixels, width, height);
    }
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t photo_codec_fit(const uint8_t *data, size_t size,
                          uint16_t max_width, uint16_t max_height,
                          uint16_t **pixels, uint16_t *width,
                          uint16_t *height)
{
    return _photo_codec_decode(data, size, max_width, max_height, false,
                               pixels, width, height);
}

esp_err_t photo_codec_exact(const uint8_t *data, size_t size,
                            uint16_t exact_width, uint16_t exact_height,
                            uint16_t **pixels, uint16_t *width,
                            uint16_t *height)
{
    return _photo_codec_decode(data, size, exact_width, exact_height, true,
                               pixels, width, height);
}
