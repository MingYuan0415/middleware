#include "photo_service.h"
#ifdef MT_CAMERA_PROBE
    #include "camera_probe.h"
#endif

#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "photo_codec.h"
#include "photo_store.h"
#include "sd_storage_service.h"

struct photo_job
{
    atomic_int refs;
    atomic_bool done;
    sd_storage_service_usage_t usage;
    uint16_t max_width;
    uint16_t max_height;
    bool exact;
    uint16_t *input;
    photo_result_t result;
};

static atomic_bool s_busy;

static void _photo_service_unref(photo_job_t *job)
{
    if (atomic_fetch_sub_explicit(&job->refs, 1, memory_order_acq_rel) == 1)
    {
        photo_store_free(job->result.entries, job->result.count);
        free((void *)job->result.pixels);
        free(job);
    }
}

static void _photo_service_worker(void *arg)
{
    photo_job_t *job = (photo_job_t *)arg;
    uint8_t *data = NULL;
    size_t size = 0U;
    esp_err_t err = ESP_OK;

    photo_result_t *result = &job->result;
    if (job->input != NULL)
    {
        err = photo_codec_encode(job->input, &data, &size);
        if (err == ESP_OK)
        {
            err = photo_store_save(&job->usage, data, size, result->name);
        }
#ifdef MT_CAMERA_PROBE
        if (camera_probe_readback(job->input))
        {
            uint8_t *saved = NULL;
            size_t saved_size = 0;
            if (err == ESP_OK)
            {
                (void)photo_store_read(&job->usage, result->name, &saved, &saved_size);
            }
            camera_probe_photo(saved, saved_size, result->name);
        }
#endif
        free(job->input);
        result->revision = photo_service_revision();
    }
    else if (result->name[0] == '\0')
    {
        photo_entry_t *entries = NULL;
        err = photo_store_index(&job->usage, &entries, &result->count);
        result->entries = entries;
    }
    else if (atomic_load_explicit(&job->refs, memory_order_acquire) > 1)
    {
        err = photo_store_read(&job->usage, result->name, &data, &size);
        if (err == ESP_OK && atomic_load_explicit(&job->refs, memory_order_acquire) > 1)
        {
            uint16_t *pixels = NULL;
            if (job->exact)
            {
                err = photo_codec_exact(data, size, job->max_width, job->max_height,
                                        &pixels, &result->width, &result->height);
            }
            else
            {
                err = photo_codec_fit(data, size, job->max_width, job->max_height,
                                      &pixels, &result->width, &result->height);
            }
            result->pixels = pixels;
        }
    }
    if (err == ESP_OK && (result->generation != photo_service_generation() ||
                          result->revision != photo_service_revision()))
    {
        err = ESP_ERR_INVALID_STATE;
    }
    job->result.error = err;
    free(data);

    (void)sd_storage_service_usage_release(&job->usage);
    atomic_store_explicit(&s_busy, false, memory_order_release);
    atomic_store_explicit(&job->done, true, memory_order_release);

    _photo_service_unref(job);
    vTaskDelete(NULL);
}

uint32_t photo_service_generation(void)
{
    sd_storage_service_snapshot_t snapshot = {0};

    if (sd_storage_service_get_snapshot(&snapshot) != ESP_OK || !snapshot.mounted)
    {
        return 0U;
    }
    return snapshot.generation;
}

uint32_t photo_service_revision(void)
{
    return sd_storage_service_content_revision();
}

static esp_err_t _photo_service_start(photo_job_t **job, const uint16_t *pixels,
                                      const char *name, uint32_t generation, uint32_t revision,
                                      uint16_t max_width, uint16_t max_height, bool exact)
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

    photo_job_t *created = NULL;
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
    created->result.generation = usage.generation;
    created->result.revision = photo_service_revision();
    if (name != NULL && (generation != usage.generation || revision != created->result.revision))
    {
        err = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    if (pixels != NULL)
    {
        const size_t bytes = PHOTO_CAPTURE_WIDTH * PHOTO_CAPTURE_HEIGHT * sizeof(*pixels);
        created->input = malloc(bytes);
        if (created->input == NULL)
        {
            err = ESP_ERR_NO_MEM;
            goto exit;
        }
        memcpy(created->input, pixels, bytes);
    }
    else if (name != NULL)
    {
        memcpy(created->result.name, name, strlen(name) + 1U);
        created->max_width = max_width;
        created->max_height = max_height;
        created->exact = exact;
    }

    if (xTaskCreatePinnedToCore(_photo_service_worker, "photo_service",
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

esp_err_t photo_service_save(photo_job_t **job, const uint16_t *pixels)
{
    if (pixels == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return _photo_service_start(job, pixels, NULL, 0, 0, 0, 0, false);
}

esp_err_t photo_service_index(photo_job_t **job)
{
    return _photo_service_start(job, NULL, NULL, 0, 0, 0, 0, false);
}

static esp_err_t _photo_service_load(photo_job_t **job, const char *name,
                                     uint32_t generation, uint32_t revision,
                                     uint16_t width, uint16_t height, bool exact)
{
    if (name == NULL || name[0] == '\0' || strnlen(name, PHOTO_NAME_BYTES) >= PHOTO_NAME_BYTES ||
            strpbrk(name, "/\\") != NULL || width == 0U || height == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return _photo_service_start(job, NULL, name, generation, revision, width, height, exact);
}

esp_err_t photo_service_load(photo_job_t **job, const char *name,
                             uint32_t generation, uint32_t revision,
                             uint16_t max_width, uint16_t max_height)
{
    return _photo_service_load(job, name, generation, revision,
                               max_width, max_height, false);
}

esp_err_t photo_service_load_exact(photo_job_t **job, const char *name,
                                   uint32_t generation, uint32_t revision,
                                   uint16_t width, uint16_t height)
{
    return _photo_service_load(job, name, generation, revision,
                               width, height, true);
}

const photo_result_t *photo_service_poll(const photo_job_t *job)
{
    if (job == NULL || !atomic_load_explicit(&job->done, memory_order_acquire))
    {
        return NULL;
    }
    return &job->result;
}

photo_job_t *photo_service_retain(photo_job_t *job)
{
    if (photo_service_poll(job) == NULL)
    {
        return NULL;
    }
    atomic_fetch_add_explicit(&job->refs, 1, memory_order_relaxed);
    return job;
}

void photo_service_release(photo_job_t **job)
{
    if (job == NULL || *job == NULL)
    {
        return;
    }
    photo_job_t *target = *job;
    *job = NULL;
    _photo_service_unref(target);
}
