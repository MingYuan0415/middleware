#ifndef _POSIX_C_SOURCE
    #define _POSIX_C_SOURCE 200809L
#endif

#include "photo_store.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef ESP_PLATFORM
    #include "esp_heap_caps.h"
#endif

#define PHOTO_DIR_BYTES 80U
#define PHOTO_PATH_BYTES (PHOTO_DIR_BYTES + PHOTO_NAME_BYTES + 1U)
#define PHOTO_MAX_FILE_BYTES (4U * 1024U * 1024U)
#define PHOTO_RETRY_MAX 64U
#define PHOTO_CAPTURE_MAX 99999U
#define PHOTO_INDEX_BATCH 16U

static bool _photo_image_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot != NULL && dot != name &&
           (strcasecmp(dot + 1, "jpg") == 0 ||
            strcasecmp(dot + 1, "jpeg") == 0 ||
            strcasecmp(dot + 1, "png") == 0);
}

static bool _photo_visible_image_name(const char *name)
{
    return name[0] != '\0' && name[0] != '.' && strpbrk(name, "/\\") == NULL &&
           strlen(name) < PHOTO_NAME_BYTES && _photo_image_extension(name);
}

static void *_photo_alloc(size_t bytes)
{
#ifdef ESP_PLATFORM
    void *ptr = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr == NULL)
    {
        ptr = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
    }
    return ptr;
#else
    return malloc(bytes);
#endif
}

static char *_photo_strdup(const char *text)
{
    const size_t bytes = strlen(text) + 1U;
    char *copy = _photo_alloc(bytes);
    if (copy != NULL)
    {
        memcpy(copy, text, bytes);
    }
    return copy;
}

static photo_entry_t *_photo_entries_resize(photo_entry_t *old,
        uint32_t old_count, uint32_t new_capacity)
{
    photo_entry_t *grown = _photo_alloc((size_t)new_capacity * sizeof(*grown));
    if (grown == NULL)
    {
        return NULL;
    }
    if (old_count > 0U)
    {
        memcpy(grown, old, (size_t)old_count * sizeof(*grown));
    }
    free(old);
    return grown;
}

static int _photo_entry_compare(const void *left, const void *right)
{
    const photo_entry_t *a = (const photo_entry_t *)left;
    const photo_entry_t *b = (const photo_entry_t *)right;
    if (a->modified > b->modified)
    {
        return -1;
    }
    if (a->modified < b->modified)
    {
        return 1;
    }
    return strcmp(b->name, a->name);
}

static bool _photo_capture_number(const char *name, unsigned int *number)
{
    if (strlen(name) != 12U || strncasecmp(name, "IMG", 3U) != 0 ||
            strcasecmp(name + 8U, ".PNG") != 0)
    {
        return false;
    }
    unsigned int value = 0U;
    for (unsigned int i = 3U; i < 8U; ++i)
    {
        if (name[i] < '0' || name[i] > '9')
        {
            return false;
        }
        value = value * 10U + (unsigned int)(name[i] - '0');
    }
    *number = value;
    return true;
}

static esp_err_t _photo_errno_error(
    const sd_storage_service_usage_t *usage, int system_error)
{
    if (system_error == EIO || system_error == ENODEV)
    {
        (void)sd_storage_service_usage_report_fault(usage, ESP_FAIL);
    }
    return system_error == ENOSPC ? ESP_ERR_INVALID_SIZE : ESP_FAIL;
}

static bool _photo_path(char *out, size_t bytes, const char *dir,
                        const char *name)
{
    const int length = snprintf(out, bytes, "%s/%s", dir, name);
    return length >= 0 && (size_t)length < bytes;
}

static void _photo_copy_name(char *dst, const char *src)
{
    memcpy(dst, src, strlen(src) + 1U);
}

static esp_err_t _photo_check_mount(const sd_storage_service_usage_t *usage,
                                    char *dir_path, size_t dir_bytes)
{
    if (usage == NULL || usage->token == 0U || dir_path == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    sd_storage_service_snapshot_t snapshot = {0};
    const esp_err_t err = sd_storage_service_get_snapshot(&snapshot);
    if (err != ESP_OK || !snapshot.mounted || snapshot.mount_path == NULL ||
            snapshot.generation != usage->generation)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!_photo_path(dir_path, dir_bytes, snapshot.mount_path, PHOTO_DIRECTORY))
    {
        return ESP_ERR_INVALID_SIZE;
    }
#ifndef ESP_PLATFORM
    struct stat info;
    if (lstat(dir_path, &info) == 0)
    {
        if (S_ISLNK(info.st_mode))
        {
            return ESP_FAIL;
        }
    }
    else if (errno != ENOENT)
    {
        return _photo_errno_error(usage, errno);
    }
#endif
    return ESP_OK;
}

static int _photo_entry_stat(const char *dir_path, const struct dirent *entry,
                             struct stat *info)
{
#ifdef ESP_PLATFORM
    if (entry->d_type != DT_REG)
    {
        return 1;
    }
#endif
    char path[PHOTO_PATH_BYTES];
    if (!_photo_path(path, sizeof(path), dir_path, entry->d_name))
    {
        errno = ENAMETOOLONG;
        return -1;
    }
#ifdef ESP_PLATFORM
    if (stat(path, info) != 0)
#else
    if (lstat(path, info) != 0)
#endif
    {
        return errno == ENOENT ? 1 : -1;
    }
    return S_ISREG(info->st_mode) ? 0 : 1;
}

esp_err_t photo_service_relative_path(const char *name, char *path,
                                      size_t capacity)
{
    if (path == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (capacity == 0U)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (name == NULL || !_photo_visible_image_name(name))
    {
        path[0] = '\0';
        return ESP_ERR_INVALID_ARG;
    }
    if (!_photo_path(path, capacity, PHOTO_DIRECTORY, name))
    {
        path[0] = '\0';
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

esp_err_t photo_store_save(const sd_storage_service_usage_t *usage,
                           const uint8_t *data, size_t size,
                           char name[PHOTO_NAME_BYTES])
{
    if (data == NULL || size == 0U || name == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    name[0] = '\0';
    char dir_path[PHOTO_DIR_BYTES];
    esp_err_t err = _photo_check_mount(usage, dir_path, sizeof(dir_path));
    if (err != ESP_OK)
    {
        return err;
    }
    if (mkdir(dir_path, 0755) != 0 && errno != EEXIST)
    {
        return _photo_errno_error(usage, errno);
    }
    DIR *directory = opendir(dir_path);
    if (directory == NULL)
    {
        return _photo_errno_error(usage, errno);
    }
    /* One bit per number lets us wrap past IMG99999 without repeated FAT scans. */
    uint8_t *used = calloc(PHOTO_CAPTURE_MAX / 8U + 1U, 1U);
    if (used == NULL)
    {
        (void)closedir(directory);
        return ESP_ERR_NO_MEM;
    }
    unsigned int highest = 0U;
    int scan_errno = 0;
    for (;;)
    {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == NULL)
        {
            scan_errno = errno;
            break;
        }
        unsigned int number = 0U;
        if (_photo_capture_number(entry->d_name, &number))
        {
            used[number / 8U] |= 1U << (number % 8U);
            if (number > highest)
            {
                highest = number;
            }
        }
    }
    if (closedir(directory) != 0 && scan_errno == 0)
    {
        scan_errno = errno;
    }
    if (scan_errno != 0)
    {
        free(used);
        return _photo_errno_error(usage, scan_errno);
    }

    char final_path[PHOTO_PATH_BYTES] = {0};
    char tmp_path[PHOTO_PATH_BYTES] = {0};
    char published_name[24] = {0};
    int fd = -1;
    bool temp_created = false;
    unsigned int attempt = 0U;
    err = ESP_ERR_INVALID_SIZE;
    for (unsigned int i = 0U; i < PHOTO_CAPTURE_MAX && attempt < PHOTO_RETRY_MAX; ++i)
    {
        const unsigned int candidate = (highest + i) % PHOTO_CAPTURE_MAX + 1U;
        if ((used[candidate / 8U] & (1U << (candidate % 8U))) != 0U)
        {
            continue;
        }
        snprintf(published_name, sizeof(published_name), "IMG%05u.PNG",
                 candidate);
        char tmp_name[24];
        snprintf(tmp_name, sizeof(tmp_name), "IMG%05u_%u.TMP",
                 candidate, attempt);
        ++attempt;
        if (!_photo_path(final_path, sizeof(final_path), dir_path,
                         published_name) ||
                !_photo_path(tmp_path, sizeof(tmp_path), dir_path, tmp_name))
        {
            err = ESP_ERR_INVALID_SIZE;
            goto exit;
        }

        fd = open(tmp_path, O_CREAT | O_EXCL | O_WRONLY, 0666);
        if (fd < 0)
        {
            if (errno == EEXIST)
            {
                continue;
            }
            err = _photo_errno_error(usage, errno);
            goto exit;
        }
        temp_created = true;

        size_t written_total = 0U;
        while (written_total < size)
        {
            const ssize_t written = write(fd, data + written_total,
                                          size - written_total);
            if (written < 0 && errno == EINTR)
            {
                continue;
            }
            if (written <= 0)
            {
                err = written == 0 ? ESP_FAIL : _photo_errno_error(usage, errno);
                goto exit;
            }
            written_total += (size_t)written;
        }
        if (fsync(fd) != 0)
        {
            err = _photo_errno_error(usage, errno);
            goto exit;
        }
        const int close_status = close(fd);
        fd = -1;
        if (close_status != 0)
        {
            err = _photo_errno_error(usage, errno);
            goto exit;
        }

#ifdef ESP_PLATFORM
        /* FatFS f_rename fails with FR_EXIST when the destination already exists. */
        if (rename(tmp_path, final_path) != 0)
#else
        /* POSIX rename replaces an existing file. Publish with no replacement. */
        if (link(tmp_path, final_path) != 0)
#endif
        {
            if (errno == EEXIST && unlink(tmp_path) == 0)
            {
                temp_created = false;
                continue;
            }
            err = _photo_errno_error(usage, errno);
            goto exit;
        }
#ifdef ESP_PLATFORM
        temp_created = false;
#endif
        err = ESP_OK;
        break;
    }

exit:
    free(used);
    if (fd >= 0)
    {
        (void)close(fd);
    }
    if (temp_created)
    {
        (void)unlink(tmp_path);
    }
    if (err == ESP_OK)
    {
        err = sd_storage_service_note_content_change(usage);
        if (err == ESP_OK)
        {
            (void)sd_storage_service_usage_report_success(usage);
            _photo_copy_name(name, published_name);
        }
    }
    return err;
}

esp_err_t photo_store_index(const sd_storage_service_usage_t *usage,
                            photo_entry_t **entries, uint32_t *count)
{
    if (entries == NULL || count == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *entries = NULL;
    *count = 0U;

    char dir_path[PHOTO_DIR_BYTES];
    esp_err_t err = _photo_check_mount(usage, dir_path, sizeof(dir_path));
    if (err != ESP_OK)
    {
        return err;
    }
    DIR *directory = opendir(dir_path);
    if (directory == NULL)
    {
        const int saved = errno;
        if (saved == ENOENT || saved == ENOTDIR)
        {
            return ESP_OK;
        }
        return _photo_errno_error(usage, saved);
    }

    photo_entry_t *items = NULL;
    uint32_t capacity = 0U;
    uint32_t total = 0U;
    err = ESP_OK;
    for (;;)
    {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == NULL)
        {
            if (errno != 0)
            {
                err = _photo_errno_error(usage, errno);
            }
            break;
        }
        if (!_photo_visible_image_name(entry->d_name))
        {
            continue;
        }
        struct stat info;
        const int status = _photo_entry_stat(dir_path, entry, &info);
        if (status > 0)
        {
            continue;
        }
        if (status < 0)
        {
            err = _photo_errno_error(usage, errno);
            break;
        }
        if (total == capacity)
        {
            const size_t next = capacity == 0U ? PHOTO_INDEX_BATCH : (size_t)capacity * 2U;
            if (next <= capacity || next > UINT32_MAX / sizeof(photo_entry_t))
            {
                err = ESP_ERR_NO_MEM;
                break;
            }
            photo_entry_t *grown = _photo_entries_resize(items, total, next);
            if (grown == NULL)
            {
                err = ESP_ERR_NO_MEM;
                break;
            }
            items = grown;
            capacity = next;
        }
        char *copy = _photo_strdup(entry->d_name);
        if (copy == NULL)
        {
            err = ESP_ERR_NO_MEM;
            break;
        }
        items[total].name = copy;
        items[total].modified = (int64_t)info.st_mtime;
        ++total;
    }
    if (closedir(directory) != 0 && err == ESP_OK)
    {
        err = _photo_errno_error(usage, errno);
    }
    if (err != ESP_OK)
    {
        goto exit;
    }
    if (total > 1U)
    {
        qsort(items, total, sizeof(*items), _photo_entry_compare);
    }
    (void)sd_storage_service_usage_report_success(usage);
    *entries = items;
    *count = total;
    items = NULL;

exit:
    if (items != NULL)
    {
        photo_store_free(items, total);
    }
    return err;
}

esp_err_t photo_store_read(const sd_storage_service_usage_t *usage,
                           const char *name, uint8_t **data, size_t *size)
{
    if (name == NULL || data == NULL || size == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *data = NULL;
    *size = 0U;
    if (!_photo_visible_image_name(name))
    {
        return ESP_ERR_INVALID_ARG;
    }

    char dir_path[PHOTO_DIR_BYTES];
    esp_err_t err = _photo_check_mount(usage, dir_path, sizeof(dir_path));
    if (err != ESP_OK)
    {
        return err;
    }
    char full_path[PHOTO_PATH_BYTES];
    if (!_photo_path(full_path, sizeof(full_path), dir_path, name))
    {
        return ESP_ERR_INVALID_SIZE;
    }
#ifdef O_NOFOLLOW
    int fd = open(full_path, O_RDONLY | O_NOFOLLOW);
#else
    int fd = open(full_path, O_RDONLY);
#endif
    if (fd < 0)
    {
        const int saved = errno;
        if (saved == ENOENT || saved == ENOTDIR)
        {
            return ESP_ERR_NOT_FOUND;
        }
        return _photo_errno_error(usage, saved);
    }

    uint8_t *buffer = NULL;
    size_t file_size = 0U;
    struct stat info;
    if (fstat(fd, &info) != 0)
    {
        err = _photo_errno_error(usage, errno);
        goto exit;
    }
    if (!S_ISREG(info.st_mode))
    {
        err = ESP_FAIL;
        goto exit;
    }
    if (info.st_size <= 0 || (uint64_t)info.st_size > PHOTO_MAX_FILE_BYTES)
    {
        err = ESP_ERR_INVALID_SIZE;
        goto exit;
    }
    file_size = (size_t)info.st_size;
    buffer = _photo_alloc(file_size);
    if (buffer == NULL)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }

    size_t read_total = 0U;
    while (read_total < file_size)
    {
        const ssize_t got = read(fd, buffer + read_total, file_size - read_total);
        if (got < 0 && errno == EINTR)
        {
            continue;
        }
        if (got <= 0)
        {
            err = got == 0 ? ESP_FAIL : _photo_errno_error(usage, errno);
            goto exit;
        }
        read_total += (size_t)got;
    }
    err = ESP_OK;

exit:
    if (close(fd) != 0 && err == ESP_OK)
    {
        err = _photo_errno_error(usage, errno);
    }
    if (err != ESP_OK)
    {
        free(buffer);
        return err;
    }
    *data = buffer;
    *size = file_size;
    (void)sd_storage_service_usage_report_success(usage);
    return ESP_OK;
}

void photo_store_free(const photo_entry_t *entries, uint32_t count)
{
    if (entries == NULL)
    {
        return;
    }
    for (uint32_t i = 0U; i < count; ++i)
    {
        free((void *)entries[i].name);
    }
    free((void *)entries);
}
