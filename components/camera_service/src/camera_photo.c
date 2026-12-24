#include "camera_photo.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "camera_service.h"
#include "photo_codec.h"
#include "photo_store.h"
#include "sd_storage_service.h"

struct camera_photo
{
    atomic_int refs;
    atomic_bool done;
    sd_storage_service_usage_t usage;
    int direction;
    char cursor[CAMERA_PHOTO_NAME_BYTES];
    uint16_t *input;
    camera_photo_result_t result;
};

_Static_assert(PHOTO_NAME_BYTES == CAMERA_PHOTO_NAME_BYTES, "Photo name capacity mismatch");
static atomic_bool s_busy;

static void _camera_photo_unref(camera_photo_t *job)
{
    if (atomic_fetch_sub_explicit(&job->refs, 1, memory_order_acq_rel) == 1)
    {
        free((void *)job->result.pixels);
        free(job);
    }
}

static void _camera_photo_worker(void *arg)
{
    camera_photo_t *job = (camera_photo_t *)arg;
    uint8_t *data = NULL;
    size_t size = 0U;
    esp_err_t err = ESP_OK;

    job->result.generation = job->usage.generation;
    if (job->input != NULL)
    {
        err = photo_codec_encode(job->input, &data, &size);
        if (err == ESP_OK)
        {
            err = photo_store_save(&job->usage, data, size);
        }
        free(job->input);
    }
    else
    {
        err = photo_store_read(&job->usage, job->cursor, job->direction,
                               job->result.name, &job->result.count,
                               &data, &size);
        if (err == ESP_OK)
        {
            uint16_t *pixels = NULL;
            uint16_t width = 0U;
            uint16_t height = 0U;

            err = photo_codec_decode(data, size, &pixels, &width, &height);
            if (err == ESP_OK)
            {
                job->result.pixels = pixels;
                job->result.width = width;
                job->result.height = height;
            }
        }
    }
    job->result.error = err;
    free(data);

    (void)sd_storage_service_usage_release(&job->usage);
    atomic_store_explicit(&s_busy, false, memory_order_release);
    atomic_store_explicit(&job->done, true, memory_order_release);

    _camera_photo_unref(job);
    vTaskDelete(NULL);
}

uint32_t camera_photo_generation(void)
{
    sd_storage_service_snapshot_t snapshot = {0};

    if (sd_storage_service_get_snapshot(&snapshot) != ESP_OK || !snapshot.mounted)
    {
        return 0U;
    }
    return snapshot.generation;
}

static esp_err_t _camera_photo_start(camera_photo_t **job, const uint16_t *pixels,
                                     const char *cursor, int direction)
{
    if (job == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (*job != NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (atomic_exchange_explicit(&s_busy, true, memory_order_acquire))
    {
        return ESP_ERR_TIMEOUT;
    }

    camera_photo_t *created = NULL;
    sd_storage_service_usage_t usage = {0};
    const sd_storage_service_usage_kind_t kind = pixels != NULL ?
        SD_STORAGE_SERVICE_USAGE_SESSION : SD_STORAGE_SERVICE_USAGE_ACCESS;
    esp_err_t err = sd_storage_service_usage_acquire(kind, &usage);
    if (err != ESP_OK)
    {
        goto exit;
    }

    created = calloc(1U, sizeof(*created));
    if (created == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    atomic_init(&created->refs, 2);
    atomic_init(&created->done, false);
    created->usage = usage;
    created->direction = direction;
    if (pixels != NULL)
    {
        const size_t bytes = CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT * sizeof(*pixels);
        created->input = malloc(bytes);
        if (created->input == NULL)
        {
            err = ESP_ERR_NO_MEM;
            goto exit;
        }
        memcpy(created->input, pixels, bytes);
    }
    else if (cursor != NULL)
    {
        memcpy(created->cursor, cursor, strlen(cursor) + 1U);
    }

    if (xTaskCreatePinnedToCore(_camera_photo_worker, "camera_photo",
                                12U * 1024U, created, 4, NULL, 0) != pdPASS)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    *job = created;
    return ESP_OK;

exit:
    if (created != NULL)
    {
        free(created->input);
        free(created);
    }
    if (usage.token != 0U)
    {
        (void)sd_storage_service_usage_release(&usage);
    }
    atomic_store_explicit(&s_busy, false, memory_order_release);
    return err;
}

esp_err_t camera_photo_save(camera_photo_t **job, const uint16_t *pixels)
{
    if (pixels == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return _camera_photo_start(job, pixels, NULL, 0);
}

esp_err_t camera_photo_load(camera_photo_t **job, const char *cursor, int direction)
{
    if (direction < -1 || direction > 1 ||
            (cursor != NULL && strnlen(cursor, CAMERA_PHOTO_NAME_BYTES) >= CAMERA_PHOTO_NAME_BYTES))
    {
        return ESP_ERR_INVALID_ARG;
    }
    return _camera_photo_start(job, NULL, cursor, direction);
}

const camera_photo_result_t *camera_photo_poll(const camera_photo_t *job)
{
    if (job == NULL || !atomic_load_explicit(&job->done, memory_order_acquire))
    {
        return NULL;
    }
    return &job->result;
}

void camera_photo_release(camera_photo_t **job)
{
    if (job == NULL || *job == NULL)
    {
        return;
    }
    camera_photo_t *target = *job;
    *job = NULL;
    _camera_photo_unref(target);
}
