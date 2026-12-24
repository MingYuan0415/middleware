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

#define PHOTO_DIR_BYTES 80U
#define PHOTO_PATH_BYTES (PHOTO_DIR_BYTES + PHOTO_NAME_BYTES)
#define PHOTO_MAX_FILE_BYTES (4U * 1024U * 1024U)
#define PHOTO_RETRY_MAX 64U
#define PHOTO_CAPTURE_MAX 99999U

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

static bool _photo_entry_regular(const char *dir_path, const struct dirent *entry)
{
#ifdef ESP_PLATFORM
    (void)dir_path;
    return entry->d_type == DT_REG;
#else
    char path[PHOTO_PATH_BYTES];
    struct stat info;
    const int length = snprintf(path, sizeof(path), "%s/%s", dir_path, entry->d_name);
    return length >= 0 && (size_t)length < sizeof(path) &&
           lstat(path, &info) == 0 && S_ISREG(info.st_mode);
#endif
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
    return system_error == ENOSPC ? ESP_ERR_NO_MEM : ESP_FAIL;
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
    const int length = snprintf(dir_path, dir_bytes, "%s/DCIM",
                                snapshot.mount_path);
    if (length < 0 || (size_t)length >= dir_bytes)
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

esp_err_t photo_store_save(const sd_storage_service_usage_t *usage,
                           const uint8_t *data, size_t size)
{
    if (data == NULL || size == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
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
    int fd = -1;
    bool temp_created = false;
    unsigned int attempt = 0U;
    err = ESP_ERR_NO_MEM;
    for (unsigned int i = 0U; i < PHOTO_CAPTURE_MAX && attempt < PHOTO_RETRY_MAX; ++i)
    {
        const unsigned int candidate = (highest + i) % PHOTO_CAPTURE_MAX + 1U;
        if ((used[candidate / 8U] & (1U << (candidate % 8U))) != 0U)
        {
            continue;
        }
        char name[24];
        snprintf(name, sizeof(name), "IMG%05u.PNG", candidate);
        char tmp_name[24];
        snprintf(tmp_name, sizeof(tmp_name), "IMG%05u_%u.TMP",
                 candidate, attempt);
        ++attempt;
        if (!_photo_path(final_path, sizeof(final_path), dir_path, name) ||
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
        }
    }
    return err;
}

esp_err_t photo_store_read(const sd_storage_service_usage_t *usage,
                           const char *cursor, int direction,
                           char name[PHOTO_NAME_BYTES], uint32_t *count,
                           uint8_t **data, size_t *size)
{
    if (name == NULL || count == NULL || data == NULL || size == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    name[0] = '\0';
    *count = 0U;
    *data = NULL;
    *size = 0U;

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
        return saved == ENOENT || saved == ENOTDIR ?
               ESP_ERR_NOT_FOUND : _photo_errno_error(usage, saved);
    }

    char fallback[PHOTO_NAME_BYTES] = {0};
    char best[PHOTO_NAME_BYTES] = {0};
    uint32_t total = 0U;
    bool has_best = false;
    int scan_errno = 0;
    const bool has_cursor = cursor != NULL && cursor[0] != '\0';
    const bool higher_first = has_cursor && direction < 0;

    for (;;)
    {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == NULL)
        {
            scan_errno = errno;
            break;
        }
        if (!_photo_visible_image_name(entry->d_name) ||
                !_photo_entry_regular(dir_path, entry))
        {
            continue;
        }
        ++total;
        if (total == 1U ||
                (higher_first ? strcmp(entry->d_name, fallback) < 0 :
                 strcmp(entry->d_name, fallback) > 0))
        {
            _photo_copy_name(fallback, entry->d_name);
        }
        if (has_cursor)
        {
            const int cmp = strcmp(entry->d_name, cursor);
            if ((direction == 0 && cmp == 0) ||
                    (direction > 0 && cmp < 0 &&
                     (!has_best || strcmp(entry->d_name, best) > 0)) ||
                    (direction < 0 && cmp > 0 &&
                     (!has_best || strcmp(entry->d_name, best) < 0)))
            {
                _photo_copy_name(best, entry->d_name);
                has_best = true;
            }
        }
    }
    if (closedir(directory) != 0 && scan_errno == 0)
    {
        scan_errno = errno;
    }
    if (scan_errno != 0)
    {
        return _photo_errno_error(usage, scan_errno);
    }
    *count = total;
    if (total == 0U)
    {
        return ESP_ERR_NOT_FOUND;
    }

    _photo_copy_name(name, has_best ? best : fallback);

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
    uint8_t *buffer = NULL;
    size_t file_size = 0U;
    if (fd < 0)
    {
        return _photo_errno_error(usage, errno);
    }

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
    buffer = malloc(file_size);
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
