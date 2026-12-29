#ifndef _DEFAULT_SOURCE
    #define _DEFAULT_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "bsp_hal.h"
#include "camera_service.h"
#include "driver/ppa.h"
#include "freertos/task.h"

#if MT_CAMERA_SQUARE
    #define SRC_W 640U
    #define SRC_H 480U
    #define CROP_X 80U
    #define TEST_PIXEL_FORMAT BSP_CAMERA_PIXEL_FORMAT_UYVY
#else
    #define SRC_W 1280U
    #define SRC_H 960U
    #define CROP_X 320U
    #define TEST_PIXEL_FORMAT BSP_CAMERA_PIXEL_FORMAT_RGB565
#endif
#define TEST_STRIDE (SRC_W * 2U + 64U)
#define MAX_THREADS 64

static pthread_mutex_t s_critical_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_threads_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t s_threads[MAX_THREADS];
static size_t s_thread_count;
static bool s_fail_task_create;

typedef struct thread_arg
{
    TaskFunction_t fn;
    void *arg;
} thread_arg_t;

static void *thread_trampoline(void *ptr)
{
    thread_arg_t *ta = (thread_arg_t *)ptr;
    TaskFunction_t fn = ta->fn;
    void *arg = ta->arg;
    free(ta);
    fn(arg);
    return NULL;
}

void fake_task_critical_enter(portMUX_TYPE *mux)
{
    (void)mux;
    pthread_mutex_lock(&s_critical_mu);
}

void fake_task_critical_exit(portMUX_TYPE *mux)
{
    (void)mux;
    pthread_mutex_unlock(&s_critical_mu);
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack_depth,
                                   void *arg, UBaseType_t priority, TaskHandle_t *handle,
                                   BaseType_t core_id)
{
    (void)name;
    (void)stack_depth;
    (void)priority;
    (void)core_id;
    if (s_fail_task_create)
    {
        return pdFAIL;
    }
    thread_arg_t *ta = (thread_arg_t *)malloc(sizeof(*ta));
    if (ta == NULL)
    {
        return pdFAIL;
    }
    ta->fn = fn;
    ta->arg = arg;
    pthread_t tid;
    if (pthread_create(&tid, NULL, thread_trampoline, ta) != 0)
    {
        free(ta);
        return pdFAIL;
    }
    if (handle != NULL)
    {
        *handle = (TaskHandle_t)(uintptr_t)tid;
    }
    pthread_mutex_lock(&s_threads_mu);
    assert(s_thread_count < MAX_THREADS);
    s_threads[s_thread_count++] = tid;
    pthread_mutex_unlock(&s_threads_mu);
    return pdPASS;
}

void vTaskDelete(TaskHandle_t task)
{
    (void)task;
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static _Thread_local TickType_t s_tick_offset;

TickType_t xTaskGetTickCount(void)
{
    return (TickType_t)mono_ms() + s_tick_offset;
}

void vTaskDelay(TickType_t ticks)
{
    if (ticks > 0)
    {
        usleep((useconds_t)ticks * 1000U);
    }
}

static void join_workers(void)
{
    pthread_mutex_lock(&s_threads_mu);
    size_t count = s_thread_count;
    s_thread_count = 0U;
    pthread_mutex_unlock(&s_threads_mu);
    for (size_t i = 0; i < count; ++i)
    {
        pthread_join(s_threads[i], NULL);
    }
}

typedef struct fake_camera
{
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool available;
    bool streaming;
    bool pending;
    bool frame_held;
    bool packed;
    bool light;
    esp_err_t start_err;
    esp_err_t next_err;
    esp_err_t release_err;
    esp_err_t stop_err;
    int stop_fail_left;
    int timeouts_left;
    int timeouts_consumed;
    int invalid_left;
    int start_calls;
    int stop_calls;
    int acquire_calls;
    int release_calls;
    TickType_t frame_delay;
    int release_gate_at;
    bool release_gate_entered;
    bool release_gate_unblock;
    int light_on_calls;
    uint8_t *raw;
} fake_camera_t;

static fake_camera_t g_cam;

#if MT_CAMERA_SQUARE
static void put_pair(uint32_t x, uint32_t y, uint8_t u, uint8_t y0,
                     uint8_t v, uint8_t y1)
{
    assert(x % 2U == 0U);
    uint8_t *p = g_cam.raw + (size_t)y * TEST_STRIDE + (size_t)x * 2U;
    p[0] = u;
    p[1] = y0;
    p[2] = v;
    p[3] = y1;
}

static void fill_pattern(uint16_t seed)
{
    for (uint32_t y = 0; y < SRC_H; ++y)
    {
        memset(g_cam.raw + (size_t)y * TEST_STRIDE, 0xA5, TEST_STRIDE);
        for (uint32_t x = 0; x < SRC_W; x += 2U)
        {
            put_pair(x, y, (uint8_t)(128U + (seed & 1U)), 16U,
                     (uint8_t)(128U + ((seed >> 1U) & 1U)), 235U);
        }
    }
}
#else
static void put_pixel(uint32_t x, uint32_t y, uint16_t value)
{
    uint8_t *p = g_cam.raw + (size_t)y * TEST_STRIDE + (size_t)x * 2U;
    p[0] = (uint8_t)(value & 0xFFU);
    p[1] = (uint8_t)(value >> 8);
}

static void _camera_fill_block(uint32_t x, uint32_t y, uint16_t value)
{
    put_pixel(x, y, value);
    put_pixel(x + 1U, y, value);
    put_pixel(x, y + 1U, value);
    put_pixel(x + 1U, y + 1U, value);
}

static void fill_pattern(uint16_t seed)
{
    for (uint32_t y = 0; y < SRC_H; ++y)
    {
        for (uint32_t x = 0; x < SRC_W; ++x)
        {
            put_pixel(x, y, (uint16_t)(seed ^ (x * 3U) ^ (y * 257U)));
        }
    }
}
#endif

static bool fake_is_available(void)
{
    return g_cam.available;
}

static esp_err_t fake_start(void)
{
    pthread_mutex_lock(&g_cam.mu);
    ++g_cam.start_calls;
    esp_err_t err = g_cam.start_err;
    if (err == ESP_OK)
    {
        g_cam.streaming = true;
        g_cam.pending = false;
        g_cam.frame_held = false;
    }
    pthread_cond_broadcast(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
    return err;
}

static esp_err_t fake_stop(void)
{
    pthread_mutex_lock(&g_cam.mu);
    ++g_cam.stop_calls;
    pthread_cond_broadcast(&g_cam.cv);
    if (g_cam.stop_fail_left > 0)
    {
        --g_cam.stop_fail_left;
        esp_err_t err = g_cam.stop_err != ESP_OK ? g_cam.stop_err : ESP_FAIL;
        pthread_mutex_unlock(&g_cam.mu);
        return err;
    }
    assert(!g_cam.light);
    g_cam.streaming = false;
    pthread_cond_broadcast(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
    return ESP_OK;
}

static bool fake_frame_ready(void)
{
    return g_cam.pending || g_cam.timeouts_left > 0 || g_cam.next_err != ESP_OK ||
           g_cam.invalid_left > 0;
}

static esp_err_t fake_acquire_frame(bsp_camera_frame_t *frame, uint32_t timeout_ms)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += (time_t)(timeout_ms / 1000U);
    deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L)
    {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&g_cam.mu);
    ++g_cam.acquire_calls;
    pthread_cond_broadcast(&g_cam.cv);
    while (!fake_frame_ready())
    {
        if (pthread_cond_timedwait(&g_cam.cv, &g_cam.mu, &deadline) == ETIMEDOUT &&
                !fake_frame_ready())
        {
            pthread_mutex_unlock(&g_cam.mu);
            return ESP_ERR_TIMEOUT;
        }
    }

    if (g_cam.next_err != ESP_OK)
    {
        esp_err_t err = g_cam.next_err;
        g_cam.next_err = ESP_OK;
        pthread_mutex_unlock(&g_cam.mu);
        return err;
    }
    if (g_cam.timeouts_left > 0)
    {
        --g_cam.timeouts_left;
        ++g_cam.timeouts_consumed;
        pthread_mutex_unlock(&g_cam.mu);
        return ESP_ERR_TIMEOUT;
    }
    if (g_cam.invalid_left > 0)
    {
        --g_cam.invalid_left;
        frame->data = g_cam.raw;
        frame->size = 16U;
        frame->width = SRC_W;
        frame->height = SRC_H;
        frame->stride = TEST_STRIDE;
        frame->pixel_format = TEST_PIXEL_FORMAT;
        g_cam.frame_held = true;
        pthread_mutex_unlock(&g_cam.mu);
        return ESP_OK;
    }

    frame->data = g_cam.raw;
    s_tick_offset += g_cam.frame_delay;
    g_cam.frame_delay = 0;
    frame->stride = g_cam.packed ? SRC_W * 2U : TEST_STRIDE;
    frame->size = (size_t)(SRC_H - 1U) * frame->stride + SRC_W * 2U;
    frame->width = SRC_W;
    frame->height = SRC_H;
    frame->pixel_format = TEST_PIXEL_FORMAT;
    g_cam.pending = false;
    g_cam.frame_held = true;
    pthread_mutex_unlock(&g_cam.mu);
    return ESP_OK;
}

static esp_err_t fake_release_frame(bsp_camera_frame_t *frame)
{
    (void)frame;
    pthread_mutex_lock(&g_cam.mu);
    g_cam.frame_held = false;
    ++g_cam.release_calls;
    esp_err_t err = g_cam.release_err;
    g_cam.release_err = ESP_OK;
    pthread_cond_broadcast(&g_cam.cv);
    if (g_cam.release_gate_at > 0 && g_cam.release_calls == g_cam.release_gate_at)
    {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 2;
        g_cam.release_gate_entered = true;
        pthread_cond_broadcast(&g_cam.cv);
        while (!g_cam.release_gate_unblock)
        {
            assert(pthread_cond_timedwait(&g_cam.cv, &g_cam.mu, &deadline) == 0);
        }
    }
    pthread_mutex_unlock(&g_cam.mu);
    return err;
}

static esp_err_t _test_set_light(bool enabled)
{
    pthread_mutex_lock(&g_cam.mu);
    assert(g_cam.streaming && g_cam.light != enabled);
    g_cam.light = enabled;
    if (enabled)
    {
        ++g_cam.light_on_calls;
    }
    pthread_cond_broadcast(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
    return ESP_OK;
}

const char *bsp_hal_get_camera_left_connector(void)
{
    return "TEST";
}

static struct bsp_camera_ops g_ops =
{
    .is_available = fake_is_available,
    .start = fake_start,
    .stop = fake_stop,
    .acquire_frame = fake_acquire_frame,
    .release_frame = fake_release_frame,
};

static void push_frame(uint16_t seed)
{
    pthread_mutex_lock(&g_cam.mu);
    while (g_cam.pending || g_cam.frame_held)
    {
        pthread_cond_wait(&g_cam.cv, &g_cam.mu);
    }
    fill_pattern(seed);
    g_cam.pending = true;
    pthread_cond_signal(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
}

static void inject_error(esp_err_t err)
{
    pthread_mutex_lock(&g_cam.mu);
    g_cam.next_err = err;
    pthread_cond_signal(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
}

static void wait_status(camera_service_state_t state, esp_err_t err)
{
    uint64_t deadline = mono_ms() + 2000ULL;
    while (mono_ms() < deadline)
    {
        camera_service_status_t st;
        assert(camera_service_get_status(&st) == ESP_OK);
        if (st.state == state && st.error == err)
        {
            return;
        }
        usleep(1000);
    }
    camera_service_status_t st;
    assert(camera_service_get_status(&st) == ESP_OK);
    fprintf(stderr, "status timeout: got state=%d err=%d, want state=%d err=%d\n",
            st.state, st.error, state, err);
    abort();
}

static void wait_acquire(uint32_t session, camera_preview_t *view)
{
    uint64_t deadline = mono_ms() + 2000ULL;
    while (mono_ms() < deadline)
    {
        esp_err_t err = camera_service_acquire_preview(session, view);
        if (err == ESP_OK)
        {
            return;
        }
        assert(err == ESP_ERR_NOT_FOUND);
        usleep(1000);
    }
    abort();
}

static void wait_releases(int target)
{
    uint64_t deadline = mono_ms() + 2000ULL;
    for (;;)
    {
        pthread_mutex_lock(&g_cam.mu);
        int rel = g_cam.release_calls;
        pthread_mutex_unlock(&g_cam.mu);
        if (rel >= target)
        {
            return;
        }
        if (mono_ms() >= deadline)
        {
            abort();
        }
        usleep(1000);
    }
}

static void reset_fake(void)
{
    assert(camera_service_deinit() == ESP_OK);
    join_workers();
    pthread_mutex_lock(&g_cam.mu);
    g_cam.available = true;
    g_cam.streaming = false;
    g_cam.pending = false;
    g_cam.frame_held = false;
    g_cam.packed = false;
    g_cam.start_err = ESP_OK;
    g_cam.next_err = ESP_OK;
    g_cam.release_err = ESP_OK;
    g_cam.stop_err = ESP_FAIL;
    g_cam.stop_fail_left = 0;
    g_cam.timeouts_left = 0;
    g_cam.timeouts_consumed = 0;
    g_cam.invalid_left = 0;
    g_cam.frame_delay = 0;
    g_cam.release_gate_at = 0;
    g_cam.release_gate_entered = false;
    g_cam.release_gate_unblock = false;
    g_cam.light_on_calls = 0;
    pthread_cond_broadcast(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
    s_fail_task_create = false;
}

static uint32_t start_session(void)
{
    uint32_t session = 0U;
    assert(camera_service_start(&session) == ESP_OK);
    assert(session != 0U);
    return session;
}

static void stop_session(uint32_t session)
{
    assert(camera_service_stop(session) == ESP_OK);
    join_workers();
}

static void test_init_contract(void)
{
    reset_fake();
    /* The connection hint must survive a missing camera and an absent ops table. */
    const camera_service_capabilities_t capabilities = camera_service_get_capabilities();
    assert(strcmp(capabilities.left_connector, "TEST") == 0);
    assert(!capabilities.flash);
    assert(capabilities.mirror == (MT_CAMERA_SQUARE != 0));
    assert(capabilities.initial_poll_ms == 15U);
    assert(capabilities.next_frame_ms == 15U && capabilities.retry_frame_ms == 15U);
    struct bsp_camera_ops incomplete = g_ops;
    incomplete.is_available = NULL;
    assert(camera_service_init(NULL) == ESP_ERR_INVALID_ARG);
    assert(camera_service_init(&incomplete) == ESP_ERR_INVALID_ARG);
    incomplete = g_ops;
    incomplete.release_frame = NULL;
    assert(camera_service_init(&incomplete) == ESP_ERR_INVALID_ARG);
    assert(camera_service_init(&g_ops) == ESP_OK);
    assert(camera_service_init(&g_ops) == ESP_OK);
    assert(!camera_service_get_capabilities().flash);
    assert(camera_service_request_flash(0U) == ESP_ERR_NOT_SUPPORTED);
#if !MT_CAMERA_SQUARE
    assert(camera_service_set_mirror(0U, true) == ESP_ERR_NOT_SUPPORTED);
#endif
    struct bsp_camera_ops other = g_ops;
    other.set_light = _test_set_light;
    other.max_fps = 30U;
    assert(camera_service_init(&other) == ESP_ERR_INVALID_STATE);

    g_cam.available = false;
    uint32_t session = 0U;
    assert(camera_service_start(&session) == ESP_ERR_NOT_FOUND);
    assert(session == 0U);
    camera_service_status_t st;
    assert(camera_service_get_status(&st) == ESP_OK && st.state == CAMERA_SERVICE_IDLE);
    assert(camera_service_deinit() == ESP_OK);
    assert(camera_service_get_status(&st) == ESP_OK && st.state == CAMERA_SERVICE_UNAVAILABLE);

    /* Run both converters with the same frame rate and an optional light. */
    assert(camera_service_init(&other) == ESP_OK);
    const camera_service_capabilities_t paced = camera_service_get_capabilities();
    assert(paced.flash && paced.mirror == (MT_CAMERA_SQUARE != 0));
    assert(paced.next_frame_ms == 32U && paced.retry_frame_ms == 4U);
    assert(camera_service_deinit() == ESP_OK);
    other.max_fps = 45U;
    assert(camera_service_init(&other) == ESP_OK);
    const camera_service_capabilities_t fast = camera_service_get_capabilities();
    assert(fast.next_frame_ms == 15U && fast.retry_frame_ms == 15U);
    assert(camera_service_deinit() == ESP_OK);

    assert(camera_service_init(&g_ops) == ESP_OK);
    g_cam.available = true;
    assert(camera_service_start(NULL) == ESP_ERR_INVALID_ARG);
    s_fail_task_create = true;
    assert(camera_service_start(&session) == ESP_ERR_NO_MEM);
    assert(session == 0U);
    s_fail_task_create = false;
    assert(camera_service_deinit() == ESP_OK);
}

/* Caller holds g_cam.mu. */
static void seed_crop_frame(void)
{
#if MT_CAMERA_SQUARE
    fill_pattern(0U);
    /* Known limited-range BT.601 colors: red, blue and white/black pairs. */
    put_pair(558U, 479U, 90U, 81U, 240U, 81U);
    put_pair(558U, 0U, 240U, 41U, 110U, 41U);
    put_pair(80U, 479U, 128U, 16U, 128U, 235U);
    put_pair(80U, 0U, 128U, 235U, 128U, 16U);
#else
    fill_pattern(0xA55AU);
    _camera_fill_block(CROP_X, 0U, 0x1111U);
    _camera_fill_block(CROP_X + 2U * (CAMERA_PREVIEW_WIDTH - 1U), 0U, 0x2222U);
    _camera_fill_block(CROP_X, 2U * (CAMERA_PREVIEW_HEIGHT - 1U), 0x3333U);
    _camera_fill_block(CROP_X + 2U * (CAMERA_PREVIEW_WIDTH - 1U), 2U * (CAMERA_PREVIEW_HEIGHT - 1U), 0x4444U);
    /* Four different samples test channel separation and PPA truncation. */
    put_pixel(CROP_X + 2U, 0U, 0xF800U);
    put_pixel(CROP_X + 3U, 0U, 0x07E0U);
    put_pixel(CROP_X + 2U, 1U, 0x001FU);
    put_pixel(CROP_X + 3U, 1U, 0xFFFFU);
    _camera_fill_block(CROP_X + 4U, 0U, 0xFFFFU);
    _camera_fill_block(CROP_X + 6U, 0U, 0x0000U);
    put_pixel(CROP_X - 1U, 0U, 0xEEEEU);
#endif
}

static void assert_crop_preview(const uint16_t *pixels)
{
#if MT_CAMERA_SQUARE
    /* dst(x,y) = src(559-y, 479-x); corners and both lumas of pairs. */
    assert(pixels[0] == 0xF800U);
    assert(pixels[CAMERA_PREVIEW_WIDTH - 1U] == 0x001FU);
    assert(pixels[(CAMERA_PREVIEW_HEIGHT - 1U) * CAMERA_PREVIEW_WIDTH] == 0x0000U);
    assert(pixels[CAMERA_PREVIEW_HEIGHT * CAMERA_PREVIEW_WIDTH - 1U] == 0xFFFFU);
    assert(pixels[1U * CAMERA_PREVIEW_WIDTH] == 0xF800U);
    assert(pixels[1U * CAMERA_PREVIEW_WIDTH + (CAMERA_PREVIEW_WIDTH - 1U)] == 0x001FU);
    assert(pixels[(CAMERA_PREVIEW_HEIGHT - 2U) * CAMERA_PREVIEW_WIDTH] == 0xFFFFU);
    assert(pixels[(CAMERA_PREVIEW_HEIGHT - 2U) * CAMERA_PREVIEW_WIDTH +
                  (CAMERA_PREVIEW_WIDTH - 1U)] == 0x0000U);
    for (uint32_t y = 20U; y <= 100U; ++y)
    {
        for (uint32_t x = 20U; x <= 100U; ++x)
        {
            uint32_t src_x = 559U - y;
            assert(pixels[y * CAMERA_PREVIEW_WIDTH + x] ==
                   (src_x % 2U == 0U ? 0x0000U : 0xFFFFU));
        }
    }
#else
    assert(pixels[0] == 0x1111U);
    assert(pixels[1] == 0x7BEFU);
    assert(pixels[2] == 0xFFFFU);
    assert(pixels[3] == 0x0000U);
    assert(pixels[CAMERA_PREVIEW_WIDTH - 1U] == 0x2222U);
    assert(pixels[(CAMERA_PREVIEW_HEIGHT - 1U) * CAMERA_PREVIEW_WIDTH] == 0x3333U);
    assert(pixels[CAMERA_PREVIEW_HEIGHT * CAMERA_PREVIEW_WIDTH - 1U] == 0x4444U);
#endif
}

static void test_crop_borrow_and_sessions(void)
{
    reset_fake();
    assert(camera_service_init(&g_ops) == ESP_OK);
    uint32_t s1 = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);

    camera_preview_t empty = {0};
    assert(camera_service_acquire_preview(0U, &empty) == ESP_ERR_INVALID_STATE);
    assert(camera_service_acquire_preview(s1 + 1U, &empty) == ESP_ERR_INVALID_STATE);
    assert(camera_service_acquire_preview(s1, &empty) == ESP_ERR_NOT_FOUND);
    assert(camera_service_start(NULL) == ESP_ERR_INVALID_ARG);
    assert(camera_service_start(&s1) == ESP_OK);
    uint32_t conflicting = 0U;
    assert(camera_service_start(&conflicting) == ESP_ERR_INVALID_STATE);
    uint32_t wrong = s1 + 99U;
    assert(camera_service_start(&wrong) == ESP_ERR_INVALID_STATE);

    pthread_mutex_lock(&g_cam.mu);
    while (g_cam.pending || g_cam.frame_held)
    {
        pthread_cond_wait(&g_cam.cv, &g_cam.mu);
    }
    seed_crop_frame();
    g_cam.pending = true;
    pthread_cond_signal(&g_cam.cv);
    int rel0 = g_cam.release_calls;
    pthread_mutex_unlock(&g_cam.mu);

    camera_preview_t view = {0};
    wait_acquire(s1, &view);
    wait_releases(rel0 + 1);
    const uint16_t *first_ptr = view.pixels;
    uint32_t first_seq = view.sequence;
    assert_crop_preview(view.pixels);

    camera_preview_t bad = view;
    bad.sequence += 1U;
    assert(camera_service_acquire_preview(s1, &bad) == ESP_ERR_INVALID_STATE);
    assert(camera_service_release_preview(s1, &bad) == ESP_ERR_INVALID_ARG);
    assert(camera_service_release_preview(s1 + 1U, &view) == ESP_ERR_INVALID_STATE);
    assert(camera_service_stop(s1 + 1U) == ESP_OK);
    assert(camera_service_stop(0U) == ESP_OK);
    assert(camera_service_stop(s1) == ESP_ERR_INVALID_STATE);
    assert(camera_service_deinit() == ESP_ERR_INVALID_STATE);

    for (int i = 0; i < 8; ++i)
    {
        push_frame((uint16_t)(0x1000U + i));
    }
    wait_releases(rel0 + 9);
    assert(view.pixels == first_ptr && view.sequence == first_seq);
    assert_crop_preview(view.pixels);
    wait_acquire(s1, &view);
    /* While one view was borrowed, newer frames replaced the queued view. */
    assert(view.pixels != first_ptr && view.sequence > first_seq + 1U);
    assert(camera_service_release_preview(s1, &view) == ESP_OK);
    assert(view.pixels == NULL && view.sequence == 0U);

    push_frame(0x7777U);
    wait_acquire(s1, &view);
    assert(camera_service_release_preview(s1, &view) == ESP_OK);
    stop_session(s1);

    assert(camera_service_acquire_preview(s1, &view) == ESP_ERR_INVALID_STATE);
    assert(camera_service_release_preview(s1, &view) == ESP_ERR_INVALID_STATE);
    assert(camera_service_stop(s1) == ESP_OK);

    uint32_t s2 = start_session();
    assert(s2 != s1);
    assert(camera_service_stop(s1) == ESP_OK);
    camera_service_status_t st;
    assert(camera_service_get_status(&st) == ESP_OK && st.state != CAMERA_SERVICE_IDLE);
    stop_session(s2);
    assert(camera_service_deinit() == ESP_OK);
}

static void test_error_timeout_and_recovery(void)
{
    reset_fake();
    assert(camera_service_init(&g_ops) == ESP_OK);
    uint32_t s = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    push_frame(0x2222U);
    camera_preview_t view = {0};
    wait_acquire(s, &view);

    inject_error(ESP_FAIL);
    wait_status(CAMERA_SERVICE_ERROR, ESP_FAIL);
    assert(camera_service_acquire_preview(s, &view) == ESP_ERR_INVALID_STATE);
    camera_preview_t fresh = {0};
    assert(camera_service_acquire_preview(s, &fresh) == ESP_ERR_INVALID_STATE);
    assert(camera_service_release_preview(s, &view) == ESP_OK);
    stop_session(s);

    s = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    push_frame(0x3333U);
    wait_acquire(s, &view);
    assert(camera_service_release_preview(s, &view) == ESP_OK);
    stop_session(s);

    s = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    pthread_mutex_lock(&g_cam.mu);
    g_cam.timeouts_left = 20;
    g_cam.timeouts_consumed = 0;
    pthread_cond_signal(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
    wait_status(CAMERA_SERVICE_ERROR, ESP_ERR_TIMEOUT);
    stop_session(s);

    s = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    pthread_mutex_lock(&g_cam.mu);
    int rel0 = g_cam.release_calls;
    g_cam.invalid_left = 1;
    pthread_cond_signal(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
    wait_releases(rel0 + 1);
    camera_service_status_t st;
    assert(camera_service_get_status(&st) == ESP_OK && st.state == CAMERA_SERVICE_STREAMING);
    push_frame(0x4444U);
    wait_acquire(s, &view);
    assert(camera_service_release_preview(s, &view) == ESP_OK);

    pthread_mutex_lock(&g_cam.mu);
    g_cam.invalid_left = 20;
    pthread_cond_signal(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
    wait_status(CAMERA_SERVICE_ERROR, ESP_ERR_INVALID_SIZE);
    stop_session(s);

    assert(camera_service_deinit() == ESP_OK);
}

typedef struct stop_call
{
    uint32_t session;
    esp_err_t result;
} stop_call_t;

static void *run_stop(void *arg)
{
    stop_call_t *call = (stop_call_t *)arg;
    call->result = camera_service_stop(call->session);
    return NULL;
}

static void test_stop_retry_and_cancel(void)
{
    reset_fake();
    assert(camera_service_init(&g_ops) == ESP_OK);
    uint32_t s = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    pthread_mutex_lock(&g_cam.mu);
    g_cam.stop_fail_left = 2;
    pthread_mutex_unlock(&g_cam.mu);
    assert(camera_service_stop(s) == ESP_FAIL);
    join_workers();
    assert(camera_service_stop(s) == ESP_OK);
    join_workers();

    for (int round = 0; round < 5; ++round)
    {
        s = start_session();
        wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
        pthread_mutex_lock(&g_cam.mu);
        int calls0 = g_cam.acquire_calls;
        pthread_mutex_unlock(&g_cam.mu);
        uint64_t deadline = mono_ms() + 2000ULL;
        while (mono_ms() < deadline)
        {
            pthread_mutex_lock(&g_cam.mu);
            int calls = g_cam.acquire_calls;
            pthread_mutex_unlock(&g_cam.mu);
            if (calls > calls0)
            {
                break;
            }
            usleep(1000);
        }
        stop_call_t call = {.session = s, .result = ESP_FAIL};
        pthread_t tid;
        assert(pthread_create(&tid, NULL, run_stop, &call) == 0);
        push_frame((uint16_t)(0x5000U + round));
        assert(pthread_join(tid, NULL) == 0);
        assert(call.result == ESP_OK);
        join_workers();
        camera_preview_t view = {0};
        assert(camera_service_acquire_preview(s, &view) == ESP_ERR_INVALID_STATE);
    }
    assert(camera_service_deinit() == ESP_OK);
}

static void _test_push_packed_black(void)
{
    pthread_mutex_lock(&g_cam.mu);
    while (g_cam.pending || g_cam.frame_held)
    {
        pthread_cond_wait(&g_cam.cv, &g_cam.mu);
    }
    g_cam.packed = true;
#if MT_CAMERA_SQUARE
    for (size_t i = 0; i < SRC_W * SRC_H * 2U; i += 2U)
    {
        g_cam.raw[i] = 128U;
        g_cam.raw[i + 1U] = 16U;
    }
#else
    memset(g_cam.raw, 0, SRC_W * SRC_H * 2U);
#endif
    g_cam.pending = true;
    pthread_cond_signal(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
}

static void _test_ppa_and_fallback(void)
{
    reset_fake();
    assert(camera_service_init(&g_ops) == ESP_OK);
    for (unsigned pass = 0; pass < 2U; ++pass)
    {
        const bool fail = pass == 1U;
        fake_ppa_expect(MT_CAMERA_SQUARE && fail, fail);
        const uint32_t session = start_session();
        wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
#if MT_CAMERA_SQUARE
        assert(camera_service_set_mirror(session, fail) == ESP_OK);
#endif
        for (unsigned frame = 1; frame <= 2U; ++frame)
        {
            _test_push_packed_black();
            camera_preview_t view = {0};
            wait_acquire(session, &view);
            /* A failed SRM request falls back on this frame and bypasses
             * the accelerator on the next one, until the session stops. */
            const uint16_t expected = fail ? 0U : 0x1357U;
            assert(view.pixels[0] == expected);
            assert(view.pixels[CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT - 1U] == expected);
            assert(fake_ppa_calls() == (fail ? 1U : frame));
            assert(camera_service_release_preview(session, &view) == ESP_OK);
        }
        stop_session(session);
        fake_ppa_assert_idle();
    }
    assert(camera_service_deinit() == ESP_OK);
}

static void test_suspend_and_resume(void)
{
    reset_fake();
    assert(camera_service_init(&g_ops) == ESP_OK);
    uint32_t s = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);

    pthread_mutex_lock(&g_cam.mu);
    while (g_cam.pending || g_cam.frame_held)
    {
        pthread_cond_wait(&g_cam.cv, &g_cam.mu);
    }
    seed_crop_frame();
    g_cam.pending = true;
    pthread_cond_signal(&g_cam.cv);
    int rel0 = g_cam.release_calls;
    pthread_mutex_unlock(&g_cam.mu);

    camera_preview_t view = {0};
    wait_acquire(s, &view);
    wait_releases(rel0 + 1);
    assert_crop_preview(view.pixels);
    const uint16_t *borrowed_ptr = view.pixels;
    uint32_t borrowed_seq = view.sequence;

    pthread_mutex_lock(&g_cam.mu);
    int stops0 = g_cam.stop_calls;
    pthread_mutex_unlock(&g_cam.mu);
    /* Leave an ordinary preview queued alongside the borrowed image. */
    push_frame(0xAAAAU);
    push_frame(0xBBBBU);
    wait_releases(rel0 + 3);
    assert(camera_service_suspend(500U) == ESP_OK);
    pthread_mutex_lock(&g_cam.mu);
    assert(g_cam.stop_calls == stops0 + 1);
    pthread_mutex_unlock(&g_cam.mu);

    assert(view.pixels == borrowed_ptr && view.sequence == borrowed_seq);
    assert_crop_preview(view.pixels);
    assert(camera_service_acquire_preview(s, &view) == ESP_ERR_NOT_FOUND);
    assert(view.pixels == borrowed_ptr && view.sequence == borrowed_seq);
    assert_crop_preview(view.pixels);
    assert(camera_service_release_preview(s, &view) == ESP_OK);

    pthread_mutex_lock(&g_cam.mu);
    int starts0 = g_cam.start_calls;
    pthread_mutex_unlock(&g_cam.mu);
    camera_service_resume();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    pthread_mutex_lock(&g_cam.mu);
    assert(g_cam.start_calls > starts0);
    pthread_mutex_unlock(&g_cam.mu);
    assert(camera_service_acquire_preview(s, &view) == ESP_ERR_NOT_FOUND);
    push_frame(0x1357U);
    wait_acquire(s, &view);
    assert(camera_service_release_preview(s, &view) == ESP_OK);

    assert(camera_service_suspend(500U) == ESP_OK);
    assert(camera_service_stop(s) == ESP_OK);
    join_workers();
    pthread_mutex_lock(&g_cam.mu);
    starts0 = g_cam.start_calls;
    pthread_mutex_unlock(&g_cam.mu);

    uint32_t fresh = 0U;
    assert(camera_service_start(&fresh) == ESP_ERR_INVALID_STATE);
    assert(fresh == 0U);
    camera_service_resume();
    pthread_mutex_lock(&g_cam.mu);
    assert(g_cam.start_calls == starts0);
    pthread_mutex_unlock(&g_cam.mu);
    assert(camera_service_acquire_preview(s, &view) == ESP_ERR_INVALID_STATE);
    assert(camera_service_deinit() == ESP_OK);
}

#if MT_CAMERA_SQUARE
static int _test_request_flash(uint32_t session)
{
    assert(camera_service_request_flash(session) == ESP_OK);
    assert(camera_service_request_flash(session) == ESP_ERR_INVALID_STATE);
    assert(camera_service_set_mirror(session, false) == ESP_ERR_INVALID_STATE);
    pthread_mutex_lock(&g_cam.mu);
    while (!g_cam.light)
    {
        pthread_cond_wait(&g_cam.cv, &g_cam.mu);
    }
    int releases = g_cam.release_calls;
    pthread_mutex_unlock(&g_cam.mu);
    return releases;
}

static void _test_flash_and_mirror(void)
{
    reset_fake();
    struct bsp_camera_ops ops = g_ops;
    ops.set_light = _test_set_light;
    assert(camera_service_init(&ops) == ESP_OK);
    assert(camera_service_get_capabilities().flash);
    const uint32_t session = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    assert(camera_service_request_flash(session + 1U) == ESP_ERR_INVALID_STATE);
    assert(camera_service_set_mirror(0U, true) == ESP_ERR_INVALID_STATE);
    pthread_mutex_lock(&g_cam.mu);
    int releases = g_cam.release_calls;
    pthread_mutex_unlock(&g_cam.mu);
    /* Queue an old-orientation frame and finish converting its successor.
     * Changing the mirror must invalidate both, even before the next DMA. */
    push_frame(0);
    push_frame(0);
    wait_releases(releases + 2);
    assert(camera_service_set_mirror(session, true) == ESP_OK);
    camera_preview_t view = {0};
    assert(camera_service_acquire_preview(session, &view) == ESP_ERR_NOT_FOUND);
    releases = _test_request_flash(session);
    for (int i = 1; i <= 2; ++i)
    {
        push_frame(0);
        wait_releases(releases + i);
        assert(camera_service_acquire_preview(session, &view) == ESP_ERR_NOT_FOUND);
    }
    pthread_mutex_lock(&g_cam.mu);
    assert(g_cam.light && !g_cam.frame_held && !g_cam.pending);
    seed_crop_frame();
    g_cam.pending = true;
    pthread_cond_signal(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);
    wait_releases(releases + 3);
    /* A slow UI still gets the lit frame after multiple normal exposures. */
    push_frame(0);
    push_frame(0);
    wait_releases(releases + 5);
    pthread_mutex_lock(&g_cam.mu);
    assert(!g_cam.light);
    pthread_mutex_unlock(&g_cam.mu);
    assert(camera_service_request_flash(session) == ESP_ERR_INVALID_STATE);
    /* A completed shutter survives a cancelled power action exactly once. */
    assert(camera_service_suspend(500U) == ESP_OK);
    camera_service_resume();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    wait_acquire(session, &view);
    assert(view.flash && view.pixels[0] == 0x001fU);
    assert(view.pixels[CAMERA_PREVIEW_WIDTH - 1U] == 0xf800U);
    assert(camera_service_set_mirror(session, false) == ESP_OK);
    push_frame(0);
    wait_acquire(session, &view);
    assert(!view.flash);
    assert(camera_service_release_preview(session, &view) == ESP_OK);

    (void)_test_request_flash(session);
    inject_error(ESP_FAIL);
    wait_status(CAMERA_SERVICE_ERROR, ESP_FAIL);
    assert(camera_service_stop(session) == ESP_OK);
    join_workers();
    const uint32_t next = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    (void)_test_request_flash(next);
    stop_session(next);
    assert(!g_cam.light);

    const uint32_t interrupted = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    (void)_test_request_flash(interrupted);
    assert(camera_service_suspend(500U) == ESP_OK);
    camera_service_resume();
    wait_status(CAMERA_SERVICE_ERROR, ESP_ERR_INVALID_STATE);
    stop_session(interrupted);
    assert(!g_cam.light);

    const uint32_t late = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    releases = _test_request_flash(late);
    push_frame(0);
    push_frame(0);
    wait_releases(releases + 2);
    pthread_mutex_lock(&g_cam.mu);
    g_cam.frame_delay = pdMS_TO_TICKS(500U);
    pthread_mutex_unlock(&g_cam.mu);
    push_frame(0);
    wait_releases(releases + 3);
    wait_status(CAMERA_SERVICE_ERROR, ESP_ERR_TIMEOUT);
    assert(camera_service_acquire_preview(late, &view) == ESP_ERR_INVALID_STATE);
    stop_session(late);
    assert(!g_cam.light);

    const uint32_t stalled = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);
    (void)_test_request_flash(stalled);
    wait_status(CAMERA_SERVICE_ERROR, ESP_ERR_TIMEOUT);
    stop_session(stalled);
    assert(!g_cam.light);
    assert(camera_service_deinit() == ESP_OK);
}

static void _test_flash_suspend_release_gate(bool resume_early)
{
    reset_fake();
    struct bsp_camera_ops ops = g_ops;
    ops.set_light = _test_set_light;
    assert(camera_service_init(&ops) == ESP_OK);
    const uint32_t session = start_session();
    wait_status(CAMERA_SERVICE_STREAMING, ESP_OK);

    push_frame(0x2468U);
    camera_preview_t view = {0};
    wait_acquire(session, &view);
    assert(!view.flash);
    const uint16_t *borrowed_ptr = view.pixels;
    const uint32_t borrowed_seq = view.sequence;

    const int releases = _test_request_flash(session);
    for (int i = 1; i <= 2; ++i)
    {
        push_frame(0);
        wait_releases(releases + i);
        assert(camera_service_acquire_preview(session, &view) == ESP_ERR_NOT_FOUND);
    }

    pthread_mutex_lock(&g_cam.mu);
    g_cam.release_gate_at = releases + 3;
    g_cam.release_gate_entered = false;
    g_cam.release_gate_unblock = false;
    seed_crop_frame();
    g_cam.pending = true;
    pthread_cond_signal(&g_cam.cv);
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 2;
    while (!g_cam.release_gate_entered)
    {
        assert(pthread_cond_timedwait(&g_cam.cv, &g_cam.mu, &deadline) == 0);
    }
    assert(!g_cam.light && g_cam.light_on_calls == 1);
    const int pulses = g_cam.light_on_calls;
    pthread_mutex_unlock(&g_cam.mu);

    assert(camera_service_suspend(0U) == ESP_ERR_TIMEOUT);
    if (resume_early)
    {
        camera_service_resume();
    }

    pthread_mutex_lock(&g_cam.mu);
    g_cam.release_gate_unblock = true;
    pthread_cond_broadcast(&g_cam.cv);
    pthread_mutex_unlock(&g_cam.mu);

    if (!resume_early)
    {
        assert(camera_service_suspend(500U) == ESP_OK);
        camera_service_resume();
    }

    wait_status(CAMERA_SERVICE_ERROR, ESP_ERR_INVALID_STATE);
    assert(view.pixels == borrowed_ptr && view.sequence == borrowed_seq && !view.flash);
    assert(camera_service_acquire_preview(session, &view) == ESP_ERR_INVALID_STATE);
    assert(camera_service_request_flash(session) == ESP_ERR_INVALID_STATE);
    pthread_mutex_lock(&g_cam.mu);
    assert(!g_cam.light && g_cam.light_on_calls == pulses);
    pthread_mutex_unlock(&g_cam.mu);

    assert(camera_service_release_preview(session, &view) == ESP_OK);
    stop_session(session);
    assert(!g_cam.light);
    assert(camera_service_deinit() == ESP_OK);
}
#endif

int main(void)
{
    assert(pthread_mutex_init(&g_cam.mu, NULL) == 0);
    assert(pthread_cond_init(&g_cam.cv, NULL) == 0);
    g_cam.raw = (uint8_t *)malloc((size_t)TEST_STRIDE * SRC_H);
    assert(g_cam.raw != NULL);

    test_init_contract();
    test_crop_borrow_and_sessions();
    test_error_timeout_and_recovery();
    test_stop_retry_and_cancel();
    test_suspend_and_resume();
    _test_ppa_and_fallback();
#if MT_CAMERA_SQUARE
    _test_flash_and_mirror();
    _test_flash_suspend_release_gate(false);
    _test_flash_suspend_release_gate(true);
#endif

    join_workers();
    assert(camera_service_deinit() == ESP_OK);
    free(g_cam.raw);
    pthread_cond_destroy(&g_cam.cv);
    pthread_mutex_destroy(&g_cam.mu);
    puts("camera_service host tests passed");
    return 0;
}
