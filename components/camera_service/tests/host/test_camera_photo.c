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

#include "photo_service.h"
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

static const photo_result_t *_photo_finish_job(photo_job_t **job)
{
    _photo_run_pending_task();
    const photo_result_t *result = photo_service_poll(*job);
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
    assert(photo_service_generation() > 0U);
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

static void test_relative_path(void)
{
    char path[64] = "old";
    assert(photo_service_relative_path(NULL, path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(path[0] == '\0');
    assert(photo_service_relative_path("a.PNG", NULL, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(photo_service_relative_path("MiXeD.JpEg", path, sizeof(path)) == ESP_OK);
    assert(strcmp(path, "DCIM/MiXeD.JpEg") == 0);
    assert(photo_service_relative_path("a.PNG", path, sizeof("DCIM/a.PNG")) == ESP_OK);
    assert(strcmp(path, "DCIM/a.PNG") == 0);
    assert(photo_service_relative_path("", path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(photo_service_relative_path(".hidden.png", path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(photo_service_relative_path("notes.txt", path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(path[0] == '\0');
    assert(photo_service_relative_path("../evil.png", path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(photo_service_relative_path("dir/evil.png", path, sizeof(path)) == ESP_ERR_INVALID_ARG);
    assert(path[0] == '\0');
    assert(photo_service_relative_path("a.PNG", path, sizeof("DCIM/a.PNG") - 1U) ==
           ESP_ERR_INVALID_SIZE);
    assert(path[0] == '\0');
    assert(photo_service_relative_path("a.PNG", path, 0U) == ESP_ERR_INVALID_SIZE);
}

static void test_no_card_and_arguments(void)
{
    static const uint16_t pixels[PIXEL_COUNT];
    photo_job_t *job = NULL;

    assert(sd_storage_service_deinit() == ESP_OK);
    assert(!sd_storage_service_is_mounted());
    assert(photo_service_generation() == 0U);
    assert(photo_service_save(&job, pixels) == ESP_ERR_INVALID_STATE);
    assert(job == NULL);
    assert(photo_service_index(&job) == ESP_ERR_INVALID_STATE);
    assert(job == NULL);

    assert(photo_service_save(NULL, pixels) == ESP_ERR_INVALID_ARG);
    assert(photo_service_save(&job, NULL) == ESP_ERR_INVALID_ARG);
    assert(photo_service_index(NULL) == ESP_ERR_INVALID_ARG);
    assert(photo_service_load(&job, "", 0, 0, 120, 120) == ESP_ERR_INVALID_ARG);
    char long_cursor[257];
    memset(long_cursor, 'a', sizeof(long_cursor) - 1U);
    long_cursor[sizeof(long_cursor) - 1U] = '\0';
    assert(photo_service_load(&job, long_cursor, 0, 0, 120, 120) == ESP_ERR_INVALID_ARG);
    assert(job == NULL);
    assert(photo_service_poll(NULL) == NULL);
    photo_service_release(NULL);
    photo_service_release(&job);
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

    const uint32_t generation = photo_service_generation();
    const uint32_t revision = sd_storage_service_content_revision();
    photo_job_t *job = NULL;
    assert(photo_service_save(&job, pixels) == ESP_OK);
    memset(pixels, 0xA5, PIXEL_COUNT * sizeof(*pixels));

    sd_storage_service_snapshot_t snap = _photo_snapshot();
    assert(snap.session_users == 1U && snap.access_users == 0U);
    assert(photo_service_poll(job) == NULL);
    photo_job_t *other = NULL;
    assert(photo_service_save(&other, pixels) == ESP_ERR_TIMEOUT);
    assert(photo_service_index(&other) == ESP_ERR_TIMEOUT);
    assert(other == NULL);
    assert(photo_service_save(&job, pixels) == ESP_ERR_INVALID_STATE);
    assert(sd_storage_service_unmount(generation) == ESP_ERR_INVALID_STATE);
    assert(sd_storage_service_format(NULL, generation) == ESP_ERR_INVALID_STATE);

    const photo_result_t *result = _photo_finish_job(&job);
    assert(result->error == ESP_OK && result->pixels == NULL);
    assert(result->generation == generation);
    assert(result->revision == revision + 1U);
    assert(strcmp(result->name, "IMG00001.PNG") == 0);
    snap = _photo_snapshot();
    assert(snap.session_users == 0U && snap.access_users == 0U);
    assert(snap.revision == revision + 1U);
    photo_service_release(&job);
    assert(job == NULL);

    assert(photo_service_load(&job, "IMG00001.PNG", generation, revision,
                              CAMERA_PREVIEW_WIDTH, CAMERA_PREVIEW_HEIGHT) ==
           ESP_ERR_INVALID_STATE);
    assert(photo_service_load(&job, "IMG00001.PNG", generation, revision + 1U,
                              CAMERA_PREVIEW_WIDTH, CAMERA_PREVIEW_HEIGHT) == ESP_OK);
    snap = _photo_snapshot();
    assert(snap.access_users == 1U && snap.session_users == 0U);
    assert(sd_storage_service_unmount(generation) == ESP_ERR_INVALID_STATE);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_OK);
    assert(strcmp(result->name, "IMG00001.PNG") == 0);
    assert(result->width == CAMERA_PREVIEW_WIDTH && result->height == CAMERA_PREVIEW_HEIGHT);
    assert(result->pixels != NULL);
    assert(memcmp(result->pixels, expected, PIXEL_COUNT * sizeof(*expected)) == 0);
    assert(sd_storage_service_content_revision() == revision + 1U);
    photo_service_release(&job);
    assert(_photo_snapshot().access_users == 0U);
    assert(photo_service_load(&job, "IMG00001.PNG", generation, revision + 1U, 368, 448) == ESP_OK);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_OK);
    if (PHOTO_CAPTURE_WIDTH == PHOTO_CAPTURE_HEIGHT)
    {
        assert(result->width == 368U && result->height == 368U);
    }
    else
    {
        assert(result->width == 298U && result->height == 448U);
    }
    photo_service_release(&job);
    assert(photo_service_load(&job, "IMG00001.PNG", generation, revision + 1U, 96, 96) == ESP_OK);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_OK &&
           result->width == (PHOTO_CAPTURE_WIDTH * 96U) / PHOTO_CAPTURE_HEIGHT &&
           result->height == 96U);
    photo_service_release(&job);
    assert(photo_service_retain(NULL) == NULL);
    assert(photo_service_load_exact(&job, "IMG00001.PNG", generation, revision + 1U,
                                    PHOTO_CAPTURE_WIDTH, PHOTO_CAPTURE_HEIGHT) == ESP_OK);
    assert(photo_service_retain(job) == NULL);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_OK);
    assert(strcmp(result->name, "IMG00001.PNG") == 0);
    assert(result->generation == generation && result->revision == revision + 1U);
    assert(result->width == PHOTO_CAPTURE_WIDTH && result->height == PHOTO_CAPTURE_HEIGHT);
    assert(result->pixels != NULL);
    assert(memcmp(result->pixels, expected, PIXEL_COUNT * sizeof(*expected)) == 0);
    assert(sd_storage_service_content_revision() == revision + 1U);
    photo_job_t *retained = photo_service_retain(job);
    assert(retained == job);
    photo_service_release(&job);
    assert(job == NULL);
    assert(_photo_snapshot().access_users == 0U);
    const photo_result_t *retained_result = photo_service_poll(retained);
    assert(retained_result == result);
    assert(retained_result->pixels != NULL);
    assert(memcmp(retained_result->pixels, expected, PIXEL_COUNT * sizeof(*expected)) == 0);
    snap = _photo_snapshot();
    assert(snap.access_users == 0U && snap.session_users == 0U);
    photo_service_release(&retained);
    assert(retained == NULL);
    assert(photo_service_load_exact(&job, "IMG00001.PNG", generation, revision + 1U, 160, 240) ==
           ESP_OK);
    snap = _photo_snapshot();
    assert(snap.access_users == 1U && snap.session_users == 0U);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_ERR_INVALID_SIZE);
    assert(result->width == PHOTO_CAPTURE_WIDTH && result->height == PHOTO_CAPTURE_HEIGHT);
    assert(result->pixels == NULL);
    assert(sd_storage_service_content_revision() == revision + 1U);
    photo_service_release(&job);
    assert(job == NULL);
    snap = _photo_snapshot();
    assert(snap.access_users == 0U && snap.session_users == 0U);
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
    const uint32_t generation = photo_service_generation();

    photo_job_t *job = NULL;
    assert(photo_service_save(&job, pixels) == ESP_OK);
    photo_service_release(&job);
    assert(job == NULL);
    assert(_photo_snapshot().session_users == 1U);
    assert(photo_service_generation() == generation);

    photo_job_t *other = NULL;
    assert(photo_service_index(&other) == ESP_ERR_TIMEOUT);
    assert(other == NULL);
    _photo_run_pending_task();
    assert(_photo_snapshot().session_users == 0U);
    assert(photo_service_generation() == generation);
    assert(sd_storage_service_unmount(generation) == ESP_OK);
    assert(photo_service_generation() == 0U && !s_card_mounted);
    free(pixels);
}

static void test_launch_failure_rollback(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    uint16_t *pixels = calloc(PIXEL_COUNT, sizeof(*pixels));
    assert(pixels != NULL);
    photo_job_t *job = NULL;

    s_fail_task = true;
    assert(photo_service_save(&job, pixels) == ESP_ERR_NO_MEM);
    assert(job == NULL && !s_has_pending);
    assert(photo_service_index(&job) == ESP_ERR_NO_MEM);
    assert(job == NULL && !s_has_pending);
    sd_storage_service_snapshot_t snap = _photo_snapshot();
    assert(snap.session_users == 0U && snap.access_users == 0U);

    s_fail_task = false;
    assert(photo_service_save(&job, pixels) == ESP_OK);
    photo_service_release(&job);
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

static void test_store_order_filters_and_generation(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    char dcim[128], path[160];
    _photo_join_path(dcim, sizeof(dcim), root, "DCIM");
    _photo_join_path(path, sizeof(path), root, "target_dir");
    _photo_make_subdir(path);
    assert(symlink("target_dir", dcim) == 0);

    sd_storage_service_usage_t usage = _photo_acquire_usage();
    char name[PHOTO_NAME_BYTES];
    photo_entry_t *entries = NULL;
    uint32_t count = 99U;
    uint8_t *data = NULL;
    size_t size = 0U;
    assert(photo_store_index(&usage, &entries, &count) == ESP_FAIL);
    assert(entries == NULL && count == 0U);
    assert(unlink(dcim) == 0);
    assert(photo_store_index(&usage, &entries, &count) == ESP_OK && count == 0U);
    _photo_make_subdir(dcim);
    assert(photo_store_index(&usage, &entries, &count) == ESP_OK && count == 0U);

    sd_storage_service_usage_t stale = usage;
    stale.generation += 1U;
    assert(photo_store_index(&stale, &entries, &count) == ESP_ERR_INVALID_STATE);
    assert(photo_store_save(&stale, (const uint8_t *)"x", 1U, name) == ESP_ERR_INVALID_STATE);

    const char *names[] = {"IMG00001.PNG", "IMG00002.PNG", "b.jpg", "c.JPEG"};
    for (size_t i = 0U; i < sizeof(names) / sizeof(names[0]); ++i)
    {
        char file_path[200];
        _photo_join_path(file_path, sizeof(file_path), dcim, names[i]);
        _photo_write_bytes(file_path, names[i], strlen(names[i]) + 1U);
        struct timespec times[2] = {{.tv_sec = 100}, {.tv_sec = i == 0U ? 200 : 100}};
        assert(utimensat(AT_FDCWD, file_path, times, 0) == 0);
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

    assert(photo_store_index(&usage, &entries, &count) == ESP_OK && count == 4U);
    const char *order[] = {"IMG00001.PNG", "c.JPEG", "b.jpg", "IMG00002.PNG"};
    for (uint32_t i = 0; i < count; ++i)
    {
        assert(strcmp(entries[i].name, order[i]) == 0);
        assert(photo_store_read(&usage, order[i], &data, &size) == ESP_OK);
        assert(size == strlen(order[i]) + 1U && strcmp((const char *)data, order[i]) == 0);
        free(data);
        data = NULL;
    }
    photo_store_free(entries, count);
    assert(photo_store_read(&usage, "../evil.png", &data, &size) != ESP_OK);
    assert(photo_store_read(&usage, "link.png", &data, &size) != ESP_OK);
    assert(_photo_snapshot().access_users == 1U);
    assert(sd_storage_service_usage_release(&usage) == ESP_OK);

    photo_job_t *job = NULL;
    assert(photo_service_index(&job) == ESP_OK);
    const photo_result_t *result = _photo_finish_job(&job);
    assert(result->error == ESP_OK && result->count == 4U);
    assert(strcmp(result->entries[0].name, order[0]) == 0);
    photo_service_release(&job);
}

static void test_large_index_and_stale_job(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    char dcim[128], path[192];
    _photo_join_path(dcim, sizeof(dcim), root, "DCIM");
    _photo_make_subdir(dcim);
    for (unsigned i = 0; i < 512; ++i)
    {
        snprintf(path, sizeof(path), "%s/%04u.png", dcim, i);
        _photo_write_bytes(path, "bad", 3);
    }
    photo_job_t *job = NULL;
    assert(photo_service_index(&job) == ESP_OK);
    const photo_result_t *index = _photo_finish_job(&job);
    assert(index->count == 512U && index->error == ESP_OK);
    photo_job_t *load = NULL;
    assert(photo_service_load(&load, index->entries[4].name, index->generation,
                              index->revision, 80, 80) == ESP_OK);
    photo_service_release(&job);
    photo_service_release(&load);
    _photo_run_pending_task();
    assert(_photo_snapshot().access_users == 0U);
    assert(photo_service_index(&job) == ESP_OK);
    sd_storage_service_usage_t usage = _photo_acquire_usage();
    assert(sd_storage_service_note_content_change(&usage) == ESP_OK);
    assert(sd_storage_service_usage_release(&usage) == ESP_OK);
    assert(_photo_finish_job(&job)->error == ESP_ERR_INVALID_STATE);
    photo_service_release(&job);
}

static void test_missing_dcim_via_job_and_corrupt_files(void)
{
    const char *root = NULL;
    _photo_mount_fresh(&root);
    photo_job_t *job = NULL;
    assert(photo_service_index(&job) == ESP_OK);
    const photo_result_t *result = _photo_finish_job(&job);
    assert(result->error == ESP_OK && result->count == 0U);
    photo_service_release(&job);

    char dcim[128], path[160];
    _photo_join_path(dcim, sizeof(dcim), root, "DCIM");
    _photo_make_subdir(dcim);
    _photo_join_path(path, sizeof(path), dcim, "bad.png");
    _photo_write_bytes(path, "not a png", 9U);
    _photo_join_path(path, sizeof(path), dcim, "bad.jpg");
    const uint8_t jpeg_head[] = {0xFFU, 0xD8U, 0xFFU, 0xE0U, 0x00U};
    _photo_write_bytes(path, jpeg_head, sizeof(jpeg_head));

    assert(photo_service_load(&job, "bad.png", photo_service_generation(),
                              photo_service_revision(), 100, 100) == ESP_OK);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_ERR_INVALID_RESPONSE);
    assert(strcmp(result->name, "bad.png") == 0);
    assert(result->pixels == NULL && result->width == 0U && result->height == 0U);
    photo_service_release(&job);

    assert(photo_service_load(&job, "bad.jpg", photo_service_generation(),
                              photo_service_revision(), 100, 100) == ESP_OK);
    result = _photo_finish_job(&job);
    assert(result->error == ESP_ERR_INVALID_RESPONSE);
    assert(strcmp(result->name, "bad.jpg") == 0);
    assert(result->pixels == NULL);
    photo_service_release(&job);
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
    uint8_t *data = NULL;
    size_t size = 0U;
    assert(photo_store_read(&usage, "zz_empty.png", &data, &size) == ESP_ERR_INVALID_SIZE);
    assert(data == NULL);
    assert(unlink(path) == 0);

    _photo_join_path(path, sizeof(path), dcim, "zz_big.png");
    int fd = open(path, O_CREAT | O_WRONLY, 0644);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)(4U * 1024U * 1024U + 1U)) == 0);
    assert(close(fd) == 0);
    assert(photo_store_read(&usage, "zz_big.png", &data, &size) == ESP_ERR_INVALID_SIZE);
    assert(data == NULL);
    assert(unlink(path) == 0);

    _photo_join_path(path, sizeof(path), dcim, "IMG00005.PNG");
    _photo_write_bytes(path, "KEEP5", 6U);
    _photo_join_path(path, sizeof(path), dcim, "IMG00006_0.TMP");
    _photo_write_bytes(path, "TMPKEEP", 8U);

    const uint32_t revision = sd_storage_service_content_revision();
    assert(photo_store_save(&usage, (const uint8_t *)"PNG6", 5U, name) == ESP_OK);
    assert(sd_storage_service_content_revision() == revision + 1U);
    assert(photo_store_read(&usage, name, &data, &size) == ESP_OK);
    assert(strcmp(name, "IMG00007.PNG") == 0);
    assert(size == 5U && memcmp(data, "PNG6", 5U) == 0);
    free(data);
    data = NULL;
    _photo_join_path(path, sizeof(path), dcim, "IMG00007_1.TMP");
    assert(access(path, F_OK) != 0);
    _photo_join_path(path, sizeof(path), dcim, "IMG00006_0.TMP");
    _photo_assert_file_bytes(path, "TMPKEEP", 8U);

    assert(photo_store_save(&usage, (const uint8_t *)"PNG7", 5U, name) == ESP_OK);
    assert(sd_storage_service_content_revision() == revision + 2U);
    _photo_join_path(path, sizeof(path), dcim, "IMG00005.PNG");
    _photo_assert_file_bytes(path, "KEEP5", 6U);

    _photo_join_path(path, sizeof(path), dcim, "IMG99999.PNG");
    _photo_write_bytes(path, "LAST", 5U);
    _photo_join_path(path, sizeof(path), dcim, "img00001.png");
    _photo_write_bytes(path, "FIRST", 6U);
    assert(photo_store_save(&usage, (const uint8_t *)"NEXT", 5U, name) == ESP_OK);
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
    photo_job_t *job = NULL;
    s_fail_sync = true;
    assert(photo_service_save(&job, pixels) == ESP_OK);
    assert(_photo_finish_job(&job)->error == ESP_ERR_INVALID_SIZE);
    photo_service_release(&job);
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
    assert(photo_codec_fit(encoded, size, 320, 480, &pixels, &width, &height) == ESP_OK);
    assert(width == 320U && height == 1U);
    assert(pixels[0] == 0x8000U && pixels[1] == 0U);
    free(pixels);

    assert(photo_codec_exact(encoded, size, 640, 2, &pixels, &width, &height) == ESP_OK);
    assert(width == 640U && height == 2U);
    assert(pixels[0] == 0x8000U && pixels[2] == 0U);
    free(pixels);

    image.width = 2049U;
    size = sizeof(encoded);
    assert(png_image_write_to_memory(&image, encoded, &size, 0, rgba, 0, NULL));
    assert(photo_codec_fit(encoded, size, 320, 480, &pixels, &width, &height) == ESP_ERR_INVALID_SIZE);
    assert(pixels == NULL && width == 0U && height == 0U);
}

static void test_rgb_png_half_filter(void)
{
    const uint8_t rgb[4U * 4U * 3U] =
    {
        255, 0, 31,    7, 255, 128,   0, 0, 0,       255, 255, 255,
        250, 3, 7,     8, 4, 255,     255, 0, 255,   0, 255, 0,
        16, 32, 64,    16, 32, 64,    255, 255, 255, 255, 255, 255,
        16, 32, 64,    16, 32, 64,    255, 255, 255, 255, 255, 255,
    };
    png_image image =
    {
        .version = PNG_IMAGE_VERSION,
        .format = PNG_FORMAT_RGB,
        .width = 4U,
        .height = 4U,
    };
    uint8_t encoded[2048];
    png_alloc_size_t size = sizeof(encoded);
    assert(png_image_write_to_memory(&image, encoded, &size, 0, rgb, 0, NULL));

    uint16_t *pixels = NULL;
    uint16_t width = 0U;
    uint16_t height = 0U;
    assert(photo_codec_fit(encoded, size, 2, 2, &pixels, &width, &height) == ESP_OK);
    assert(width == 2U && height == 2U);
    assert(pixels[0] == 0x7A0CU && pixels[1] == 0x7BEFU);
    assert(pixels[2] == 0x1108U && pixels[3] == 0xFFFFU);
    free(pixels);

    pixels = NULL;
    assert(photo_codec_fit(encoded, size, 1, 1, &pixels, &width, &height) == ESP_OK);
    assert(width == 1U && height == 1U && pixels[0] == 0xF803U);
    free(pixels);

    pixels = NULL;
    assert(photo_codec_fit(encoded, size, 4, 2, &pixels, &width, &height) == ESP_OK);
    assert(width == 2U && height == 2U);
    assert(pixels[0] == 0x7A0CU && pixels[1] == 0x7BEFU);
    assert(pixels[2] == 0x1108U && pixels[3] == 0xFFFFU);
    free(pixels);

    pixels = NULL;
    assert(photo_codec_fit(encoded, size, 3, 3, &pixels, &width, &height) == ESP_OK);
    assert(width == 3U && height == 3U);
    assert(pixels[0] == 0xF803U && pixels[1] == 0x07F0U && pixels[2] == 0x0000U);
    assert(pixels[3] == 0xF800U && pixels[4] == 0x083FU && pixels[5] == 0xF81FU);
    assert(pixels[6] == 0x1108U && pixels[7] == 0x1108U && pixels[8] == 0xFFFFU);
    free(pixels);
}

static void test_palette_png_exact(void)
{
    const uint8_t colormap[] =
    {
        255, 0, 0,   0, 255, 0,   0, 0, 255,   0, 0, 0,
    };
    const uint8_t indices[] = {0, 1, 2, 3, 0, 1};
    png_image image =
    {
        .version = PNG_IMAGE_VERSION,
        .format = PNG_FORMAT_RGB_COLORMAP,
        .colormap_entries = 4U,
        .width = 3U,
        .height = 2U,
    };
    uint8_t encoded[2048];
    png_alloc_size_t size = sizeof(encoded);
    assert(png_image_write_to_memory(&image, encoded, &size, 0, indices, 0, colormap));

    uint16_t *pixels = NULL;
    uint16_t width = 0U;
    uint16_t height = 0U;
    assert(photo_codec_exact(encoded, size, 3, 2, &pixels, &width, &height) == ESP_OK);
    assert(width == 3U && height == 2U);
    assert(pixels[0] == 0xF800U && pixels[1] == 0x07E0U && pixels[2] == 0x001FU);
    assert(pixels[3] == 0x0000U && pixels[4] == 0xF800U && pixels[5] == 0x07E0U);
    free(pixels);
}

static void test_interlaced_png_sampling(void)
{
    FILE *file = tmpfile();
    assert(file != NULL);
    png_structp writer = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    assert(writer != NULL);
    png_infop info = png_create_info_struct(writer);
    assert(info != NULL);
    png_init_io(writer, file);
    png_set_IHDR(writer, info, 31, 23, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_ADAM7,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    uint8_t data[23][31 * 3];
    png_bytep rows[23];
    for (unsigned y = 0; y < 23; ++y)
    {
        rows[y] = data[y];
        for (unsigned x = 0; x < 31; ++x)
        {
            rows[y][3 * x] = x * 8;
            rows[y][3 * x + 1] = y * 4;
            rows[y][3 * x + 2] = 255;
        }
    }
    png_set_rows(writer, info, rows);
    png_write_png(writer, info, PNG_TRANSFORM_IDENTITY, NULL);
    png_destroy_write_struct(&writer, &info);
    rewind(file);
    uint8_t bytes[4096];
    const size_t size = fread(bytes, 1U, sizeof(bytes), file);
    assert(feof(file) && size > 0U);
    assert(fclose(file) == 0);
    uint16_t *pixels = NULL;
    uint16_t width = 0, height = 0;
    assert(photo_codec_fit(bytes, size, 17, 17, &pixels, &width, &height) == ESP_OK);
    assert(width == 17 && height == 12);
    for (unsigned y = 0; y < height; ++y)
    {
        for (unsigned x = 0; x < width; ++x)
        {
            assert(pixels[y * width + x] ==
                   ((x * 31 / width) << 11 | (y * 23 / height) << 5 | 31U));
        }
    }
    free(pixels);
    pixels = NULL;
    assert(photo_codec_exact(bytes, size, 31, 23, &pixels, &width, &height) == ESP_OK);
    assert(width == 31 && height == 23);
    for (unsigned y = 0; y < height; ++y)
    {
        for (unsigned x = 0; x < width; ++x)
        {
            assert(pixels[y * width + x] == ((x << 11) | (y << 5) | 31U));
        }
    }
    free(pixels);
    pixels = NULL;
    assert(photo_codec_fit(bytes, size - 8U, 17, 17, &pixels, &width, &height) ==
           ESP_ERR_INVALID_RESPONSE);
    assert(pixels == NULL);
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
    assert(photo_codec_fit(bytes, size, 320, 480, &pixels, &width, &height) == ESP_OK);
    assert(pixels != NULL && width == 88U && height == 31U);
    free(pixels);
    assert(photo_codec_fit(bytes, size, 24, 24, &pixels, &width, &height) == ESP_OK);
    assert(pixels != NULL && width == 24U && height == 8U);
    free(pixels);
    assert(photo_codec_exact(bytes, size, 88, 31, &pixels, &width, &height) == ESP_OK);
    assert(pixels != NULL && width == 88U && height == 31U);
    free(pixels);
    assert(photo_codec_exact(bytes, size, 88, 32, &pixels, &width, &height) ==
           ESP_ERR_INVALID_SIZE);
    assert(pixels == NULL && width == 88U && height == 31U);
}

static void test_photo_codec_encode_rgb_png(void)
{
    const size_t count = (size_t)PHOTO_CAPTURE_WIDTH * PHOTO_CAPTURE_HEIGHT;
    uint16_t *pixels = malloc(count * sizeof(*pixels));
    uint8_t *data = NULL;
    size_t size = 0U;
    assert(pixels != NULL);

    for (size_t i = 0U; i < count; ++i)
    {
        uint32_t x = (uint32_t)i * 2654435761U;
        x ^= x >> 15U;
        pixels[i] = (uint16_t)(x & 0xFFFFU);
    }
    pixels[0] = 0x0000U;
    pixels[1] = 0xFFFFU;
    pixels[2] = 0xF800U;
    pixels[3] = 0x07E0U;
    pixels[4] = 0x001FU;
    pixels[count - 1U] = 0xF81FU;

    data = (uint8_t *)pixels;
    size = 123U;
    assert(photo_codec_encode(NULL, &data, &size) == ESP_ERR_INVALID_ARG);
    assert(data == NULL && size == 0U);
    assert(photo_codec_encode(pixels, NULL, &size) == ESP_ERR_INVALID_ARG);
    assert(photo_codec_encode(pixels, &data, NULL) == ESP_ERR_INVALID_ARG);
    assert(data == NULL);

    assert(photo_codec_encode(pixels, &data, &size) == ESP_OK);
    assert(data != NULL && size > 0U);

    png_image image =
    {
        .version = PNG_IMAGE_VERSION,
    };
    assert(png_image_begin_read_from_memory(&image, data, size) != 0);
    assert(image.width == PHOTO_CAPTURE_WIDTH && image.height == PHOTO_CAPTURE_HEIGHT);
    assert(image.format == PNG_FORMAT_RGB);
    uint8_t *rgb = malloc(PNG_IMAGE_SIZE(image));
    assert(rgb != NULL);
    assert(png_image_finish_read(&image, NULL, rgb, 0, NULL) != 0);
    for (size_t i = 0U; i < count; ++i)
    {
        const uint8_t r5 = (uint8_t)(pixels[i] >> 11U);
        const uint8_t g6 = (uint8_t)((pixels[i] >> 5U) & 0x3FU);
        const uint8_t b5 = (uint8_t)(pixels[i] & 0x1FU);
        assert(rgb[3U * i] == (uint8_t)((r5 << 3U) | (r5 >> 2U)));
        assert(rgb[3U * i + 1U] == (uint8_t)((g6 << 2U) | (g6 >> 4U)));
        assert(rgb[3U * i + 2U] == (uint8_t)((b5 << 3U) | (b5 >> 2U)));
    }

    png_image_free(&image);
    free(rgb);
    uint16_t *decoded = NULL;
    uint16_t width = 0U;
    uint16_t height = 0U;
    assert(photo_codec_exact(data, size, PHOTO_CAPTURE_WIDTH, PHOTO_CAPTURE_HEIGHT,
                             &decoded, &width, &height) == ESP_OK);
    assert(width == PHOTO_CAPTURE_WIDTH && height == PHOTO_CAPTURE_HEIGHT);
    assert(memcmp(decoded, pixels, count * sizeof(*pixels)) == 0);
    free(decoded);
    free(data);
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

    test_relative_path();
    test_no_card_and_arguments();
    test_save_roundtrip_and_inflight_lease();
    test_pending_release_and_unmount();
    test_launch_failure_rollback();
    test_store_order_filters_and_generation();
    test_large_index_and_stale_job();
    test_missing_dcim_via_job_and_corrupt_files();
    test_size_limits_and_save_collisions();
    test_failed_save_cleanup();
    test_png_fit_alpha_and_limit();
    test_rgb_png_half_filter();
    test_palette_png_exact();
    test_interlaced_png_sampling();
    test_jpeg_decode();
    test_photo_codec_encode_rgb_png();

    assert(sd_storage_service_deinit() == ESP_OK);
    for (size_t i = 0U; i < s_root_count; ++i)
    {
        _photo_remove_tree(s_roots[i]);
    }
    return 0;
}
