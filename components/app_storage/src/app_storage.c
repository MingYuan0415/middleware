#include "app_storage.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define APP_STORAGE_ROOT_MAX_BYTES       239U
#define APP_STORAGE_APP_ID_MAX_BYTES     16U
#define APP_STORAGE_KEY_MAX_BYTES        32U
#define APP_STORAGE_PAYLOAD_MAX_BYTES    16384U
#define APP_STORAGE_HEADER_BYTES         16U
#define APP_STORAGE_PATH_BYTES           304U
#define APP_STORAGE_ENVELOPE_VERSION     1U
#define APP_STORAGE_TMP_SUFFIX           ".tmp"
#define APP_STORAGE_TMP_SUFFIX_BYTES     4U
#define APP_STORAGE_MAGIC                "MTAPP1"
#define APP_STORAGE_MAGIC_BYTES          6U
#define APP_STORAGE_CRC_INIT             0xFFFFFFFFU
#define APP_STORAGE_CRC_FINAL_XOR        0xFFFFFFFFU
#define APP_STORAGE_CRC_POLYNOMIAL       0xEDB88320U
#define APP_STORAGE_DIRECTORY_MODE       0755
#define APP_STORAGE_FILE_MODE            0644

typedef struct app_storage_state
{
    SemaphoreHandle_t mutex;
    StaticSemaphore_t mutex_storage;
    char root[APP_STORAGE_ROOT_MAX_BYTES + 1U];
    size_t root_length;
    bool initialized;
} app_storage_state_t;

static app_storage_state_t s_storage;

static void _app_storage_lock(void)
{
    (void)xSemaphoreTakeRecursive(s_storage.mutex, portMAX_DELAY);
}

static void _app_storage_unlock(void)
{
    (void)xSemaphoreGiveRecursive(s_storage.mutex);
}

static esp_err_t _app_storage_errno_to_error(int error)
{
    switch (error)
    {
    case ENOENT:
    case ENOTDIR:
        return ESP_ERR_NOT_FOUND;
    case ENOMEM:
        return ESP_ERR_NO_MEM;
    case EINVAL:
        return ESP_ERR_INVALID_ARG;
    case ENAMETOOLONG:
        return ESP_ERR_INVALID_SIZE;
    default:
        return ESP_FAIL;
    }
}

static bool _app_storage_is_lower_alnum(char character)
{
    return (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9');
}

static bool _app_storage_valid_app_id(const char *app_id)
{
    if (app_id == NULL)
    {
        return false;
    }

    size_t length = 0U;
    while (app_id[length] != '\0')
    {
        if (length >= APP_STORAGE_APP_ID_MAX_BYTES)
        {
            return false;
        }
        const char character = app_id[length];
        if (!_app_storage_is_lower_alnum(character) && character != '_')
        {
            return false;
        }
        ++length;
    }
    return length > 0U;
}

static bool _app_storage_valid_key_span(const char *key, size_t length)
{
    if (length == 0U || length > APP_STORAGE_KEY_MAX_BYTES)
    {
        return false;
    }
    for (size_t index = 0U; index < length; ++index)
    {
        const char character = key[index];
        if (!_app_storage_is_lower_alnum(character) && character != '_' &&
                character != '-')
        {
            return false;
        }
    }
    return true;
}

static bool _app_storage_valid_key(const char *key)
{
    return key != NULL && _app_storage_valid_key_span(key, strlen(key));
}

static bool _app_storage_temp_name_to_key(const char *name, char *key)
{
    const size_t name_length = strlen(name);
    if (name_length <= APP_STORAGE_TMP_SUFFIX_BYTES ||
            name_length > APP_STORAGE_TMP_SUFFIX_BYTES +
            APP_STORAGE_KEY_MAX_BYTES)
    {
        return false;
    }

    const size_t key_length =
        name_length - APP_STORAGE_TMP_SUFFIX_BYTES;
    if (memcmp(name + key_length, APP_STORAGE_TMP_SUFFIX,
               APP_STORAGE_TMP_SUFFIX_BYTES) != 0 ||
            !_app_storage_valid_key_span(name, key_length))
    {
        return false;
    }
    memcpy(key, name, key_length);
    key[key_length] = '\0';
    return true;
}

static esp_err_t _app_storage_format_path(const char *app_id, const char *key,
        const char *suffix, char *path)
{
    int written;
    if (s_storage.root_length == 0U)
    {
        written = key == NULL ?
                  snprintf(path, APP_STORAGE_PATH_BYTES, "/%s", app_id) :
                  snprintf(path, APP_STORAGE_PATH_BYTES, "/%s/%s%s",
                           app_id, key, suffix);
    }
    else
    {
        written = key == NULL ?
                  snprintf(path, APP_STORAGE_PATH_BYTES, "%s/%s",
                           s_storage.root, app_id) :
                  snprintf(path, APP_STORAGE_PATH_BYTES, "%s/%s/%s%s",
                           s_storage.root, app_id, key, suffix);
    }
    if (written < 0 || (size_t)written >= APP_STORAGE_PATH_BYTES)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

static uint32_t _app_storage_crc32_update(uint32_t crc, const void *data, size_t length)
{
    const uint8_t *bytes = data;
    for (size_t index = 0U; index < length; ++index)
    {
        crc ^= bytes[index];
        for (unsigned bit = 0U; bit < 8U; ++bit)
        {
            const uint32_t mask = (crc & 1U) != 0U ?
                                  APP_STORAGE_CRC_POLYNOMIAL : 0U;
            crc = (crc >> 1) ^ mask;
        }
    }
    return crc;
}

static void _app_storage_put_le32(uint8_t *output, uint32_t value)
{
    output[0] = (uint8_t)(value & 0xFFU);
    output[1] = (uint8_t)((value >> 8) & 0xFFU);
    output[2] = (uint8_t)((value >> 16) & 0xFFU);
    output[3] = (uint8_t)((value >> 24) & 0xFFU);
}

static uint32_t _app_storage_get_le32(const uint8_t *input)
{
    return (uint32_t)input[0] |
           ((uint32_t)input[1] << 8) |
           ((uint32_t)input[2] << 16) |
           ((uint32_t)input[3] << 24);
}

static void _app_storage_encode_header(uint8_t header[APP_STORAGE_HEADER_BYTES],
                                       const void *data, size_t length)
{
    memcpy(header, APP_STORAGE_MAGIC, APP_STORAGE_MAGIC_BYTES);
    header[6] = APP_STORAGE_ENVELOPE_VERSION;
    header[7] = 0U;
    _app_storage_put_le32(&header[8], (uint32_t)length);

    uint32_t crc = APP_STORAGE_CRC_INIT;
    crc = _app_storage_crc32_update(crc, &header[6], 6U);
    if (length > 0U)
    {
        crc = _app_storage_crc32_update(crc, data, length);
    }
    crc ^= APP_STORAGE_CRC_FINAL_XOR;
    _app_storage_put_le32(&header[12], crc);
}

static esp_err_t _app_storage_parse_header(
    const uint8_t header[APP_STORAGE_HEADER_BYTES], size_t *payload_length)
{
    if (memcmp(header, APP_STORAGE_MAGIC, APP_STORAGE_MAGIC_BYTES) != 0 ||
            header[6] != APP_STORAGE_ENVELOPE_VERSION || header[7] != 0U)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const uint32_t length = _app_storage_get_le32(&header[8]);
    if (length > APP_STORAGE_PAYLOAD_MAX_BYTES)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }
    *payload_length = (size_t)length;
    return ESP_OK;
}

static esp_err_t _app_storage_write_all(int fd, const void *data, size_t length)
{
    const uint8_t *bytes = data;
    size_t written = 0U;
    while (written < length)
    {
        const ssize_t result =
            write(fd, bytes + written, length - written);
        if (result < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return _app_storage_errno_to_error(errno);
        }
        if (result == 0)
        {
            return ESP_FAIL;
        }
        written += (size_t)result;
    }
    return ESP_OK;
}

static esp_err_t _app_storage_sync_file(int fd)
{
    int result;
    do
    {
        result = fsync(fd);
    }
    while (result != 0 && errno == EINTR);
    return result == 0 ? ESP_OK : _app_storage_errno_to_error(errno);
}

static esp_err_t _app_storage_read_exact(int fd, void *data, size_t length)
{
    uint8_t *bytes = data;
    size_t received = 0U;
    while (received < length)
    {
        const ssize_t result =
            read(fd, bytes + received, length - received);
        if (result < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return _app_storage_errno_to_error(errno);
        }
        if (result == 0)
        {
            return ESP_ERR_INVALID_RESPONSE;
        }
        received += (size_t)result;
    }
    return ESP_OK;
}

static esp_err_t _app_storage_read_extra_byte(int fd, bool *has_extra)
{
    uint8_t byte;
    for (;;)
    {
        const ssize_t result = read(fd, &byte, 1U);
        if (result < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return _app_storage_errno_to_error(errno);
        }
        *has_extra = result > 0;
        return ESP_OK;
    }
}

static esp_err_t _app_storage_validate_envelope(int fd, size_t *payload_length)
{
    uint8_t header[APP_STORAGE_HEADER_BYTES];
    esp_err_t result = _app_storage_read_exact(fd, header, sizeof(header));
    if (result != ESP_OK)
    {
        return result;
    }

    size_t length = 0U;
    result = _app_storage_parse_header(header, &length);
    if (result != ESP_OK)
    {
        return result;
    }

    uint32_t crc = APP_STORAGE_CRC_INIT;
    crc = _app_storage_crc32_update(crc, &header[6], 6U);

    uint8_t chunk[256];
    size_t remaining = length;
    while (remaining > 0U)
    {
        const size_t step = remaining < sizeof(chunk) ?
                            remaining : sizeof(chunk);
        result = _app_storage_read_exact(fd, chunk, step);
        if (result != ESP_OK)
        {
            return result;
        }
        crc = _app_storage_crc32_update(crc, chunk, step);
        remaining -= step;
    }

    bool has_extra = false;
    result = _app_storage_read_extra_byte(fd, &has_extra);
    if (result != ESP_OK)
    {
        return result;
    }
    if (has_extra)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }

    crc ^= APP_STORAGE_CRC_FINAL_XOR;
    if (_app_storage_get_le32(&header[12]) != crc)
    {
        return ESP_ERR_INVALID_CRC;
    }
    if (payload_length != NULL)
    {
        *payload_length = length;
    }
    return ESP_OK;
}

static esp_err_t _app_storage_ensure_directory(const char *path)
{
    if (path == NULL || path[0] == '\0')
    {
        return ESP_OK;
    }
    const size_t length = strlen(path);
    if (length >= APP_STORAGE_PATH_BYTES)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    char current[APP_STORAGE_PATH_BYTES];
    memcpy(current, path, length + 1U);
    for (size_t index = 1U; index <= length; ++index)
    {
        if (index < length && current[index] != '/')
        {
            continue;
        }
        if (current[index - 1U] == '/')
        {
            continue;
        }
        const char saved = current[index];
        current[index] = '\0';
        if (mkdir(current, APP_STORAGE_DIRECTORY_MODE) != 0 && errno != EEXIST)
        {
            return _app_storage_errno_to_error(errno);
        }
        current[index] = saved;
    }
    return ESP_OK;
}

static esp_err_t _app_storage_recover_temp_file(const char *temp_path,
        const char *final_path)
{
    int fd = open(temp_path, O_RDONLY);
    if (fd < 0)
    {
        return errno == ENOENT ? ESP_OK : _app_storage_errno_to_error(errno);
    }

    esp_err_t result = _app_storage_validate_envelope(fd, NULL);
    if (result == ESP_OK)
    {
        const int close_result = close(fd);
        const int close_errno = errno;
        if (close_result != 0)
        {
            result = _app_storage_errno_to_error(close_errno);
        }
    }
    else
    {
        (void)close(fd);
    }

    if (result == ESP_OK)
    {
        if (rename(temp_path, final_path) != 0)
        {
            return _app_storage_errno_to_error(errno);
        }
        return ESP_OK;
    }

    if (result != ESP_ERR_INVALID_RESPONSE &&
            result != ESP_ERR_INVALID_CRC)
    {
        return result;
    }
    if (unlink(temp_path) != 0 && errno != ENOENT)
    {
        return _app_storage_errno_to_error(errno);
    }
    return ESP_OK;
}

static esp_err_t _app_storage_write_envelope(const char *final_path,
        const char *temp_path,
        const void *data, size_t length)
{
    esp_err_t result = ESP_OK;
    int fd = -1;
    bool temporary_created = false;

    fd = open(temp_path, O_CREAT | O_TRUNC | O_WRONLY,
              APP_STORAGE_FILE_MODE);
    if (fd < 0)
    {
        result = _app_storage_errno_to_error(errno);
        goto exit;
    }
    temporary_created = true;

    uint8_t header[APP_STORAGE_HEADER_BYTES];
    _app_storage_encode_header(header, data, length);
    result = _app_storage_write_all(fd, header, sizeof(header));
    if (result != ESP_OK)
    {
        goto exit;
    }
    if (length > 0U)
    {
        result = _app_storage_write_all(fd, data, length);
        if (result != ESP_OK)
        {
            goto exit;
        }
    }

    result = _app_storage_sync_file(fd);
    if (result != ESP_OK)
    {
        goto exit;
    }

    const int close_result = close(fd);
    const int close_errno = errno;
    fd = -1;
    if (close_result != 0)
    {
        result = _app_storage_errno_to_error(close_errno);
        goto exit;
    }

    if (rename(temp_path, final_path) != 0)
    {
        result = _app_storage_errno_to_error(errno);
        goto exit;
    }

exit:
    if (fd >= 0)
    {
        (void)close(fd);
    }
    if (result != ESP_OK && temporary_created)
    {
        (void)unlink(temp_path);
    }
    return result;
}

static esp_err_t _app_storage_recover_directory_temps(DIR *directory,
        const char *app_id)
{
    for (;;)
    {
        errno = 0;
        const struct dirent *entry = readdir(directory);
        if (entry == NULL)
        {
            return errno == 0 ? ESP_OK : _app_storage_errno_to_error(errno);
        }

        char key[APP_STORAGE_KEY_MAX_BYTES + 1U];
        if (!_app_storage_temp_name_to_key(entry->d_name, key))
        {
            continue;
        }

        char temp_path[APP_STORAGE_PATH_BYTES];
        char final_path[APP_STORAGE_PATH_BYTES];
        esp_err_t result = _app_storage_format_path(app_id, key,
            APP_STORAGE_TMP_SUFFIX, temp_path);
        if (result != ESP_OK)
        {
            return result;
        }
        result = _app_storage_format_path(app_id, key, "", final_path);
        if (result != ESP_OK)
        {
            return result;
        }
        result = _app_storage_recover_temp_file(temp_path, final_path);
        if (result != ESP_OK)
        {
            return result;
        }
    }
}

esp_err_t app_storage_init(const char *root_directory)
{
    if (s_storage.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (root_directory == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    const size_t supplied_length = strlen(root_directory);
    if (supplied_length == 0U ||
            supplied_length > APP_STORAGE_ROOT_MAX_BYTES)
    {
        return ESP_ERR_INVALID_ARG;
    }

    size_t root_length = supplied_length;
    while (root_length > 0U && root_directory[root_length - 1U] == '/')
    {
        --root_length;
    }

    if (s_storage.mutex == NULL)
    {
        s_storage.mutex = xSemaphoreCreateRecursiveMutexStatic(
                              &s_storage.mutex_storage);
        if (s_storage.mutex == NULL)
        {
            return ESP_ERR_NO_MEM;
        }
    }

    memset(s_storage.root, 0, sizeof(s_storage.root));
    memcpy(s_storage.root, root_directory, root_length);
    s_storage.root_length = root_length;
    s_storage.initialized = true;
    return ESP_OK;
}

esp_err_t app_storage_deinit(void)
{
    if (!s_storage.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }

    _app_storage_lock();
    if (!s_storage.initialized)
    {
        _app_storage_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_storage.initialized = false;
    memset(s_storage.root, 0, sizeof(s_storage.root));
    s_storage.root_length = 0U;
    _app_storage_unlock();
    return ESP_OK;
}

esp_err_t app_storage_write(const char *app_id, const char *key,
                            const void *data, size_t length)
{
    if (!s_storage.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!_app_storage_valid_app_id(app_id) || !_app_storage_valid_key(key))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (length > APP_STORAGE_PAYLOAD_MAX_BYTES)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (data == NULL && length != 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = ESP_OK;
    char directory_path[APP_STORAGE_PATH_BYTES];
    char final_path[APP_STORAGE_PATH_BYTES];
    char temp_path[APP_STORAGE_PATH_BYTES];

    _app_storage_lock();
    if (!s_storage.initialized)
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    result = _app_storage_ensure_directory(s_storage.root);
    if (result != ESP_OK)
    {
        goto exit;
    }
    result = _app_storage_format_path(app_id, NULL, "", directory_path);
    if (result != ESP_OK)
    {
        goto exit;
    }
    result = _app_storage_ensure_directory(directory_path);
    if (result != ESP_OK)
    {
        goto exit;
    }
    result = _app_storage_format_path(app_id, key, "", final_path);
    if (result != ESP_OK)
    {
        goto exit;
    }
    result = _app_storage_format_path(app_id, key, APP_STORAGE_TMP_SUFFIX, temp_path);
    if (result != ESP_OK)
    {
        goto exit;
    }
    result = _app_storage_write_envelope(final_path, temp_path, data, length);

exit:
    _app_storage_unlock();
    return result;
}

esp_err_t app_storage_read(const char *app_id, const char *key,
                           void *data, size_t capacity, size_t *length)
{
    if (!s_storage.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (length == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *length = 0U;
    if (!_app_storage_valid_app_id(app_id) || !_app_storage_valid_key(key))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (data == NULL && capacity != 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = ESP_OK;
    int fd = -1;
    char final_path[APP_STORAGE_PATH_BYTES];
    char temp_path[APP_STORAGE_PATH_BYTES];

    _app_storage_lock();
    if (!s_storage.initialized)
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    result = _app_storage_format_path(app_id, key, "", final_path);
    if (result != ESP_OK)
    {
        goto exit;
    }
    result = _app_storage_format_path(app_id, key, APP_STORAGE_TMP_SUFFIX, temp_path);
    if (result != ESP_OK)
    {
        goto exit;
    }
    result = _app_storage_recover_temp_file(temp_path, final_path);
    if (result != ESP_OK)
    {
        goto exit;
    }

    fd = open(final_path, O_RDONLY);
    if (fd < 0)
    {
        result = errno == ENOENT ? ESP_ERR_NOT_FOUND :
                 _app_storage_errno_to_error(errno);
        goto exit;
    }

    size_t payload_length = 0U;
    result = _app_storage_validate_envelope(fd, &payload_length);
    if (result != ESP_OK)
    {
        goto exit;
    }
    *length = payload_length;

    if (data == NULL && capacity == 0U)
    {
        result = ESP_OK;
        goto exit;
    }
    if (capacity < payload_length)
    {
        result = ESP_ERR_INVALID_SIZE;
        goto exit;
    }
    if (payload_length > 0U)
    {
        errno = 0;
        const off_t offset =
            lseek(fd, (off_t)APP_STORAGE_HEADER_BYTES, SEEK_SET);
        if (offset != (off_t)APP_STORAGE_HEADER_BYTES)
        {
            result = errno != 0 ? _app_storage_errno_to_error(errno) : ESP_FAIL;
            goto exit;
        }
        result = _app_storage_read_exact(fd, data, payload_length);
        if (result != ESP_OK)
        {
            goto exit;
        }
    }
    result = ESP_OK;

exit:
    if (fd >= 0)
    {
        (void)close(fd);
    }
    _app_storage_unlock();
    return result;
}

esp_err_t app_storage_remove(const char *app_id, const char *key)
{
    if (!s_storage.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!_app_storage_valid_app_id(app_id) || !_app_storage_valid_key(key))
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = ESP_OK;
    bool removed_temp = false;
    char final_path[APP_STORAGE_PATH_BYTES];
    char temp_path[APP_STORAGE_PATH_BYTES];

    _app_storage_lock();
    if (!s_storage.initialized)
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    result = _app_storage_format_path(app_id, key, "", final_path);
    if (result != ESP_OK)
    {
        goto exit;
    }
    result = _app_storage_format_path(app_id, key, APP_STORAGE_TMP_SUFFIX, temp_path);
    if (result != ESP_OK)
    {
        goto exit;
    }

    if (unlink(temp_path) == 0)
    {
        removed_temp = true;
    }
    else if (errno != ENOENT)
    {
        result = _app_storage_errno_to_error(errno);
        goto exit;
    }

    if (unlink(final_path) == 0)
    {
        result = ESP_OK;
        goto exit;
    }
    if (errno == ENOENT)
    {
        result = removed_temp ? ESP_OK : ESP_ERR_NOT_FOUND;
        goto exit;
    }
    result = _app_storage_errno_to_error(errno);

exit:
    _app_storage_unlock();
    return result;
}

esp_err_t app_storage_list(const char *app_id,
                           app_storage_visit_fn_t visit, void *context)
{
    if (!s_storage.initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!_app_storage_valid_app_id(app_id) || visit == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = ESP_OK;
    char directory_path[APP_STORAGE_PATH_BYTES];
    DIR *directory = NULL;

    _app_storage_lock();
    if (!s_storage.initialized)
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    result = _app_storage_format_path(app_id, NULL, "", directory_path);
    if (result != ESP_OK)
    {
        goto exit;
    }
    directory = opendir(directory_path);
    if (directory == NULL)
    {
        if (errno == ENOENT)
        {
            result = ESP_OK;
        }
        else
        {
            result = _app_storage_errno_to_error(errno);
        }
        goto exit;
    }

    result = _app_storage_recover_directory_temps(directory, app_id);
    if (result != ESP_OK)
    {
        goto exit;
    }

    rewinddir(directory);
    for (;;)
    {
        errno = 0;
        const struct dirent *entry = readdir(directory);
        if (entry == NULL)
        {
            result = errno == 0 ? ESP_OK : _app_storage_errno_to_error(errno);
            goto exit;
        }
        if (!_app_storage_valid_key_span(entry->d_name, strlen(entry->d_name)))
        {
            continue;
        }
        if (!visit(entry->d_name, context))
        {
            result = ESP_OK;
            goto exit;
        }
    }

exit:
    if (directory != NULL)
    {
        (void)closedir(directory);
    }
    _app_storage_unlock();
    return result;
}
