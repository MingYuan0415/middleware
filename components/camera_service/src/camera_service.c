#include "camera_service.h"

#include <stdbool.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#ifdef ESP_PLATFORM
    #include "esp_heap_caps.h"
#endif
#include "bsp_hal.h"

#define SRC_WIDTH 1280U
#define SRC_HEIGHT 960U
#define CROP_X 320U
#define MAX_BAD_FRAMES 20U
#define ACQUIRE_TIMEOUT_MS 50U
#define STOP_WAIT_MS 500U

typedef enum slot_state
{
    SLOT_FREE = 0,
    SLOT_READY,
    SLOT_BORROWED,
} slot_state_t;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static const struct bsp_camera_ops *s_ops = NULL;
static uint32_t s_generation = 0U;
static uint32_t s_session = 0U;
static bool s_stop_requested = false;
static bool s_worker_exited = true;
static camera_service_status_t s_status = {CAMERA_SERVICE_UNAVAILABLE, ESP_OK};
static esp_err_t s_bsp_stop_err = ESP_OK;
static uint16_t *s_bufs[2] = {NULL, NULL};
static slot_state_t s_slot_state[2] = {SLOT_FREE, SLOT_FREE};
static uint32_t s_slot_seq[2] = {0U, 0U};
static uint32_t s_publish_seq = 0U;

static void *_alloc_frame_buf(void)
{
#ifdef ESP_PLATFORM
    return heap_caps_malloc(CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT * sizeof(uint16_t),
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT * sizeof(uint16_t));
#endif
}

static void _set_error(esp_err_t err)
{
    taskENTER_CRITICAL(&s_lock);
    s_status.state = CAMERA_SERVICE_ERROR;
    s_status.error = err;
    taskEXIT_CRITICAL(&s_lock);
}

static bool _valid_frame(const bsp_camera_frame_t *frame)
{
    if (frame->data == NULL || frame->width != SRC_WIDTH || frame->height != SRC_HEIGHT ||
            frame->pixel_format != BSP_CAMERA_PIXEL_FORMAT_RGB565 || frame->stride < SRC_WIDTH * 2U)
    {
        return false;
    }
    uint64_t needed = (uint64_t)(frame->height - 1U) * (uint64_t)frame->stride + (uint64_t)(SRC_WIDTH * 2U);
    return needed <= (uint64_t)frame->size;
}

static void _crop_frame(const bsp_camera_frame_t *frame, uint16_t *dst)
{
    const uint8_t *base = (const uint8_t *)frame->data;
    for (uint32_t row = 0; row < CAMERA_PREVIEW_HEIGHT; ++row)
    {
        const uint8_t *src = base + (size_t)(row * 2U) * frame->stride + CROP_X * 2U;
        for (uint32_t col = 0; col < CAMERA_PREVIEW_WIDTH; ++col)
        {
            const uint8_t *p = src + (size_t)(col * 2U) * 2U;
            dst[row * CAMERA_PREVIEW_WIDTH + col] = (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
        }
    }
}

static void _worker_main(void *arg)
{
    (void)arg;
    const struct bsp_camera_ops *ops = s_ops;
    esp_err_t err = ops->start();
    unsigned bad_count = 0U;
    bool run = false;

    taskENTER_CRITICAL(&s_lock);
    if (err == ESP_OK && !s_stop_requested)
    {
        s_status.state = CAMERA_SERVICE_STREAMING;
        run = true;
    }
    else if (err != ESP_OK)
    {
        s_status.state = CAMERA_SERVICE_ERROR;
        s_status.error = err;
    }
    taskEXIT_CRITICAL(&s_lock);

    while (run)
    {
        taskENTER_CRITICAL(&s_lock);
        bool cancel = s_stop_requested;
        taskEXIT_CRITICAL(&s_lock);
        if (cancel)
        {
            break;
        }

        bsp_camera_frame_t frame = {0};
        err = ops->acquire_frame(&frame, ACQUIRE_TIMEOUT_MS);
        if (err != ESP_OK)
        {
            if (err != ESP_ERR_TIMEOUT || ++bad_count >= MAX_BAD_FRAMES)
            {
                _set_error(err);
                break;
            }
            continue;
        }
        if (!_valid_frame(&frame))
        {
            esp_err_t rel_err = ops->release_frame(&frame);
            if (rel_err != ESP_OK)
            {
                _set_error(rel_err);
                break;
            }
            if (++bad_count >= MAX_BAD_FRAMES)
            {
                _set_error(ESP_ERR_INVALID_SIZE);
                break;
            }
            continue;
        }
        bad_count = 0U;

        taskENTER_CRITICAL(&s_lock);
        cancel = s_stop_requested;
        int slot = -1;
        for (int i = 0; i < 2; ++i)
        {
            if (s_slot_state[i] == SLOT_FREE)
            {
                slot = i;
                break;
            }
        }
        uint16_t *dst = (slot >= 0) ? s_bufs[slot] : NULL;
        taskEXIT_CRITICAL(&s_lock);

        if (!cancel && dst != NULL)
        {
            _crop_frame(&frame, dst);
        }

        esp_err_t rel_err = ops->release_frame(&frame);
        if (rel_err != ESP_OK)
        {
            _set_error(rel_err);
            break;
        }

        if (!cancel && slot >= 0)
        {
            taskENTER_CRITICAL(&s_lock);
            if (!s_stop_requested && s_slot_state[slot] == SLOT_FREE)
            {
                for (int i = 0; i < 2; ++i)
                {
                    if (i != slot && s_slot_state[i] == SLOT_READY)
                    {
                        s_slot_state[i] = SLOT_FREE;
                    }
                }
                s_slot_seq[slot] = ++s_publish_seq;
                s_slot_state[slot] = SLOT_READY;
            }
            taskEXIT_CRITICAL(&s_lock);
        }
    }

    esp_err_t stop_err = ops->stop();
    taskENTER_CRITICAL(&s_lock);
    s_bsp_stop_err = stop_err;
    s_worker_exited = true;
    taskEXIT_CRITICAL(&s_lock);
    vTaskDelete(NULL);
}

esp_err_t camera_service_init(const struct bsp_camera_ops *ops)
{
    if (ops == NULL || ops->is_available == NULL || ops->start == NULL || ops->stop == NULL ||
            ops->acquire_frame == NULL || ops->release_frame == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_lock);
    if (s_ops != NULL)
    {
        bool same = (s_ops == ops);
        taskEXIT_CRITICAL(&s_lock);
        return same ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    s_ops = ops;
    s_status.state = CAMERA_SERVICE_IDLE;
    s_status.error = ESP_OK;
    taskEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t camera_service_stop(uint32_t session)
{
    if (session == 0U)
    {
        return ESP_OK;
    }

    taskENTER_CRITICAL(&s_lock);
    if (s_ops == NULL)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (session != s_session)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_OK;
    }
    for (int i = 0; i < 2; ++i)
    {
        if (s_slot_state[i] == SLOT_BORROWED)
        {
            taskEXIT_CRITICAL(&s_lock);
            return ESP_ERR_INVALID_STATE;
        }
    }
    s_stop_requested = true;
    taskEXIT_CRITICAL(&s_lock);

    TickType_t start_tick = xTaskGetTickCount();
    for (;;)
    {
        taskENTER_CRITICAL(&s_lock);
        bool exited = s_worker_exited;
        taskEXIT_CRITICAL(&s_lock);
        if (exited)
        {
            break;
        }
        if ((xTaskGetTickCount() - start_tick) >= pdMS_TO_TICKS(STOP_WAIT_MS))
        {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }

    taskENTER_CRITICAL(&s_lock);
    esp_err_t stop_err = s_bsp_stop_err;
    taskEXIT_CRITICAL(&s_lock);
    if (stop_err != ESP_OK)
    {
        stop_err = s_ops->stop();
        if (stop_err != ESP_OK)
        {
            return stop_err;
        }
        taskENTER_CRITICAL(&s_lock);
        s_bsp_stop_err = ESP_OK;
        taskEXIT_CRITICAL(&s_lock);
    }

    taskENTER_CRITICAL(&s_lock);
    uint16_t *buf0 = s_bufs[0];
    uint16_t *buf1 = s_bufs[1];
    s_bufs[0] = NULL;
    s_bufs[1] = NULL;
    s_slot_state[0] = SLOT_FREE;
    s_slot_state[1] = SLOT_FREE;
    s_session = 0U;
    s_status.state = CAMERA_SERVICE_IDLE;
    s_status.error = ESP_OK;
    taskEXIT_CRITICAL(&s_lock);

    free(buf0);
    free(buf1);
    return ESP_OK;
}

esp_err_t camera_service_deinit(void)
{
    taskENTER_CRITICAL(&s_lock);
    if (s_ops == NULL)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_OK;
    }
    uint32_t active = s_session;
    taskEXIT_CRITICAL(&s_lock);

    if (active != 0U)
    {
        esp_err_t err = camera_service_stop(active);
        if (err != ESP_OK)
        {
            return err;
        }
    }

    taskENTER_CRITICAL(&s_lock);
    s_ops = NULL;
    s_status.state = CAMERA_SERVICE_UNAVAILABLE;
    s_status.error = ESP_OK;
    taskEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t camera_service_start(uint32_t *session)
{
    if (session == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    taskENTER_CRITICAL(&s_lock);
    if (s_ops == NULL)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t requested = *session;
    if (requested != 0U)
    {
        bool ok = (requested == s_session) && !s_stop_requested && !s_worker_exited;
        taskEXIT_CRITICAL(&s_lock);
        return ok ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    if (s_session != 0U)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const struct bsp_camera_ops *ops = s_ops;
    taskEXIT_CRITICAL(&s_lock);

    if (ops->is_available == NULL || !ops->is_available())
    {
        return ESP_ERR_NOT_FOUND;
    }

    uint16_t *buf0 = (uint16_t *)_alloc_frame_buf();
    uint16_t *buf1 = (uint16_t *)_alloc_frame_buf();
    if (buf0 == NULL || buf1 == NULL)
    {
        free(buf0);
        free(buf1);
        return ESP_ERR_NO_MEM;
    }

    taskENTER_CRITICAL(&s_lock);
    if (s_session != 0U)
    {
        taskEXIT_CRITICAL(&s_lock);
        free(buf0);
        free(buf1);
        return ESP_ERR_INVALID_STATE;
    }
    ++s_generation;
    if (s_generation == 0U)
    {
        ++s_generation;
    }
    s_bufs[0] = buf0;
    s_bufs[1] = buf1;
    s_slot_state[0] = SLOT_FREE;
    s_slot_state[1] = SLOT_FREE;
    s_slot_seq[0] = 0U;
    s_slot_seq[1] = 0U;
    s_session = s_generation;
    uint32_t new_session = s_session;
    s_stop_requested = false;
    s_worker_exited = false;
    s_bsp_stop_err = ESP_OK;
    s_status.state = CAMERA_SERVICE_STARTING;
    s_status.error = ESP_OK;
    taskEXIT_CRITICAL(&s_lock);

    if (xTaskCreatePinnedToCore(_worker_main, "camera_service", 6144, NULL, 4, NULL, 0) != pdPASS)
    {
        taskENTER_CRITICAL(&s_lock);
        s_bufs[0] = NULL;
        s_bufs[1] = NULL;
        s_slot_state[0] = SLOT_FREE;
        s_slot_state[1] = SLOT_FREE;
        s_session = 0U;
        s_worker_exited = true;
        s_status.state = CAMERA_SERVICE_IDLE;
        taskEXIT_CRITICAL(&s_lock);
        free(buf0);
        free(buf1);
        return ESP_ERR_NO_MEM;
    }
    *session = new_session;
    return ESP_OK;
}

esp_err_t camera_service_get_status(camera_service_status_t *status)
{
    if (status == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_lock);
    *status = s_status;
    if (s_ops == NULL)
    {
        status->state = CAMERA_SERVICE_UNAVAILABLE;
    }
    taskEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t camera_service_acquire_preview(uint32_t session, camera_preview_t *view)
{
    if (view == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_lock);
    if (session == 0U || session != s_session)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (s_stop_requested || s_status.state == CAMERA_SERVICE_ERROR)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    int borrowed = -1;
    int best = -1;
    for (int i = 0; i < 2; ++i)
    {
        if (s_slot_state[i] == SLOT_BORROWED)
        {
            borrowed = i;
        }
        else if (s_slot_state[i] == SLOT_READY && (best < 0 || s_slot_seq[i] > s_slot_seq[best]))
        {
            best = i;
        }
    }

    if (borrowed >= 0)
    {
        if (view->pixels != s_bufs[borrowed] || view->sequence != s_slot_seq[borrowed])
        {
            taskEXIT_CRITICAL(&s_lock);
            return ESP_ERR_INVALID_STATE;
        }
    }
    else if (view->pixels != NULL)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    if (best < 0)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (borrowed >= 0)
    {
        s_slot_state[borrowed] = SLOT_FREE;
    }

    s_slot_state[best] = SLOT_BORROWED;
    view->pixels = s_bufs[best];
    view->sequence = s_slot_seq[best];
    taskEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t camera_service_release_preview(uint32_t session, camera_preview_t *view)
{
    if (view == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_lock);
    if (session == 0U || session != s_session)
    {
        taskEXIT_CRITICAL(&s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    for (int i = 0; i < 2; ++i)
    {
        if (s_slot_state[i] == SLOT_BORROWED && s_bufs[i] == view->pixels &&
                s_slot_seq[i] == view->sequence)
        {
            s_slot_state[i] = SLOT_FREE;
            view->pixels = NULL;
            view->sequence = 0U;
            taskEXIT_CRITICAL(&s_lock);
            return ESP_OK;
        }
    }
    taskEXIT_CRITICAL(&s_lock);
    return ESP_ERR_INVALID_ARG;
}
