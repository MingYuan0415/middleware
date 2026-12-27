#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "device_link_file.h"
#include "device_stream.h"
#include "esp_heap_caps.h"
#include "file_service.h"
#include "host_freertos.h"
#include "sd_storage_service.h"

struct device_stream
{
    unsigned polls;
    bool slow;
    bool closed;
};

static device_stream_file_handler_t s_handler;
static const char *s_mode;
static sd_storage_service_usage_t s_usage;
static unsigned s_syncs;
static unsigned s_allocations;

static bool _peer_mode(const char *mode)
{
    return strcmp(mode, s_mode) == 0;
}

void *heap_caps_malloc(size_t size, uint32_t caps)
{
    assert(caps & MALLOC_CAP_SPIRAM);
    if (s_handler && _peer_mode("oom")) return NULL;
    void *pointer = malloc(size);
    if (pointer) ++s_allocations;
    return pointer;
}

void heap_caps_free(void *pointer)
{
    if (pointer) --s_allocations;
    free(pointer);
}

int __real_renameat2(int from, const char *source, int to, const char *destination, unsigned flags);

int __wrap_renameat2(int from, const char *source, int to, const char *destination, unsigned flags)
{
    if (_peer_mode("before_rename")) _exit(0);
    if (_peer_mode("race"))
    {
        int fd = open(destination, O_WRONLY | O_CREAT | O_EXCL, 0600);
        assert(fd >= 0 && write(fd, "late", 4) == 4 && close(fd) == 0);
        s_mode = "";
    }
    int status = __real_renameat2(from, source, to, destination, flags);
    if (!status && _peer_mode("reset")) _exit(0);
    return status;
}

int __real_fsync(int fd);

int __wrap_fsync(int fd)
{
    ++s_syncs;
    if (_peer_mode("pause"))
    {
        sd_storage_service_snapshot_t storage;
        assert(sd_storage_service_get_snapshot(&storage) == ESP_OK);
        assert(storage.access_users == 2 && file_service_is_busy());
    }
    if ((s_syncs == 1 && _peer_mode("data_sync_failure")) ||
            (s_syncs == 2 && _peer_mode("sync_failure")))
    {
        errno = ENOSPC;
        return -1;
    }
    int status = __real_fsync(fd);
    if (s_syncs == 1 && _peer_mode("stale_on_sync"))
    {
        assert(sd_storage_service_note_content_change(&s_usage) == ESP_OK);
    }
    return status;
}

esp_err_t device_stream_set_file_handler(device_stream_file_handler_t handler, void *ctx)
{
    assert(!ctx);
    s_handler = handler;
    return ESP_OK;
}

esp_err_t device_stream_read(device_stream_t *stream, void *buffer, size_t size,
                             size_t *count, uint32_t timeout)
{
    assert(file_service_is_busy());
    *count = 0;
    if (!timeout && !_peer_mode("buffered"))
    {
        ++stream->polls;
        if (_peer_mode("disconnect") && stream->polls == 2) return ESP_ERR_INVALID_STATE;
        if (stream->slow)
        {
            /* Each scan poll precedes a 4 KiB read taking one virtual second. */
            TickType_t now = xTaskGetTickCount() + pdMS_TO_TICKS(1000);
            host_task_set_tick_count_sequence(true, now, now);
        }
        return ESP_ERR_TIMEOUT;
    }
    assert(!stream->closed);
    *count = fread(buffer, 1, size > 37 ? 37 : size, stdin);
    if (!*count && _peer_mode("stale_on_close"))
    {
        assert(sd_storage_service_note_content_change(&s_usage) == ESP_OK);
    }
    return *count ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t device_stream_write(device_stream_t *stream, const void *buffer, size_t size,
                              uint32_t timeout)
{
    static const uint8_t heartbeat[11] = {9, 0, 7};
    const uint8_t *bytes = buffer;
    assert(!stream->closed && timeout && size >= 3);
    if (stream->slow && size == sizeof(heartbeat) && !memcmp(bytes, heartbeat, size))
    {
        assert(stream->polls && stream->polls % 15 == 0);
        if (_peer_mode("lost_heartbeat")) return ESP_ERR_TIMEOUT;
    }
    if (bytes[2] == 9)
    {
        uint32_t revision = sd_storage_service_content_revision();
        if (_peer_mode("published")) assert(revision == 6);
        if (_peer_mode("replay")) assert(revision == 5);
    }
    if (bytes[2] == 5 && _peer_mode("mutate"))
        assert(sd_storage_service_note_content_change(&s_usage) == ESP_OK);
    if (bytes[2] == 5 && _peer_mode("fault"))
    {
        assert(sd_storage_service_usage_report_fault(&s_usage, ESP_FAIL) == ESP_OK);
        assert(sd_storage_service_usage_report_fault(&s_usage, ESP_FAIL) == ESP_OK);
    }
    if (bytes[2] == 5 && _peer_mode("suspend"))
        assert(file_service_suspend(0) == ESP_ERR_TIMEOUT);
    if ((bytes[2] == 9 && _peer_mode("lost_complete")) ||
            (bytes[2] == 5 && _peer_mode("lost_ready"))) return ESP_ERR_TIMEOUT;
    assert(fwrite(buffer, 1, size, stdout) == size);
    assert(!fflush(stdout));
    return ESP_OK;
}

void device_stream_close(device_stream_t *stream)
{
    stream->closed = true;
}

static esp_err_t _peer_mount(void *ctx, const sd_storage_service_config_t *config,
                             sd_storage_service_mount_mode_t mode, void **handle)
{
    (void)config;
    (void)mode;
    if (_peer_mode("no_card"))
    {
        return ESP_ERR_NOT_FOUND;
    }
    *handle = ctx;
    return ESP_OK;
}

static esp_err_t _peer_unmount(void *ctx, void *handle)
{
    assert(ctx == handle);
    return ESP_OK;
}

static esp_err_t _peer_format(void *ctx, void *handle, const sd_storage_service_config_t *config)
{
    (void)ctx;
    (void)handle;
    (void)config;
    abort();
}

static esp_err_t _peer_space(void *ctx, void *handle, uint64_t *total, uint64_t *available)
{
    assert(ctx == handle);
    if (_peer_mode("unknown")) return ESP_FAIL;
    *total = UINT64_C(2) << 32;
    *available = _peer_mode("full") ? 0 : (UINT64_C(1) << 32) + 1;
    return ESP_OK;
}

static void _peer_prepare_storage(char *root)
{
    if (_peer_mode("before_mount"))
    {
        return;
    }
    const sd_storage_service_mount_ops_t ops =
    {
        .context = root,
        .mount = _peer_mount,
        .unmount = _peer_unmount,
        .format = _peer_format,
        .get_space = _peer_space,
    };
    const sd_storage_service_config_t config = {.mount_path = root, .max_files = 5};
    assert(sd_storage_service_register_mount_ops(&ops) == ESP_OK);
    if (_peer_mode("no_card"))
    {
        assert(sd_storage_service_init(&config) == ESP_ERR_NOT_FOUND);
        return;
    }
    /* Use the synthetic adapter's recovery transition to match the vector epoch. */
    assert(sd_storage_service_recover_and_mount(&config, 0) == ESP_OK);
    assert(sd_storage_service_usage_acquire(_peer_mode("recording") ?
                                            SD_STORAGE_SERVICE_USAGE_SESSION :
                                            SD_STORAGE_SERVICE_USAGE_ACCESS, &s_usage) == ESP_OK);
    for (unsigned i = 0; i < 5; ++i)
        assert(sd_storage_service_note_content_change(&s_usage) == ESP_OK);
    if (_peer_mode("remount"))
    {
        assert(sd_storage_service_usage_release(&s_usage) == ESP_OK);
        assert(sd_storage_service_unmount(s_usage.generation) == ESP_OK);
        assert(sd_storage_service_init(&config) == ESP_OK);
        sd_storage_service_snapshot_t storage;
        assert(sd_storage_service_get_snapshot(&storage) == ESP_OK);
        assert(storage.mounted && storage.generation != s_usage.generation && storage.revision == 5);
        s_usage.token = 0;
    }
}

static unsigned s_activity_changes;

static void _peer_activity(bool active)
{
    assert(active == (s_activity_changes == 0U));
    assert(file_service_is_busy() == active);
    ++s_activity_changes;
}

static esp_err_t _peer_wallpaper_info(device_link_wallpaper_info_t *info)
{
    info->width = 368;
    info->height = 448;
    info->active = true;
    strcpy(info->filename, "测.jpg");
    return ESP_OK;
}

static esp_err_t _peer_wallpaper_apply(const char *filename, uint32_t generation,
                                       uint32_t revision)
{
    assert(filename && !strchr(filename, '/'));
    if (filename[0])
    {
        assert(!strcmp(filename, "测.jpg"));
        assert(generation == 2 && revision >= 5);
    }
    else
    {
        assert(!generation && !revision);
    }
    if (_peer_mode("busy")) return ESP_ERR_INVALID_STATE;
    return ESP_OK;
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    s_mode = argv[2];
    const file_service_config_t files = {.mount_path = argv[1], .defer_mount = true};
    assert(file_service_init(&files) == ESP_OK);
    const device_link_file_config_t config =
    {
        .activity = _peer_activity,
        .wallpaper_info = _peer_wallpaper_info,
        .wallpaper_apply = _peer_wallpaper_apply,
    };
    assert(device_link_file_register(&config) == ESP_OK && s_handler);
    _peer_prepare_storage(argv[1]);
    if (_peer_mode("suspended")) assert(file_service_suspend(0) == ESP_OK);
    uint8_t binding[16] = {0};
    binding[0] = _peer_mode("other");
    device_stream_t stream = {.slow = _peer_mode("slow") || _peer_mode("lost_heartbeat")};
    if (stream.slow)
    {
        TickType_t start = UINT32_MAX - pdMS_TO_TICKS(8000);
        host_task_set_tick_count_sequence(true, start, start);
    }
    s_handler(&stream, binding, NULL);
    assert(s_activity_changes == (_peer_mode("suspended") ? 0U : 2U));
    host_task_set_tick_count_sequence(false, 0, 0);
    if (_peer_mode("lost_heartbeat")) assert(stream.closed && !s_syncs);
    if (_peer_mode("pause")) assert(stream.closed && s_syncs == 2);
    if (_peer_mode("stale_on_close")) assert(stream.closed && !s_syncs);
    if (_peer_mode("stale_on_sync")) assert(stream.closed && s_syncs == 1);
    assert(!file_service_is_busy());
    assert(file_service_suspend(0) == ESP_OK);
    assert(file_service_resume() == ESP_OK);
    if (s_usage.token)
    {
        assert(sd_storage_service_usage_release(&s_usage) == ESP_OK);
    }
    sd_storage_service_snapshot_t storage;
    assert(sd_storage_service_get_snapshot(&storage) == ESP_OK);
    assert(!storage.access_users && !storage.session_users && !storage.maintenance);
    assert(device_link_file_register(NULL) == ESP_OK && !s_handler);
    assert(file_service_deinit() == ESP_OK);
    assert(sd_storage_service_deinit() == ESP_OK);
    assert(!s_allocations);
    return 0;
}
