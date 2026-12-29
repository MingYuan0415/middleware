#include "camera_service.h"
#include "camera_capabilities.h"
#ifdef MT_CAMERA_PROBE
    #include "camera_probe.h"
#endif

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#ifdef ESP_PLATFORM
    #include "esp_heap_caps.h"
    #include "driver/ppa.h"
#endif
#include "bsp_hal.h"

/* One borrowed image, one ready image and a separate scaling destination. */
#define PREVIEW_SLOTS 3
#if MT_CAMERA_SQUARE
    #define SRC_WIDTH 640U
    #define SRC_HEIGHT 480U
    #define SRC_FORMAT BSP_CAMERA_PIXEL_FORMAT_UYVY
    #define CROP_X 80U
#else
    #define SRC_WIDTH 1280U
    #define SRC_HEIGHT 960U
    #define SRC_FORMAT BSP_CAMERA_PIXEL_FORMAT_RGB565
    #define CROP_X 320U
#endif
#define MAX_BAD_FRAMES 20U
#define ACQUIRE_TIMEOUT_MS 50U
#define STOP_WAIT_MS 500U
#define FLASH_TIMEOUT_MS 500U
#define FLASH_SKIP_FRAMES 2U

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
static bool s_suspend_requested;
/* Resume reopens admission, but cannot undo cancellation of an exposure
 * that was still inside a blocking camera or PPA call. */
static bool s_stream_cancelled;
static bool s_parked;
static bool s_mirror;
static bool s_flash_requested;
static int s_flash_slot = -1;
static bool s_worker_exited = true;
static camera_service_status_t s_status = {CAMERA_SERVICE_UNAVAILABLE, ESP_OK};
static esp_err_t s_bsp_stop_err = ESP_OK;
static uint16_t *s_bufs[PREVIEW_SLOTS];
static slot_state_t s_slot_state[PREVIEW_SLOTS];
static uint32_t s_slot_seq[PREVIEW_SLOTS];
static uint32_t s_publish_seq = 0U;

static void *_alloc_frame_buf(void)
{
#ifdef ESP_PLATFORM
    /* The entire output must occupy dedicated cache lines for DMA. */
    return heap_caps_aligned_alloc(128U, CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT * sizeof(uint16_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT * sizeof(uint16_t));
#endif
}

static void _camera_free_buffers(uint16_t *buffers[PREVIEW_SLOTS])
{
    for (int i = 0; i < PREVIEW_SLOTS; ++i)
    {
        free(buffers[i]);
    }
}

/* Caller holds s_lock and the producer has not started or has exited. */
static void _camera_reset_slots(uint16_t *buffers[PREVIEW_SLOTS])
{
    for (int i = 0; i < PREVIEW_SLOTS; ++i)
    {
        s_bufs[i] = buffers ? buffers[i] : NULL;
        s_slot_state[i] = SLOT_FREE;
        s_slot_seq[i] = 0U;
    }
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
            frame->pixel_format != SRC_FORMAT || frame->stride < SRC_WIDTH * 2U)
    {
        return false;
    }
    uint64_t needed = (uint64_t)(frame->height - 1U) * (uint64_t)frame->stride + (uint64_t)(SRC_WIDTH * 2U);
    return needed <= (uint64_t)frame->size;
}

#if MT_CAMERA_SQUARE
static inline uint16_t _camera_clip(int value)
{
    return value < 0 ? 0U : value > 255 ? 255U : (uint16_t)value;
}

static inline uint16_t _camera_rgb565(int y, int u, int v)
{
    const int luma = 298 * (y - 16) + 128;
    const uint16_t r = _camera_clip((luma + 409 * v) >> 8);
    const uint16_t g = _camera_clip((luma - 100 * u - 208 * v) >> 8);
    const uint16_t b = _camera_clip((luma + 516 * u) >> 8);
    return (uint16_t)(((r & 0xf8U) << 8) | ((g & 0xfcU) << 3) | (b >> 3));
}

/* Match SRM's 270 degree CCW rotation followed by vertical reflection.
 * Process a strip at a time so the transposed writes stay in cache. */
static void _crop_frame(const bsp_camera_frame_t *frame, uint16_t *dst, bool mirror)
{
    const uint8_t *base = (const uint8_t *)frame->data + CROP_X * 2U;
    const uint32_t side = CAMERA_PREVIEW_WIDTH;
    const uint32_t strip = 16U;
    for (uint32_t start = 0; start < side; start += strip)
    {
        for (uint32_t row = 0; row < side; ++row)
        {
            const uint8_t *pair = base + (size_t)row * frame->stride + start * 2U;
            for (uint32_t col = start; col < start + strip; col += 2U, pair += 4)
            {
                const int u = pair[0] - 128;
                const int v = pair[2] - 128;
                size_t offset = (side - 1U - col) * side + (mirror ? row : side - 1U - row);
                dst[offset] = _camera_rgb565(pair[1], u, v);
                dst[offset - side] = _camera_rgb565(pair[3], u, v);
            }
        }
    }
}
#else
/* Move green into the upper half so four RGB565 samples can be summed
 * without carrying between channels. memcpy also handles unaligned rows. */
#define CAMERA_RGB_LANES 0x07E0F81FU

static inline uint32_t _camera_pair_sum(const uint8_t *src)
{
    uint32_t pair;
    memcpy(&pair, src, sizeof(pair));
    uint32_t swapped = (pair << 16) | (pair >> 16);
    return (pair & CAMERA_RGB_LANES) + (swapped & CAMERA_RGB_LANES);
}

static void _crop_frame(const bsp_camera_frame_t *frame, uint16_t *dst, bool mirror)
{
    (void)mirror;
    const uint8_t *base = (const uint8_t *)frame->data + CROP_X * 2U;
    for (uint32_t row = 0; row < CAMERA_PREVIEW_HEIGHT; ++row)
    {
        const uint8_t *top = base + (size_t)(row * 2U) * frame->stride;
        const uint8_t *bottom = top + frame->stride;
        for (uint32_t col = 0; col < CAMERA_PREVIEW_WIDTH; ++col)
        {
            uint32_t sum = _camera_pair_sum(top + col * 4U) +
                           _camera_pair_sum(bottom + col * 4U);
            uint32_t mean = (sum >> 2) & CAMERA_RGB_LANES;
            dst[row * CAMERA_PREVIEW_WIDTH + col] = (uint16_t)(mean | (mean >> 16));
        }
    }
}

#endif

#ifdef ESP_PLATFORM
static esp_err_t _camera_scale(ppa_client_handle_t client, const bsp_camera_frame_t *frame,
                               uint16_t *dst, bool mirror)
{
    const ppa_srm_oper_config_t scale =
    {
        .in = {
            .buffer = frame->data,
            .pic_w = SRC_WIDTH,
            .pic_h = SRC_HEIGHT,
            .block_offset_x = CROP_X,
#if MT_CAMERA_SQUARE
            .block_w = CAMERA_PREVIEW_WIDTH,
            .block_h = CAMERA_PREVIEW_HEIGHT,
            .srm_cm = PPA_SRM_COLOR_MODE_YUV422_UYVY,
            .yuv_range = PPA_COLOR_RANGE_LIMIT,
            .yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601,
#else
            .block_w = CAMERA_PREVIEW_WIDTH * 2U,
            .block_h = CAMERA_PREVIEW_HEIGHT * 2U,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
#endif
        },
        .out = {
            .buffer = dst,
            .buffer_size = CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT * sizeof(*dst),
            .pic_w = CAMERA_PREVIEW_WIDTH,
            .pic_h = CAMERA_PREVIEW_HEIGHT,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
#if MT_CAMERA_SQUARE
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
        .mirror_y = true,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
#else
        .scale_x = 0.5f,
        .scale_y = 0.5f,
#endif
        .mirror_x = mirror,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    /* Finish DMA before releasing the source frame or publishing the preview. */
    return ppa_do_scale_rotate_mirror(client, &scale);
}
#endif

static esp_err_t _camera_stream(const struct bsp_camera_ops *ops)
{
    unsigned skip = 0;
    bool light = false;
    TickType_t light_start = 0;
    esp_err_t err = ops->start();
    unsigned bad_count = 0U;
    bool run = false;

    taskENTER_CRITICAL(&s_lock);
    if (err == ESP_OK && !s_stop_requested && !s_stream_cancelled)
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

#ifdef ESP_PLATFORM
    ppa_client_handle_t scaler = NULL;
    const ppa_client_config_t config = {.oper_type = PPA_OPERATION_SRM};
    bool accelerated = run && ppa_register_client(&config, &scaler) == ESP_OK;
#endif
    while (run)
    {
        taskENTER_CRITICAL(&s_lock);
        bool cancel = s_stop_requested || s_stream_cancelled;
        bool flash = s_flash_requested;
        taskEXIT_CRITICAL(&s_lock);
        if (cancel)
        {
            break;
        }
        if (flash && !light)
        {
            err = ops->set_light(true);
            if (err != ESP_OK)
            {
                _set_error(err);
                break;
            }
            light = true;
            light_start = xTaskGetTickCount();
            /* Drain the queued and in-flight exposures before the shot. */
            skip = FLASH_SKIP_FRAMES;
        }
        uint32_t wait_ms = ACQUIRE_TIMEOUT_MS;
        if (light)
        {
            const TickType_t elapsed = xTaskGetTickCount() - light_start;
            if (elapsed >= pdMS_TO_TICKS(FLASH_TIMEOUT_MS))
            {
                _set_error(ESP_ERR_TIMEOUT);
                break;
            }
            const uint32_t remaining = pdTICKS_TO_MS(pdMS_TO_TICKS(FLASH_TIMEOUT_MS) - elapsed);
            if (remaining < wait_ms)
            {
                wait_ms = remaining;
            }
        }

        bsp_camera_frame_t frame = {0};
        err = ops->acquire_frame(&frame, wait_ms);
        if (err != ESP_OK)
        {
            if (err != ESP_ERR_TIMEOUT || ++bad_count >= MAX_BAD_FRAMES)
            {
                _set_error(err);
                break;
            }
            continue;
        }
        if (light && xTaskGetTickCount() - light_start >= pdMS_TO_TICKS(FLASH_TIMEOUT_MS))
        {
            /* A ready frame may have crossed the deadline while the task
             * waited to run. Release it without publishing a late shot. */
            light = ops->set_light(false) != ESP_OK;
            err = ops->release_frame(&frame);
            _set_error(err == ESP_OK ? ESP_ERR_TIMEOUT : err);
            break;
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
        if (light)
        {
            if (skip != 0U)
            {
                --skip;
                err = ops->release_frame(&frame);
                if (err != ESP_OK)
                {
                    _set_error(err);
                    break;
                }
                continue;
            }
            err = ops->set_light(false);
            if (err != ESP_OK)
            {
                (void)ops->release_frame(&frame);
                _set_error(err);
                break;
            }
            light = false;
        }

        taskENTER_CRITICAL(&s_lock);
        /* Hold the illuminated image until the UI has actually borrowed it. */
        cancel = s_stop_requested || s_stream_cancelled || s_flash_slot >= 0;
        bool mirror = s_mirror;
        int slot = -1;
        for (int i = 0; i < PREVIEW_SLOTS; ++i)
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
            bool scaled = false;
#ifdef ESP_PLATFORM
            if (accelerated && frame.stride == SRC_WIDTH * 2U)
            {
                scaled = _camera_scale(scaler, &frame, dst, mirror) == ESP_OK;
                accelerated = scaled;
            }
#endif
            if (!scaled)
            {
                _crop_frame(&frame, dst, mirror);
            }
#ifdef MT_CAMERA_PROBE
            camera_probe_source(frame.data, frame.stride, dst, s_publish_seq + 1U, scaled);
#endif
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
            /* A power action or mirror change can race conversion and release. */
            if (!s_stop_requested && !s_stream_cancelled && mirror == s_mirror &&
                    s_slot_state[slot] == SLOT_FREE)
            {
                for (int i = 0; i < PREVIEW_SLOTS; ++i)
                {
                    if (i != slot && s_slot_state[i] == SLOT_READY)
                    {
                        s_slot_state[i] = SLOT_FREE;
                    }
                }
                s_slot_seq[slot] = ++s_publish_seq;
                s_slot_state[slot] = SLOT_READY;
                if (flash)
                {
                    s_flash_requested = false;
                    s_flash_slot = slot;
                }
            }
            taskEXIT_CRITICAL(&s_lock);
        }
    }

    if (light)
    {
        (void)ops->set_light(false);
    }
#ifdef ESP_PLATFORM
    if (scaler != NULL)
    {
        (void)ppa_unregister_client(scaler);
    }
#endif
    /* A power action can interrupt an exposure. Never replay that shutter
     * request on rollback. The page offers Retry for an interrupted shot. */
    taskENTER_CRITICAL(&s_lock);
    if (s_flash_requested && !s_stop_requested && s_status.state == CAMERA_SERVICE_STREAMING)
    {
        s_flash_requested = false;
        s_status.state = CAMERA_SERVICE_ERROR;
        s_status.error = ESP_ERR_INVALID_STATE;
    }
    taskEXIT_CRITICAL(&s_lock);
    return ops->stop();
}

static void _worker_main(void *arg)
{
    (void)arg;
    const struct bsp_camera_ops *ops = s_ops;
    esp_err_t stop_err = ESP_OK;
    for (;;)
    {
        taskENTER_CRITICAL(&s_lock);
        if (s_stop_requested || stop_err != ESP_OK || s_status.state == CAMERA_SERVICE_ERROR)
        {
            s_parked = false;
            s_bsp_stop_err = stop_err;
            if (stop_err != ESP_OK && !s_stop_requested)
            {
                s_status.state = CAMERA_SERVICE_ERROR;
                s_status.error = stop_err;
            }
            s_worker_exited = true;
            taskEXIT_CRITICAL(&s_lock);
            break;
        }
        /* Always open and close the interrupt-backed controller on this core.
         * Published RGB buffers remain valid while the driver is parked. */
        s_status.state = CAMERA_SERVICE_STARTING;
        s_parked = s_suspend_requested;
        s_stream_cancelled = false;
        bool paused = s_parked;
        taskEXIT_CRITICAL(&s_lock);
        if (paused)
        {
            vTaskDelay(1);
        }
        else
        {
            stop_err = _camera_stream(ops);
        }
    }
    vTaskDelete(NULL);
}

esp_err_t camera_service_suspend(uint32_t timeout_ms)
{
    const TickType_t start = xTaskGetTickCount();
    for (;;)
    {
        taskENTER_CRITICAL(&s_lock);
        if (!s_suspend_requested)
        {
            s_suspend_requested = true;
            s_stream_cancelled = true;
            /* Keep the displayed image and an already completed shutter.
             * Normal queued previews belong to the old stream. */
            for (int i = 0; i < PREVIEW_SLOTS; ++i)
            {
                if (s_slot_state[i] == SLOT_READY && i != s_flash_slot)
                {
                    s_slot_state[i] = SLOT_FREE;
                }
            }
        }
        bool stopped = s_worker_exited || s_parked;
        esp_err_t result = s_bsp_stop_err;
        taskEXIT_CRITICAL(&s_lock);
        if (stopped)
        {
            return result;
        }
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(timeout_ms))
        {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

void camera_service_resume(void)
{
    taskENTER_CRITICAL(&s_lock);
    s_suspend_requested = false;
    taskEXIT_CRITICAL(&s_lock);
}

camera_service_capabilities_t camera_service_get_capabilities(void)
{
    taskENTER_CRITICAL(&s_lock);
    const bool has_light = s_ops != NULL && s_ops->set_light != NULL;
    const uint32_t max_fps = s_ops != NULL ? s_ops->max_fps : 0U;
    taskEXIT_CRITICAL(&s_lock);

    /* Only the UYVY converter supports mirroring in both PPA and CPU paths. */
    return camera_preview_capabilities(bsp_hal_get_camera_left_connector(), max_fps,
                                       SRC_FORMAT == BSP_CAMERA_PIXEL_FORMAT_UYVY, has_light);
}

static bool _camera_can_control(uint32_t session)
{
    return session != 0U && session == s_session && s_status.state == CAMERA_SERVICE_STREAMING &&
           !s_stop_requested && !s_suspend_requested && !s_stream_cancelled &&
           !s_flash_requested && s_flash_slot < 0;
}

esp_err_t camera_service_request_flash(uint32_t session)
{
    taskENTER_CRITICAL(&s_lock);
    const bool supported = s_ops != NULL && s_ops->set_light != NULL;
    const bool accepted = supported && _camera_can_control(session);
    if (accepted)
    {
        s_flash_requested = true;
    }
    taskEXIT_CRITICAL(&s_lock);
    return !supported ? ESP_ERR_NOT_SUPPORTED : accepted ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t camera_service_set_mirror(uint32_t session, bool enabled)
{
    if (SRC_FORMAT != BSP_CAMERA_PIXEL_FORMAT_UYVY)
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    taskENTER_CRITICAL(&s_lock);
    bool accepted = _camera_can_control(session);
    if (accepted && s_mirror != enabled)
    {
        s_mirror = enabled;
        /* Keep the displayed frame until one with the new orientation arrives. */
        for (int i = 0; i < PREVIEW_SLOTS; ++i)
        {
            if (s_slot_state[i] == SLOT_READY)
            {
                s_slot_state[i] = SLOT_FREE;
            }
        }
    }
    taskEXIT_CRITICAL(&s_lock);
    return accepted ? ESP_OK : ESP_ERR_INVALID_STATE;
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
    for (int i = 0; i < PREVIEW_SLOTS; ++i)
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
    uint16_t *buffers[PREVIEW_SLOTS];
    memcpy(buffers, s_bufs, sizeof(buffers));
    _camera_reset_slots(NULL);
    s_session = 0U;
    s_status.state = CAMERA_SERVICE_IDLE;
    s_status.error = ESP_OK;
    taskEXIT_CRITICAL(&s_lock);

    _camera_free_buffers(buffers);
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
    if (s_ops == NULL || s_suspend_requested)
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

    uint16_t *buffers[PREVIEW_SLOTS] = {0};
    for (int i = 0; i < PREVIEW_SLOTS; ++i)
    {
        buffers[i] = _alloc_frame_buf();
        if (buffers[i] == NULL)
        {
            _camera_free_buffers(buffers);
            return ESP_ERR_NO_MEM;
        }
    }

    taskENTER_CRITICAL(&s_lock);
    if (s_session != 0U || s_suspend_requested)
    {
        taskEXIT_CRITICAL(&s_lock);
        _camera_free_buffers(buffers);
        return ESP_ERR_INVALID_STATE;
    }
    ++s_generation;
    if (s_generation == 0U)
    {
        ++s_generation;
    }
    _camera_reset_slots(buffers);
    s_session = s_generation;
    uint32_t new_session = s_session;
    s_stop_requested = false;
    s_mirror = false;
    s_flash_requested = false;
    s_flash_slot = -1;
    s_worker_exited = false;
    s_bsp_stop_err = ESP_OK;
    s_status.state = CAMERA_SERVICE_STARTING;
    s_status.error = ESP_OK;
    taskEXIT_CRITICAL(&s_lock);

    if (xTaskCreatePinnedToCore(_worker_main, "camera_service", 6144, NULL, 4, NULL, 0) != pdPASS)
    {
        taskENTER_CRITICAL(&s_lock);
        _camera_reset_slots(NULL);
        s_session = 0U;
        s_worker_exited = true;
        s_status.state = CAMERA_SERVICE_IDLE;
        taskEXIT_CRITICAL(&s_lock);
        _camera_free_buffers(buffers);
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
    for (int i = 0; i < PREVIEW_SLOTS; ++i)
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

    if (best < 0 || s_suspend_requested)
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
    view->flash = s_flash_slot == best;
    s_flash_slot = -1;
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
    for (int i = 0; i < PREVIEW_SLOTS; ++i)
    {
        if (s_slot_state[i] == SLOT_BORROWED && s_bufs[i] == view->pixels &&
                s_slot_seq[i] == view->sequence)
        {
            s_slot_state[i] = SLOT_FREE;
            view->pixels = NULL;
            view->sequence = 0U;
            view->flash = false;
            taskEXIT_CRITICAL(&s_lock);
            return ESP_OK;
        }
    }
    taskEXIT_CRITICAL(&s_lock);
    return ESP_ERR_INVALID_ARG;
}
