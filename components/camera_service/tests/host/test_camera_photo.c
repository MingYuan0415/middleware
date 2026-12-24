#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "camera_photo.h"
#include "camera_service.h"
#include "freertos/task.h"
#include "photo_codec.h"
#include "photo_store.h"
#include "png.h"
#include "sd_storage_service.h"

#define PIXEL_COUNT (CAMERA_PREVIEW_WIDTH * CAMERA_PREVIEW_HEIGHT)

static struct
{
    TaskFunction_t fn;
    void *arg;
} s_pending;
static bool s_has_pending;
static bool s_fail_task;
static bool s_fail_sync;
static pthread_mutex_t s_critical_mu = PTHREAD_MUTEX_INITIALIZER;
static bool s_card_mounted;
static int s_card_handle;
static char s_roots[16][64];
static size_t s_root_count;

int __real_fsync(int fd);

int __wrap_fsync(int fd)
{
    if (s_fail_sync)
    {
        errno = ENOSPC;
        return -1;
    }
    return __real_fsync(fd);
}

void fake_task_critical_enter(portMUX_TYPE *mux)
{
    (void)mux;
    assert(pthread_mutex_lock(&s_critical_mu) == 0);
}

void fake_task_critical_exit(portMUX_TYPE *mux)
{
    (void)mux;
    assert(pthread_mutex_unlock(&s_critical_mu) == 0);
}

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name,
                                   uint32_t stack_depth, void *arg,
                                   UBaseType_t priority, TaskHandle_t *handle,
                                   BaseType_t core_id)
{
    (void)name;
    (void)stack_depth;
    (void)priority;
    (void)handle;
    (void)core_id;
    if (s_fail_task)
    {
        return pdFAIL;
    }
    assert(!s_has_pending);
    s_pending.fn = fn;
    s_pending.arg = arg;
    s_has_pending = true;
    return pdPASS;
}

void vTaskDelete(TaskHandle_t task)
{
    (void)task;
}

static void _photo_run_pending_task(void)
{
    assert(s_has_pending);
    TaskFunction_t fn = s_pending.fn;
    void *arg = s_pending.arg;
    s_has_pending = false;
    fn(arg);
}

static const camera_photo_result_t *_photo_finish_job(camera_photo_t **job)
{
    _photo_run_pending_task();
    const camera_photo_result_t *result = camera_photo_poll(*job);
    assert(result != NULL);
    return result;
}

static sd_storage_service_snapshot_t _photo_snapshot(void)
{
    sd_storage_service_snapshot_t snap;
    assert(sd_storage_service_get_snapshot(&snap) == ESP_OK);
    return snap;
}

static esp_err_t _photo_fake_mount(void *context, const sd_storage_service_config_t *config,
                                   sd_storage_service_mount_mode_t mode, void **out_handle)
{
    (void)context;
    (void)mode;
    assert(config != NULL && config->mount_path != NULL);
    s_card_mounted = true;
    *out_handle = &s_card_handle;
    return ESP_OK;
}

static esp_err_t _photo_fake_unmount(void *context, void *handle)
{
    (void)context;
    assert(handle == &s_card_handle);
    s_card_mounted = false;
    return ESP_OK;
}

static bool _photo_fake_is_mounted(void *context, void *handle)
{
    (void)context;
    return s_card_mounted && handle == &s_card_handle;
}

static esp_err_t _photo_fake_format(void *context, void *handle,
                                    const sd_storage_service_config_t *config)
{
    (void)context;
    (void)config;
    assert(handle == &s_card_handle);
    s_card_mounted = true;
    return ESP_OK;
}

static esp_err_t _photo_fake_get_space(void *context, void *handle,
                                       uint64_t *total, uint64_t *free_bytes)
{
    (void)context;
    assert(handle == &s_card_handle);
    *total = 16U * 1024U * 1024U;
    *free_bytes = 8U * 1024U * 1024U;
    return ESP_OK;
}

static void _photo_make_subdir(const char *path)
{
    assert(mkdir(path, 0755) == 0);
}

static void _photo_join_path(char *out, size_t bytes, const char *dir, const char *name)
{
    int n = snprintf(out, bytes, "%s/%s", dir, name);
    assert(n >= 0 && (size_t)n < bytes);
}

static void _photo_write_bytes(const char *path, const void *data, size_t size)
{
    FILE *file = fopen(path, "wb");
    assert(file != NULL);
    if (size > 0U)
    {
        assert(fwrite(data, 1U, size, file) == size);
    }
    assert(fclose(file) == 0);
}

static void _photo_assert_file_bytes(const char *path, const void *expected, size_t size)
{
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    uint8_t buffer[256];
    assert(size <= sizeof(buffer));
    assert(fread(buffer, 1U, size, file) == size);
    assert(memcmp(buffer, expected, size) == 0);
    assert(fgetc(file) == EOF);
    assert(fclose(file) == 0);
}

static void _photo_mount_fresh(const char **out_root)
{
    assert(sd_storage_service_deinit() == ESP_OK);
    assert(s_root_count < 16U);
    char templ[] = "/tmp/mtphotoXXXXXX";
    char *dir = mkdtemp(templ);
    assert(dir != NULL);
    assert(strlen(dir) < sizeof(s_roots[0]));
    snprintf(s_roots[s_root_count], sizeof(s_roots[0]), "%s", dir);
    ++s_root_count;
    const sd_storage_service_config_t config = {dir, 16, 0U};
    assert(sd_storage_service_init(&config) == ESP_OK);
    assert(camera_photo_generation() > 0U);
    *out_root = s_roots[s_root_count - 1U];
}

static void _photo_remove_tree(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
    {
        return;
    }
    if (S_ISDIR(st.st_mode))
    {
        DIR *dir = opendir(path);
        assert(dir != NULL);
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL)
        {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            {
                continue;
            }
            char child[512];
            _photo_join_path(child, sizeof(child), path, entry->d_name);
            _photo_remove_tree(child);
        }
        assert(closedir(dir) == 0);
        assert(rmdir(path) == 0);
    }
    else
    {
        assert(unlink(path) == 0);
    }
}

static void test_no_card_and_arguments(void)
{
    static const uint16_t pixels[PIXEL_COUNT];
    camera_photo_t *job = NULL;

    assert(sd_storage_service_deinit() == ESP_OK);
    assert(!sd_storage_service_is_mounted());
    assert(camera_photo_generation() == 0U);
    assert(camera_photo_save(&job, pixels) == ESP_ERR_INVALID_STATE);
    assert(job == NULL);
    assert(camera_photo_load(&job, NULL, 0) == ESP_ERR_INVALID_STATE);
    assert(job == NULL);

    assert(camera_photo_save(NULL, pixels) == ESP_ERR_INVALID_ARG);
    assert(camera_photo_save(&job, NULL) == ESP_ERR_INVALID_ARG);
    assert(camera_photo_load(NULL, NULL, 0) == ESP_ERR_INVALID_ARG);
    assert(camera_photo_load(&job, "", 2) == ESP_ERR_INVALID_ARG);
    char long_cursor[257];
    memset(long_cursor, 'a', sizeof(long_cursor) - 1U);
    long_cursor[sizeof(long_cursor) - 1U] = '\0';
    assert(camera_photo_load(&job, long_cursor, 1) == ESP_ERR_INVALID_ARG);
    assert(job == NULL);
    assert(camera_photo_poll(NULL) == NULL);
    camera_photo_release(NULL);
    camera_photo_release(&job);
}

static void _photo_fill_preview(uint16_t *pixels)
{
    for (size_t i = 0U; i < PIXEL_COUNT; ++i)
    {
        pixels[i] = (uint16_t)((i * 40503U + (i >> 5U)) & 0xFFFFU);
    }
}

static void test_save_roundtrip_and_inflight_lease(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    uint16_t *pixels = malloc(PIXEL_COUNT * sizeof(*pixels));
    uint16_t *expected = malloc(PIXEL_COUNT * sizeof(*expected));
    assert(pixels != NULL && expected != NULL);
    _photo_fill_preview(pixels);
    memcpy(expected, pixels, PIXEL_COUNT * sizeof(*pixels));

    const uint32_t generation = camera_photo_generation();
    const uint32_t revision = sd_storage_service_content_revision();
    camera_photo_t *job = NULL;
    assert(camera_photo_save(&job, pixels) == ESP_OK);
    memset(pixels, 0xA5, PIXEL_COUNT * sizeof(*pixels));

    sd_storage_service_snapshot_t snap = _photo_snapshot();
    assert(snap.session_users == 1U && snap.access_users == 0U);
    assert(camera_photo_poll(job) == NULL);
    camera_photo_t *other = NULL;
    assert(camera_photo_save(&other, pixels) == ESP_ERR_TIMEOUT);
    assert(camera_photo_load(&other, NULL, 0) == ESP_ERR_TIMEOUT);
    assert(other == NULL);
    assert(camera_photo_save(&job, pixels) == ESP_ERR_INVALID_STATE);
    assert(sd_storage_service_unmount(generation) == ESP_ERR_INVALID_STATE);
    assert(sd_storage_service_format(NULL, generation) == ESP_ERR_INVALID_STATE);

    const camera_photo_result_t *result = _photo_finish_job(&job);
    assert(result->error == ESP_OK && result->pixels == NULL);
    assert(result->generation == generation);
    snap = _photo_snapshot();
    assert(snap.session_users == 0U && snap.access_users == 0U);
    assert(snap.revision == revision + 1U);
    camera_photo_release(&job);
    assert(job == NULL);

    assert(camera_photo_load(&job, NULL, 0) == ESP_OK);
    snap = _photo_snapshot();
    assert(snap.access_users == 1U && snap.session_users == 0U);
    assert(sd_storage_service_unmount(generation) == ESP_ERR_INVALID_STATE);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_OK);
    assert(strcmp(result->name, "IMG00001.PNG") == 0 && result->count == 1U);
    assert(result->width == CAMERA_PREVIEW_WIDTH && result->height == CAMERA_PREVIEW_HEIGHT);
    assert(result->pixels != NULL);
    assert(memcmp(result->pixels, expected, PIXEL_COUNT * sizeof(*expected)) == 0);
    assert(sd_storage_service_content_revision() == revision + 1U);
    camera_photo_release(&job);
    assert(_photo_snapshot().access_users == 0U);
    free(pixels);
    free(expected);
    (void)root;
}

static void test_pending_release_and_unmount(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    uint16_t *pixels = malloc(PIXEL_COUNT * sizeof(*pixels));
    assert(pixels != NULL);
    _photo_fill_preview(pixels);
    const uint32_t generation = camera_photo_generation();

    camera_photo_t *job = NULL;
    assert(camera_photo_save(&job, pixels) == ESP_OK);
    camera_photo_release(&job);
    assert(job == NULL);
    assert(_photo_snapshot().session_users == 1U);
    assert(camera_photo_generation() == generation);

    camera_photo_t *other = NULL;
    assert(camera_photo_load(&other, NULL, 0) == ESP_ERR_TIMEOUT);
    assert(other == NULL);
    _photo_run_pending_task();
    assert(_photo_snapshot().session_users == 0U);
    assert(camera_photo_generation() == generation);
    assert(sd_storage_service_unmount(generation) == ESP_OK);
    assert(camera_photo_generation() == 0U && !s_card_mounted);
    free(pixels);
}

static void test_launch_failure_rollback(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    uint16_t *pixels = calloc(PIXEL_COUNT, sizeof(*pixels));
    assert(pixels != NULL);
    camera_photo_t *job = NULL;

    s_fail_task = true;
    assert(camera_photo_save(&job, pixels) == ESP_ERR_NO_MEM);
    assert(job == NULL && !s_has_pending);
    assert(camera_photo_load(&job, NULL, 0) == ESP_ERR_NO_MEM);
    assert(job == NULL && !s_has_pending);
    sd_storage_service_snapshot_t snap = _photo_snapshot();
    assert(snap.session_users == 0U && snap.access_users == 0U);

    s_fail_task = false;
    assert(camera_photo_save(&job, pixels) == ESP_OK);
    camera_photo_release(&job);
    _photo_run_pending_task();
    snap = _photo_snapshot();
    assert(snap.session_users == 0U && snap.access_users == 0U);
    free(pixels);
}

static sd_storage_service_usage_t _photo_acquire_usage(void)
{
    sd_storage_service_usage_t usage;
    assert(sd_storage_service_usage_acquire(SD_STORAGE_SERVICE_USAGE_ACCESS,
                                            &usage) == ESP_OK);
    return usage;
}

static void _photo_assert_store_pick(sd_storage_service_usage_t *usage,
                                     const char *cursor, int direction,
                                     const char *expected_name, uint32_t expected_count)
{
    char name[PHOTO_NAME_BYTES];
    uint32_t count = 0U;
    uint8_t *data = NULL;
    size_t size = 0U;
    assert(photo_store_read(usage, cursor, direction, name, &count,
                            &data, &size) == ESP_OK);
    assert(strcmp(name, expected_name) == 0 && count == expected_count);
    assert(data != NULL && size == strlen(expected_name) + 1U);
    assert(memcmp(data, expected_name, size) == 0);
    free(data);
}

static void test_store_filters_wrap_and_generation(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    char dcim[128], path[160];
    _photo_join_path(dcim, sizeof(dcim), root, "DCIM");
    _photo_join_path(path, sizeof(path), root, "target_dir");
    _photo_make_subdir(path);
    assert(symlink("target_dir", dcim) == 0);

    sd_storage_service_usage_t usage = _photo_acquire_usage();
    char name[PHOTO_NAME_BYTES] = "preset";
    uint32_t count = 99U;
    uint8_t *data = NULL;
    size_t size = 99U;
    assert(photo_store_read(&usage, NULL, 0, name, &count, &data, &size) == ESP_FAIL);
    assert(name[0] == '\0' && count == 0U && data == NULL && size == 0U);
    assert(unlink(dcim) == 0);

    assert(photo_store_read(&usage, NULL, 0, name, &count, &data, &size) == ESP_ERR_NOT_FOUND);
    _photo_make_subdir(dcim);
    assert(photo_store_read(&usage, NULL, 0, name, &count, &data, &size) == ESP_ERR_NOT_FOUND);

    sd_storage_service_usage_t stale = usage;
    stale.generation += 1U;
    assert(photo_store_read(&stale, NULL, 0, name, &count, &data, &size) == ESP_ERR_INVALID_STATE);
    assert(photo_store_save(&stale, (const uint8_t *)"x", 1U) == ESP_ERR_INVALID_STATE);

    const char *names[] = {"IMG00001.PNG", "IMG00002.PNG", "b.jpg", "c.JPEG"};
    for (size_t i = 0U; i < sizeof(names) / sizeof(names[0]); ++i)
    {
        char file_path[200];
        _photo_join_path(file_path, sizeof(file_path), dcim, names[i]);
        _photo_write_bytes(file_path, names[i], strlen(names[i]) + 1U);
    }
    _photo_join_path(path, sizeof(path), dcim, "notes.txt");
    _photo_write_bytes(path, "text", 5U);
    _photo_join_path(path, sizeof(path), dcim, ".hidden.png");
    _photo_write_bytes(path, "hidden", 7U);
    _photo_join_path(path, sizeof(path), dcim, "dir\\hidden.png");
    _photo_write_bytes(path, "hidden", 7U);
    _photo_join_path(path, sizeof(path), dcim, "IMG00009_0.TMP");
    _photo_write_bytes(path, "tmp", 4U);
    _photo_join_path(path, sizeof(path), dcim, "dir.png");
    _photo_make_subdir(path);
    _photo_join_path(path, sizeof(path), dcim, "link.png");
    assert(symlink("c.JPEG", path) == 0);

    _photo_assert_store_pick(&usage, NULL, 0, "c.JPEG", 4U);
    _photo_assert_store_pick(&usage, "c.JPEG", 1, "b.jpg", 4U);
    _photo_assert_store_pick(&usage, "b.jpg", 1, "IMG00002.PNG", 4U);
    _photo_assert_store_pick(&usage, "IMG00002.PNG", 1, "IMG00001.PNG", 4U);
    _photo_assert_store_pick(&usage, "IMG00001.PNG", 1, "c.JPEG", 4U);
    _photo_assert_store_pick(&usage, "c.JPEG", -1, "IMG00001.PNG", 4U);
    _photo_assert_store_pick(&usage, "IMG00001.PNG", -1, "IMG00002.PNG", 4U);
    assert(_photo_snapshot().access_users == 1U);
    assert(sd_storage_service_usage_release(&usage) == ESP_OK);

    camera_photo_t *job = NULL;
    assert(camera_photo_load(&job, NULL, 0) == ESP_OK);
    /* The symlink is skipped. The highest selected name still survives a decode error. */
    const camera_photo_result_t *result = _photo_finish_job(&job);
    assert(strcmp(result->name, "c.JPEG") == 0 && result->count == 4U);
    assert(result->error == ESP_ERR_INVALID_RESPONSE && result->pixels == NULL);
    camera_photo_release(&job);
}

static void test_missing_dcim_via_job_and_corrupt_files(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    camera_photo_t *job = NULL;
    assert(camera_photo_load(&job, NULL, 0) == ESP_OK);
    const camera_photo_result_t *result = _photo_finish_job(&job);
    assert(result->error == ESP_ERR_NOT_FOUND && result->count == 0U);
    camera_photo_release(&job);

    char dcim[128], path[160];
    _photo_join_path(dcim, sizeof(dcim), root, "DCIM");
    _photo_make_subdir(dcim);
    _photo_join_path(path, sizeof(path), dcim, "bad.png");
    _photo_write_bytes(path, "not a png", 9U);
    _photo_join_path(path, sizeof(path), dcim, "bad.jpg");
    const uint8_t jpeg_head[] = {0xFFU, 0xD8U, 0xFFU, 0xE0U, 0x00U};
    _photo_write_bytes(path, jpeg_head, sizeof(jpeg_head));

    assert(camera_photo_load(&job, NULL, 0) == ESP_OK);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_ERR_INVALID_RESPONSE);
    assert(strcmp(result->name, "bad.png") == 0 && result->count == 2U);
    assert(result->pixels == NULL && result->width == 0U && result->height == 0U);
    camera_photo_release(&job);

    assert(camera_photo_load(&job, "bad.png", 1) == ESP_OK);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_ERR_INVALID_RESPONSE);
    assert(strcmp(result->name, "bad.jpg") == 0 && result->count == 2U);
    assert(result->pixels == NULL);
    camera_photo_release(&job);
}

static void test_size_limits_and_save_collisions(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    char dcim[128], path[200];
    _photo_join_path(dcim, sizeof(dcim), root, "DCIM");
    _photo_make_subdir(dcim);
    sd_storage_service_usage_t usage = _photo_acquire_usage();

    _photo_join_path(path, sizeof(path), dcim, "zz_empty.png");
    _photo_write_bytes(path, "", 0U);
    char name[PHOTO_NAME_BYTES];
    uint32_t count = 0U;
    uint8_t *data = NULL;
    size_t size = 0U;
    assert(photo_store_read(&usage, NULL, 0, name, &count, &data, &size) == ESP_ERR_INVALID_SIZE);
    assert(strcmp(name, "zz_empty.png") == 0 && data == NULL);
    assert(unlink(path) == 0);

    _photo_join_path(path, sizeof(path), dcim, "zz_big.png");
    int fd = open(path, O_CREAT | O_WRONLY, 0644);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)(4U * 1024U * 1024U + 1U)) == 0);
    assert(close(fd) == 0);
    assert(photo_store_read(&usage, NULL, 0, name, &count, &data, &size) == ESP_ERR_INVALID_SIZE);
    assert(strcmp(name, "zz_big.png") == 0 && data == NULL);
    assert(unlink(path) == 0);

    _photo_join_path(path, sizeof(path), dcim, "IMG00005.PNG");
    _photo_write_bytes(path, "KEEP5", 6U);
    _photo_join_path(path, sizeof(path), dcim, "IMG00006_0.TMP");
    _photo_write_bytes(path, "TMPKEEP", 8U);

    const uint32_t revision = sd_storage_service_content_revision();
    assert(photo_store_save(&usage, (const uint8_t *)"PNG6", 5U) == ESP_OK);
    assert(sd_storage_service_content_revision() == revision + 1U);
    assert(photo_store_read(&usage, NULL, 0, name, &count, &data, &size) == ESP_OK);
    assert(strcmp(name, "IMG00007.PNG") == 0 && count == 2U);
    assert(size == 5U && memcmp(data, "PNG6", 5U) == 0);
    free(data);
    data = NULL;
    _photo_join_path(path, sizeof(path), dcim, "IMG00007_1.TMP");
    assert(access(path, F_OK) != 0);
    _photo_join_path(path, sizeof(path), dcim, "IMG00006_0.TMP");
    _photo_assert_file_bytes(path, "TMPKEEP", 8U);

    assert(photo_store_save(&usage, (const uint8_t *)"PNG7", 5U) == ESP_OK);
    assert(sd_storage_service_content_revision() == revision + 2U);
    _photo_join_path(path, sizeof(path), dcim, "IMG00005.PNG");
    _photo_assert_file_bytes(path, "KEEP5", 6U);

    _photo_join_path(path, sizeof(path), dcim, "IMG99999.PNG");
    _photo_write_bytes(path, "LAST", 5U);
    _photo_join_path(path, sizeof(path), dcim, "img00001.png");
    _photo_write_bytes(path, "FIRST", 6U);
    assert(photo_store_save(&usage, (const uint8_t *)"NEXT", 5U) == ESP_OK);
    _photo_assert_file_bytes(path, "FIRST", 6U);
    _photo_join_path(path, sizeof(path), dcim, "IMG00002.PNG");
    _photo_assert_file_bytes(path, "NEXT", 5U);
    _photo_join_path(path, sizeof(path), dcim, "IMG99999.PNG");
    _photo_assert_file_bytes(path, "LAST", 5U);
    assert(sd_storage_service_usage_release(&usage) == ESP_OK);
    assert(_photo_snapshot().access_users == 0U);
}

static void test_failed_save_cleanup(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    const uint32_t revision = sd_storage_service_content_revision();
    static const uint16_t pixels[PIXEL_COUNT];
    camera_photo_t *job = NULL;
    s_fail_sync = true;
    assert(camera_photo_save(&job, pixels) == ESP_OK);
    assert(_photo_finish_job(&job)->error == ESP_ERR_NO_MEM);
    camera_photo_release(&job);
    s_fail_sync = false;
    assert(_photo_snapshot().session_users == 0U);
    assert(sd_storage_service_content_revision() == revision);
    char dcim[128];
    _photo_join_path(dcim, sizeof(dcim), root, "DCIM");
    assert(rmdir(dcim) == 0);
}

static void test_png_fit_alpha_and_limit(void)
{
    uint8_t rgba[2049U * 2U * 4U] = {0};
    /* Half-opaque red followed by a transparent pixel after 2:1 sampling. */
    rgba[0] = 255U;
    rgba[3] = 128U;
    rgba[8] = 255U;
    png_image image =
    {
        .version = PNG_IMAGE_VERSION,
        .format = PNG_FORMAT_RGBA,
        .width = 640U,
        .height = 2U,
    };
    uint8_t encoded[4096];
    png_alloc_size_t size = sizeof(encoded);
    assert(png_image_write_to_memory(&image, encoded, &size, 0, rgba, 0, NULL));
    uint16_t *pixels = NULL;
    uint16_t width = 0U;
    uint16_t height = 0U;
    assert(photo_codec_decode(encoded, size, &pixels, &width, &height) == ESP_OK);
    assert(width == 320U && height == 1U);
    assert(pixels[0] == 0x8000U && pixels[1] == 0U);
    free(pixels);

    image.width = 2049U;
    size = sizeof(encoded);
    assert(png_image_write_to_memory(&image, encoded, &size, 0, rgba, 0, NULL));
    assert(photo_codec_decode(encoded, size, &pixels, &width, &height) == ESP_ERR_INVALID_SIZE);
    assert(pixels == NULL && width == 0U && height == 0U);
}

static void test_jpeg_decode(void)
{
    FILE *file = fopen(PHOTO_TEST_JPEG, "rb");
    assert(file != NULL);
    uint8_t bytes[16384];
    const size_t size = fread(bytes, 1U, sizeof(bytes), file);
    assert(feof(file) && size > 0U);
    assert(fclose(file) == 0);
    uint16_t *pixels = NULL;
    uint16_t width = 0U;
    uint16_t height = 0U;
    assert(photo_codec_decode(bytes, size, &pixels, &width, &height) == ESP_OK);
    assert(pixels != NULL && width == 88U && height == 31U);
    free(pixels);
}

int main(void)
{
    const sd_storage_service_mount_ops_t ops =
    {
        .context = NULL,
        .mount = _photo_fake_mount,
        .unmount = _photo_fake_unmount,
        .is_mounted = _photo_fake_is_mounted,
        .format = _photo_fake_format,
        .get_space = _photo_fake_get_space,
    };
    assert(sd_storage_service_register_mount_ops(&ops) == ESP_OK);

    test_no_card_and_arguments();
    test_save_roundtrip_and_inflight_lease();
    test_pending_release_and_unmount();
    test_launch_failure_rollback();
    test_store_filters_wrap_and_generation();
    test_missing_dcim_via_job_and_corrupt_files();
    test_size_limits_and_save_collisions();
    test_failed_save_cleanup();
    test_png_fit_alpha_and_limit();
    test_jpeg_decode();

    assert(sd_storage_service_deinit() == ESP_OK);
    for (size_t i = 0U; i < s_root_count; ++i)
    {
        _photo_remove_tree(s_roots[i]);
    }
    return 0;
}
