#include "app_storage.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TEST_APP "notes"
#define TEST_PAYLOAD_MAX 16384U
#define TEST_MAX_KEYS 32U

typedef enum write_mode
{
    WRITE_MODE_NORMAL = 0,
    WRITE_MODE_SHORT,
    WRITE_MODE_EINTR_ONCE,
    WRITE_MODE_FAIL_PARTIAL,
} write_mode_t;

typedef enum fsync_mode
{
    FSYNC_MODE_NORMAL = 0,
    FSYNC_MODE_EINTR_ONCE,
    FSYNC_MODE_FAIL,
} fsync_mode_t;

typedef struct test_root
{
    char outer[128];
    char root[160];
} test_root_t;

typedef struct list_context
{
    char keys[TEST_MAX_KEYS][33];
    size_t count;
    size_t stop_at;
} list_context_t;

static write_mode_t s_write_mode = WRITE_MODE_NORMAL;
static size_t s_write_budget;
static fsync_mode_t s_fsync_mode = FSYNC_MODE_NORMAL;
static bool s_close_fail;
static bool s_rename_fail;
static bool s_open_fail_eacces;

int __real_open(const char *pathname, int flags, ...);
ssize_t __real_write(int fd, const void *buffer, size_t count);
int __real_fsync(int fd);
int __real_close(int fd);
int __real_rename(const char *old_path, const char *new_path);

int __wrap_open(const char *pathname, int flags, ...)
{
    if (s_open_fail_eacces)
    {
        s_open_fail_eacces = false;
        errno = EACCES;
        return -1;
    }
    if ((flags & O_CREAT) != 0)
    {
        va_list arguments;
        va_start(arguments, flags);
        const mode_t mode = va_arg(arguments, mode_t);
        va_end(arguments);
        return __real_open(pathname, flags, mode);
    }
    return __real_open(pathname, flags);
}

ssize_t __wrap_write(int fd, const void *buffer, size_t count)
{
    switch (s_write_mode)
    {
    case WRITE_MODE_SHORT:
        if (count > 3U)
        {
            count = 3U;
        }
        return __real_write(fd, buffer, count);
    case WRITE_MODE_EINTR_ONCE:
        s_write_mode = WRITE_MODE_NORMAL;
        errno = EINTR;
        return -1;
    case WRITE_MODE_FAIL_PARTIAL:
        if (count > s_write_budget)
        {
            count = s_write_budget;
        }
        if (count == 0U)
        {
            s_write_mode = WRITE_MODE_NORMAL;
            errno = EIO;
            return -1;
        }
        {
            const ssize_t result = __real_write(fd, buffer, count);
            if (result > 0)
            {
                s_write_budget -= (size_t)result;
            }
            return result;
        }
    case WRITE_MODE_NORMAL:
    default:
        return __real_write(fd, buffer, count);
    }
}

int __wrap_fsync(int fd)
{
    if (s_fsync_mode == FSYNC_MODE_EINTR_ONCE)
    {
        s_fsync_mode = FSYNC_MODE_NORMAL;
        errno = EINTR;
        return -1;
    }
    if (s_fsync_mode == FSYNC_MODE_FAIL)
    {
        errno = EIO;
        return -1;
    }
    return __real_fsync(fd);
}

int __wrap_close(int fd)
{
    if (s_close_fail)
    {
        s_close_fail = false;
        (void)__real_close(fd);
        errno = EIO;
        return -1;
    }
    return __real_close(fd);
}

int __wrap_rename(const char *old_path, const char *new_path)
{
    if (s_rename_fail)
    {
        s_rename_fail = false;
        errno = EIO;
        return -1;
    }
    return __real_rename(old_path, new_path);
}

static void _reset_faults(void)
{
    s_write_mode = WRITE_MODE_NORMAL;
    s_write_budget = 0U;
    s_fsync_mode = FSYNC_MODE_NORMAL;
    s_close_fail = false;
    s_rename_fail = false;
    s_open_fail_eacces = false;
}

static bool _root_create(test_root_t *root)
{
    (void)snprintf(root->outer, sizeof(root->outer),
                   "/tmp/mt_app_storage_XXXXXX");
    if (mkdtemp(root->outer) == NULL)
    {
        return false;
    }
    (void)snprintf(root->root, sizeof(root->root), "%s/root", root->outer);
    return mkdir(root->root, 0700) == 0;
}

static void _remove_tree(const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0)
    {
        return;
    }
    if (S_ISDIR(info.st_mode))
    {
        DIR *directory = opendir(path);
        if (directory != NULL)
        {
            const struct dirent *entry;
            while ((entry = readdir(directory)) != NULL)
            {
                if (strcmp(entry->d_name, ".") == 0 ||
                        strcmp(entry->d_name, "..") == 0)
                {
                    continue;
                }
                char child[512];
                (void)snprintf(child, sizeof(child), "%s/%s",
                               path, entry->d_name);
                _remove_tree(child);
            }
            (void)closedir(directory);
        }
        (void)rmdir(path);
        return;
    }
    (void)unlink(path);
}

static void _root_destroy(test_root_t *root)
{
    _reset_faults();
    _remove_tree(root->outer);
}

static void _build_path(char *output, size_t capacity, const char *root,
                        const char *app_id, const char *key,
                        const char *suffix)
{
    if (key == NULL)
    {
        (void)snprintf(output, capacity, "%s/%s", root, app_id);
    }
    else
    {
        (void)snprintf(output, capacity, "%s/%s/%s%s", root, app_id,
                       key, suffix == NULL ? "" : suffix);
    }
}

static bool _exists(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0;
}

static bool _write_raw(const char *path, const void *data, size_t length)
{
    FILE *file = fopen(path, "wb");
    if (file == NULL)
    {
        return false;
    }
    bool success = true;
    if (length > 0U)
    {
        success = fwrite(data, 1U, length, file) == length;
    }
    success = fflush(file) == 0 && success;
    success = fclose(file) == 0 && success;
    return success;
}

static bool _read_raw(const char *path, uint8_t **data, size_t *length)
{
    *data = NULL;
    *length = 0U;
    FILE *file = fopen(path, "rb");
    if (file == NULL)
    {
        return false;
    }
    if (fseek(file, 0L, SEEK_END) != 0)
    {
        (void)fclose(file);
        return false;
    }
    const long size = ftell(file);
    if (size < 0 || fseek(file, 0L, SEEK_SET) != 0)
    {
        (void)fclose(file);
        return false;
    }
    uint8_t *buffer = NULL;
    if (size > 0)
    {
        buffer = malloc((size_t)size);
        if (buffer == NULL ||
                fread(buffer, 1U, (size_t)size, file) != (size_t)size)
        {
            free(buffer);
            (void)fclose(file);
            return false;
        }
    }
    (void)fclose(file);
    *data = buffer;
    *length = (size_t)size;
    return true;
}

static bool _collect_key(const char *key, void *context)
{
    list_context_t *list = context;
    assert(list->count < TEST_MAX_KEYS);
    (void)snprintf(list->keys[list->count], sizeof(list->keys[0]),
                   "%s", key);
    ++list->count;
    if (list->stop_at > 0U && list->count >= list->stop_at)
    {
        return false;
    }
    return true;
}

static bool _list_contains(const list_context_t *list, const char *key)
{
    for (size_t index = 0U; index < list->count; ++index)
    {
        if (strcmp(list->keys[index], key) == 0)
        {
            return true;
        }
    }
    return false;
}

static void _test_lifecycle(void)
{
    test_root_t root;
    assert(_root_create(&root));

    size_t length = 99U;
    uint8_t byte = 0U;
    list_context_t list = {0};
    assert(app_storage_write(TEST_APP, "k", &byte, 1U) ==
           ESP_ERR_INVALID_STATE);
    assert(app_storage_read(TEST_APP, "k", NULL, 0U, &length) ==
           ESP_ERR_INVALID_STATE);
    assert(app_storage_remove(TEST_APP, "k") == ESP_ERR_INVALID_STATE);
    assert(app_storage_list(TEST_APP, _collect_key, &list) ==
           ESP_ERR_INVALID_STATE);
    assert(app_storage_deinit() == ESP_ERR_INVALID_STATE);
    assert(app_storage_init(NULL) == ESP_ERR_INVALID_ARG);
    assert(app_storage_init("") == ESP_ERR_INVALID_ARG);

    char oversized[241];
    memset(oversized, 'a', sizeof(oversized) - 1U);
    oversized[sizeof(oversized) - 1U] = '\0';
    assert(app_storage_init(oversized) == ESP_ERR_INVALID_ARG);
    assert(app_storage_write(TEST_APP, "k", &byte, 1U) ==
           ESP_ERR_INVALID_STATE);

    char maximum[240];
    maximum[0] = '/';
    memset(maximum + 1, 'a', 238U);
    maximum[239] = '\0';
    assert(app_storage_init(maximum) == ESP_OK);
    assert(app_storage_deinit() == ESP_OK);

    char missing[256];
    (void)snprintf(missing, sizeof(missing), "%s/missing_parent/child",
                   root.outer);
    assert(app_storage_init(missing) == ESP_OK);
    assert(!_exists(missing));
    assert(app_storage_write(TEST_APP, "nested", "value", 5U) == ESP_OK);
    assert(_exists(missing));
    char nested_path[256];
    _build_path(nested_path, sizeof(nested_path), missing, TEST_APP,
                "nested", "");
    assert(_exists(nested_path));
    assert(app_storage_deinit() == ESP_OK);

    char with_slashes[200];
    (void)snprintf(with_slashes, sizeof(with_slashes), "%s///", root.root);
    assert(app_storage_init(with_slashes) == ESP_OK);
    assert(app_storage_init(with_slashes) == ESP_ERR_INVALID_STATE);
    const char *text = "abc";
    assert(app_storage_write(TEST_APP, "00000001", text, strlen(text)) ==
           ESP_OK);
    assert(app_storage_deinit() == ESP_OK);

    char second[200];
    (void)snprintf(second, sizeof(second), "%s/second", root.outer);
    assert(app_storage_init(second) == ESP_OK);
    assert(app_storage_write(TEST_APP, "00000002", "def", 3U) == ESP_OK);
    char second_path[256];
    _build_path(second_path, sizeof(second_path), second, TEST_APP,
                "00000002", "");
    assert(_exists(second_path));
    assert(app_storage_deinit() == ESP_OK);

    _root_destroy(&root);
}

static void _test_invalid_names(void)
{
    test_root_t root;
    assert(_root_create(&root));
    assert(app_storage_init(root.root) == ESP_OK);

    const char *bad_apps[] =
    {
        NULL, "", "A", "abcD", "a.b", "a/b", "..", "a b", "a-b", "a\\b",
        "0123456789abcdefg",
    };
    const size_t bad_app_count =
        sizeof(bad_apps) / sizeof(bad_apps[0]);
    for (size_t index = 0U; index < bad_app_count; ++index)
    {
        size_t length = 0U;
        list_context_t list = {0};
        assert(app_storage_write(bad_apps[index], "key", "x", 1U) ==
               ESP_ERR_INVALID_ARG);
        assert(app_storage_read(bad_apps[index], "key", NULL, 0U, &length) ==
               ESP_ERR_INVALID_ARG);
        assert(app_storage_remove(bad_apps[index], "key") ==
               ESP_ERR_INVALID_ARG);
        assert(app_storage_list(bad_apps[index], _collect_key, &list) ==
               ESP_ERR_INVALID_ARG);
    }

    const char *bad_keys[] =
    {
        NULL, "", "A", "abcD", "abc.def", "a/b", "..", "../escape", "a b",
        "a\\b", "0123456789abcdef0123456789abcdefg",
    };
    const size_t bad_key_count = sizeof(bad_keys) / sizeof(bad_keys[0]);
    for (size_t index = 0U; index < bad_key_count; ++index)
    {
        size_t length = 0U;
        assert(app_storage_write(TEST_APP, bad_keys[index], "x", 1U) ==
               ESP_ERR_INVALID_ARG);
        assert(app_storage_read(TEST_APP, bad_keys[index], NULL, 0U,
                                &length) == ESP_ERR_INVALID_ARG);
        assert(app_storage_remove(TEST_APP, bad_keys[index]) ==
               ESP_ERR_INVALID_ARG);
    }

    const char *app_max = "0123456789abcdef";
    const char *key_max = "0123456789abcdef0123456789abcdef";
    assert(strlen(app_max) == 16U);
    assert(strlen(key_max) == 32U);
    assert(app_storage_write(app_max, key_max, "ok", 2U) == ESP_OK);
    uint8_t buffer[4];
    size_t length = 0U;
    assert(app_storage_read(app_max, key_max, buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 2U && memcmp(buffer, "ok", 2U) == 0);

    assert(app_storage_write("a_b_9", "a-b_c-0", "mix", 3U) == ESP_OK);
    assert(app_storage_read("a_b_9", "a-b_c-0", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 3U && memcmp(buffer, "mix", 3U) == 0);

    char artifact[256];
    (void)snprintf(artifact, sizeof(artifact), "%s/escape", root.root);
    assert(!_exists(artifact));
    (void)snprintf(artifact, sizeof(artifact), "%s/escape", root.outer);
    assert(!_exists(artifact));
    (void)snprintf(artifact, sizeof(artifact), "%s/a", root.root);
    assert(!_exists(artifact));

    assert(app_storage_deinit() == ESP_OK);
    _root_destroy(&root);
}

static void _test_round_trip_and_limits(void)
{
    test_root_t root;
    assert(_root_create(&root));
    assert(app_storage_init(root.root) == ESP_OK);

    char app_directory[256];
    _build_path(app_directory, sizeof(app_directory), root.root,
                TEST_APP, NULL, NULL);
    assert(!_exists(app_directory));

    const char *text = "Hello 中文\n第二行";
    const size_t text_length = strlen(text);
    assert(app_storage_write(TEST_APP, "00000001", text, text_length) ==
           ESP_OK);
    assert(_exists(app_directory));

    uint8_t buffer[128];
    size_t length = 0U;
    assert(app_storage_read(TEST_APP, "00000001", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == text_length);
    assert(memcmp(buffer, text, text_length) == 0);

    assert(app_storage_write(TEST_APP, "00000001", "x", 1U) == ESP_OK);
    assert(app_storage_read(TEST_APP, "00000001", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 1U && buffer[0] == 'x');

    uint8_t *large = malloc(TEST_PAYLOAD_MAX);
    uint8_t *read_back = malloc(TEST_PAYLOAD_MAX);
    assert(large != NULL && read_back != NULL);
    for (size_t index = 0U; index < TEST_PAYLOAD_MAX; ++index)
    {
        large[index] = (uint8_t)((index * 37U + 11U) & 0xFFU);
    }
    assert(app_storage_write(TEST_APP, "00000001", large,
                             TEST_PAYLOAD_MAX) == ESP_OK);
    memset(read_back, 0, TEST_PAYLOAD_MAX);
    assert(app_storage_read(TEST_APP, "00000001", read_back,
                            TEST_PAYLOAD_MAX, &length) == ESP_OK);
    assert(length == TEST_PAYLOAD_MAX);
    assert(memcmp(read_back, large, TEST_PAYLOAD_MAX) == 0);

    assert(app_storage_write(TEST_APP, "00000001", "keep", 4U) == ESP_OK);
    uint8_t *oversized = malloc(TEST_PAYLOAD_MAX + 1U);
    assert(oversized != NULL);
    memset(oversized, 0x5A, TEST_PAYLOAD_MAX + 1U);
    assert(app_storage_write(TEST_APP, "00000001", oversized,
                             TEST_PAYLOAD_MAX + 1U) == ESP_ERR_INVALID_SIZE);
    assert(app_storage_read(TEST_APP, "00000001", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 4U && memcmp(buffer, "keep", 4U) == 0);

    assert(app_storage_write(TEST_APP, "00000001", NULL, 1U) ==
           ESP_ERR_INVALID_ARG);
    assert(app_storage_write(TEST_APP, "00000002", NULL, 0U) == ESP_OK);
    length = 99U;
    assert(app_storage_read(TEST_APP, "00000002", NULL, 0U, &length) ==
           ESP_OK);
    assert(length == 0U);
    uint8_t sentinel = 0x5A;
    assert(app_storage_read(TEST_APP, "00000002", &sentinel, 1U, &length) ==
           ESP_OK);
    assert(length == 0U && sentinel == 0x5A);

    free(large);
    free(read_back);
    free(oversized);
    assert(app_storage_deinit() == ESP_OK);
    _root_destroy(&root);
}

static void _test_read_semantics(void)
{
    test_root_t root;
    assert(_root_create(&root));
    assert(app_storage_init(root.root) == ESP_OK);
    assert(app_storage_write(TEST_APP, "00000001", "abcdef", 6U) == ESP_OK);

    size_t length = 99U;
    assert(app_storage_read(TEST_APP, "00000001", NULL, 0U, &length) ==
           ESP_OK);
    assert(length == 6U);

    uint8_t small[8];
    memset(small, 0xAA, sizeof(small));
    length = 99U;
    assert(app_storage_read(TEST_APP, "00000001", small, 5U, &length) ==
           ESP_ERR_INVALID_SIZE);
    assert(length == 6U);
    for (size_t index = 0U; index < sizeof(small); ++index)
    {
        assert(small[index] == 0xAA);
    }

    memset(small, 0xAA, sizeof(small));
    length = 99U;
    assert(app_storage_read(TEST_APP, "00000001", small, 0U, &length) ==
           ESP_ERR_INVALID_SIZE);
    assert(length == 6U && small[0] == 0xAA);

    uint8_t exact[6];
    memset(exact, 0xAA, sizeof(exact));
    length = 99U;
    assert(app_storage_read(TEST_APP, "00000001", exact, 6U, &length) ==
           ESP_OK);
    assert(length == 6U && memcmp(exact, "abcdef", 6U) == 0);

    uint8_t roomy[10];
    memset(roomy, 0xAA, sizeof(roomy));
    assert(app_storage_read(TEST_APP, "00000001", roomy, sizeof(roomy),
                            &length) == ESP_OK);
    assert(length == 6U && memcmp(roomy, "abcdef", 6U) == 0);
    for (size_t index = 6U; index < sizeof(roomy); ++index)
    {
        assert(roomy[index] == 0xAA);
    }

    assert(app_storage_read(TEST_APP, "00000001", NULL, 1U, &length) ==
           ESP_ERR_INVALID_ARG);
    assert(app_storage_read(TEST_APP, "00000001", exact, sizeof(exact),
                            NULL) == ESP_ERR_INVALID_ARG);

    length = 99U;
    assert(app_storage_read(TEST_APP, "missing", NULL, 0U, &length) ==
           ESP_ERR_NOT_FOUND);
    assert(length == 0U);
    assert(app_storage_read("missing_app", "00000001", NULL, 0U, &length) ==
           ESP_ERR_NOT_FOUND);

    assert(app_storage_deinit() == ESP_OK);
    _root_destroy(&root);
}

static void _assert_corrupt_case(const char *root_directory, uint32_t key_id,
                                 const uint8_t *file_data, size_t file_length,
                                 esp_err_t expected)
{
    char key[16];
    (void)snprintf(key, sizeof(key), "%08x", (unsigned)key_id);
    char final_path[256];
    _build_path(final_path, sizeof(final_path), root_directory, TEST_APP,
                key, "");
    assert(_write_raw(final_path, file_data, file_length));

    uint8_t buffer[32];
    size_t length = 0U;
    assert(app_storage_read(TEST_APP, key, buffer, sizeof(buffer),
                            &length) == expected);
    assert(_exists(final_path));

    uint8_t *after = NULL;
    size_t after_length = 0U;
    assert(_read_raw(final_path, &after, &after_length));
    assert(after_length == file_length);
    assert(memcmp(after, file_data, file_length) == 0);
    free(after);
}

static void _test_envelope_and_corruption(void)
{
    test_root_t root;
    assert(_root_create(&root));
    assert(app_storage_init(root.root) == ESP_OK);

    static const uint8_t expected_header[16] =
    {
        'M', 'T', 'A', 'P', 'P', '1', 1U, 0U,
        9U, 0U, 0U, 0U, 0x6FU, 0xFFU, 0x40U, 0xC4U,
    };
    assert(app_storage_write(TEST_APP, "00000001", "123456789", 9U) ==
           ESP_OK);
    char final_path[256];
    _build_path(final_path, sizeof(final_path), root.root, TEST_APP,
                "00000001", "");
    uint8_t *raw = NULL;
    size_t raw_length = 0U;
    assert(_read_raw(final_path, &raw, &raw_length));
    assert(raw_length == 25U);
    assert(memcmp(raw, expected_header, sizeof(expected_header)) == 0);
    assert(memcmp(raw + 16, "123456789", 9U) == 0);
    free(raw);

    assert(app_storage_write(TEST_APP, "00000002", NULL, 0U) == ESP_OK);
    _build_path(final_path, sizeof(final_path), root.root, TEST_APP,
                "00000002", "");
    assert(_read_raw(final_path, &raw, &raw_length));
    assert(raw_length == 16U);
    assert(raw[0] == 'M' && raw[5] == '1' && raw[6] == 1U && raw[7] == 0U);
    assert(raw[8] == 0U && raw[9] == 0U && raw[10] == 0U && raw[11] == 0U);
    assert(raw[12] == 0x06U && raw[13] == 0x72U &&
           raw[14] == 0x9EU && raw[15] == 0x7AU);
    free(raw);

    uint8_t fixture[25];
    memcpy(fixture, expected_header, sizeof(expected_header));
    memcpy(fixture + 16, "123456789", 9U);
    _build_path(final_path, sizeof(final_path), root.root, TEST_APP,
                "00000003", "");
    assert(_write_raw(final_path, fixture, sizeof(fixture)));
    uint8_t buffer[32];
    size_t length = 0U;
    assert(app_storage_read(TEST_APP, "00000003", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 9U && memcmp(buffer, "123456789", 9U) == 0);

    uint8_t payload_only_crc[16];
    memcpy(payload_only_crc, expected_header, sizeof(payload_only_crc));
    payload_only_crc[12] = 0x26U;
    payload_only_crc[13] = 0x39U;
    payload_only_crc[14] = 0xF4U;
    payload_only_crc[15] = 0xCBU;
    uint8_t mismatch[25];
    memcpy(mismatch, payload_only_crc, sizeof(payload_only_crc));
    memcpy(mismatch + 16, "123456789", 9U);
    _assert_corrupt_case(root.root, 0xE0U, mismatch, sizeof(mismatch),
                         ESP_ERR_INVALID_CRC);

    uint8_t base[25];
    memcpy(base, expected_header, sizeof(expected_header));
    memcpy(base + 16, "123456789", 9U);

    uint8_t variant[25];
    memcpy(variant, base, sizeof(base));
    variant[16] ^= 0x01U;
    _assert_corrupt_case(root.root, 0x100U, variant, sizeof(variant),
                         ESP_ERR_INVALID_CRC);

    memcpy(variant, base, sizeof(base));
    variant[15] ^= 0x01U;
    _assert_corrupt_case(root.root, 0x101U, variant, sizeof(variant),
                         ESP_ERR_INVALID_CRC);

    memcpy(variant, base, sizeof(base));
    variant[0] = 'X';
    _assert_corrupt_case(root.root, 0x102U, variant, sizeof(variant),
                         ESP_ERR_INVALID_RESPONSE);

    memcpy(variant, base, sizeof(base));
    variant[6] = 2U;
    _assert_corrupt_case(root.root, 0x103U, variant, sizeof(variant),
                         ESP_ERR_INVALID_RESPONSE);

    memcpy(variant, base, sizeof(base));
    variant[7] = 1U;
    _assert_corrupt_case(root.root, 0x104U, variant, sizeof(variant),
                         ESP_ERR_INVALID_RESPONSE);

    memcpy(variant, base, sizeof(base));
    variant[8] = 0x01U;
    variant[9] = 0x40U;
    variant[10] = 0x00U;
    variant[11] = 0x00U;
    _assert_corrupt_case(root.root, 0x105U, variant, sizeof(variant),
                         ESP_ERR_INVALID_RESPONSE);

    _assert_corrupt_case(root.root, 0x106U, base, 10U,
                         ESP_ERR_INVALID_RESPONSE);
    _assert_corrupt_case(root.root, 0x107U, base, 20U,
                         ESP_ERR_INVALID_RESPONSE);

    uint8_t trailing[26];
    memcpy(trailing, base, sizeof(base));
    trailing[25] = 0U;
    _assert_corrupt_case(root.root, 0x108U, trailing, sizeof(trailing),
                         ESP_ERR_INVALID_RESPONSE);

    list_context_t list = {0};
    assert(app_storage_list(TEST_APP, _collect_key, &list) == ESP_OK);
    assert(_list_contains(&list, "00000100"));
    assert(_list_contains(&list, "00000108"));

    assert(app_storage_deinit() == ESP_OK);
    _root_destroy(&root);
}

static void _test_list_and_filters(void)
{
    test_root_t root;
    assert(_root_create(&root));
    assert(app_storage_init(root.root) == ESP_OK);

    list_context_t list = {0};
    assert(app_storage_list(TEST_APP, _collect_key, &list) == ESP_OK);
    assert(list.count == 0U);
    assert(app_storage_list(TEST_APP, NULL, &list) == ESP_ERR_INVALID_ARG);
    assert(app_storage_list("BAD", _collect_key, &list) ==
           ESP_ERR_INVALID_ARG);

    const char *keys[] =
    {
        "a", "b-2", "c_3", "0123456789abcdef0123456789abcdef",
    };
    const size_t key_count = sizeof(keys) / sizeof(keys[0]);
    for (size_t index = 0U; index < key_count; ++index)
    {
        assert(app_storage_write(TEST_APP, keys[index], "value", 5U) ==
               ESP_OK);
    }

    char directory_path[256];
    _build_path(directory_path, sizeof(directory_path), root.root,
                TEST_APP, NULL, NULL);
    char extra_path[320];
    static const char *ignored_files[] =
    {
        "BAD", "bad.txt", "Bad.tmp", ".hidden", ".tmp", "foo.bar",
    };
    for (size_t index = 0U;
            index < sizeof(ignored_files) / sizeof(ignored_files[0]); ++index)
    {
        (void)snprintf(extra_path, sizeof(extra_path), "%s/%s",
                       directory_path, ignored_files[index]);
        assert(_write_raw(extra_path, "ignored", 7U));
    }

    list = (list_context_t)
    {
        0
    };
    assert(app_storage_list(TEST_APP, _collect_key, &list) == ESP_OK);
    assert(list.count == key_count);
    for (size_t index = 0U; index < key_count; ++index)
    {
        assert(_list_contains(&list, keys[index]));
    }
    for (size_t index = 0U;
            index < sizeof(ignored_files) / sizeof(ignored_files[0]); ++index)
    {
        (void)snprintf(extra_path, sizeof(extra_path), "%s/%s",
                       directory_path, ignored_files[index]);
        assert(_exists(extra_path));
    }

    list = (list_context_t)
    {
        0
    };
    list.stop_at = 1U;
    assert(app_storage_list(TEST_APP, _collect_key, &list) == ESP_OK);
    assert(list.count == 1U);

    assert(app_storage_write(TEST_APP, "a", "value2", 6U) == ESP_OK);
    list = (list_context_t)
    {
        0
    };
    assert(app_storage_list(TEST_APP, _collect_key, &list) == ESP_OK);
    assert(list.count == key_count);

    assert(app_storage_deinit() == ESP_OK);
    _root_destroy(&root);
}

static void _test_temp_recovery(void)
{
    test_root_t root;
    assert(_root_create(&root));
    assert(app_storage_init(root.root) == ESP_OK);

    char final_path[256];
    char temp_path[256];
    uint8_t buffer[64];
    size_t length = 0U;

    assert(app_storage_write(TEST_APP, "00000001", "new", 3U) == ESP_OK);
    _build_path(final_path, sizeof(final_path), root.root, TEST_APP,
                "00000001", "");
    _build_path(temp_path, sizeof(temp_path), root.root, TEST_APP,
                "00000001", ".tmp");
    assert(rename(final_path, temp_path) == 0);
    assert(!_exists(final_path));
    assert(app_storage_read(TEST_APP, "00000001", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 3U && memcmp(buffer, "new", 3U) == 0);
    assert(_exists(final_path));
    assert(!_exists(temp_path));

    assert(app_storage_write(TEST_APP, "00000002", "old", 3U) == ESP_OK);
    _build_path(final_path, sizeof(final_path), root.root, TEST_APP,
                "00000002", "");
    _build_path(temp_path, sizeof(temp_path), root.root, TEST_APP,
                "00000002", ".tmp");
    uint8_t *old_raw = NULL;
    size_t old_raw_length = 0U;
    assert(_read_raw(final_path, &old_raw, &old_raw_length));

    assert(app_storage_write(TEST_APP, "00000002", "newer", 5U) == ESP_OK);
    uint8_t *new_raw = NULL;
    size_t new_raw_length = 0U;
    assert(_read_raw(final_path, &new_raw, &new_raw_length));
    assert(rename(final_path, temp_path) == 0);
    assert(_write_raw(final_path, old_raw, old_raw_length));

    assert(app_storage_read(TEST_APP, "00000002", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 5U && memcmp(buffer, "newer", 5U) == 0);
    assert(!_exists(temp_path));
    uint8_t *promoted = NULL;
    size_t promoted_length = 0U;
    assert(_read_raw(final_path, &promoted, &promoted_length));
    assert(promoted_length == new_raw_length);
    assert(memcmp(promoted, new_raw, new_raw_length) == 0);
    free(promoted);
    free(old_raw);
    free(new_raw);

    assert(app_storage_write(TEST_APP, "00000003", "keep-old", 8U) == ESP_OK);
    _build_path(final_path, sizeof(final_path), root.root, TEST_APP,
                "00000003", "");
    _build_path(temp_path, sizeof(temp_path), root.root, TEST_APP,
                "00000003", ".tmp");
    uint8_t *saved = NULL;
    size_t saved_length = 0U;
    assert(_read_raw(final_path, &saved, &saved_length));
    uint8_t *invalid = malloc(saved_length);
    assert(invalid != NULL);
    memcpy(invalid, saved, saved_length);
    invalid[16] ^= 0x40U;
    assert(_write_raw(temp_path, invalid, saved_length));
    assert(app_storage_read(TEST_APP, "00000003", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 8U && memcmp(buffer, "keep-old", 8U) == 0);
    assert(!_exists(temp_path));
    uint8_t *unchanged = NULL;
    size_t unchanged_length = 0U;
    assert(_read_raw(final_path, &unchanged, &unchanged_length));
    assert(unchanged_length == saved_length);
    assert(memcmp(unchanged, saved, saved_length) == 0);
    free(unchanged);

    assert(_write_raw(temp_path, saved, 12U));
    assert(app_storage_read(TEST_APP, "00000003", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 8U && memcmp(buffer, "keep-old", 8U) == 0);
    assert(!_exists(temp_path));

    uint8_t *trailing = malloc(saved_length + 1U);
    assert(trailing != NULL);
    memcpy(trailing, saved, saved_length);
    trailing[saved_length] = 0U;
    _build_path(temp_path, sizeof(temp_path), root.root, TEST_APP,
                "00000004", ".tmp");
    assert(_write_raw(temp_path, trailing, saved_length + 1U));
    assert(app_storage_read(TEST_APP, "00000004", buffer, sizeof(buffer),
                            &length) == ESP_ERR_NOT_FOUND);
    assert(!_exists(temp_path));
    free(trailing);
    free(invalid);
    free(saved);

    assert(app_storage_write(TEST_APP, "00000005", "closed-new", 10U) ==
           ESP_OK);
    _build_path(final_path, sizeof(final_path), root.root, TEST_APP,
                "00000005", "");
    _build_path(temp_path, sizeof(temp_path), root.root, TEST_APP,
                "00000005", ".tmp");
    assert(rename(final_path, temp_path) == 0);
    assert(!_exists(final_path));
    s_close_fail = true;
    assert(app_storage_read(TEST_APP, "00000005", buffer, sizeof(buffer),
                            &length) == ESP_FAIL);
    assert(_exists(temp_path));
    assert(!_exists(final_path));
    _reset_faults();
    assert(app_storage_read(TEST_APP, "00000005", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 10U && memcmp(buffer, "closed-new", 10U) == 0);
    assert(_exists(final_path));
    assert(!_exists(temp_path));

    assert(app_storage_write("store2", "aa", "va", 2U) == ESP_OK);
    _build_path(final_path, sizeof(final_path), root.root, "store2",
                "aa", "");
    _build_path(temp_path, sizeof(temp_path), root.root, "store2",
                "aa", ".tmp");
    assert(rename(final_path, temp_path) == 0);
    assert(app_storage_write("store2", "bb", "vb", 2U) == ESP_OK);

    char bb_path[256];
    _build_path(bb_path, sizeof(bb_path), root.root, "store2", "bb", "");
    uint8_t *bb_raw = NULL;
    size_t bb_raw_length = 0U;
    assert(_read_raw(bb_path, &bb_raw, &bb_raw_length));
    uint8_t *bb_bad = malloc(bb_raw_length);
    assert(bb_bad != NULL);
    memcpy(bb_bad, bb_raw, bb_raw_length);
    bb_bad[16] ^= 0x01U;
    char cc_temp[256];
    _build_path(cc_temp, sizeof(cc_temp), root.root, "store2", "cc",
                ".tmp");
    assert(_write_raw(cc_temp, bb_bad, bb_raw_length));
    char bad_name_temp[256];
    _build_path(bad_name_temp, sizeof(bad_name_temp), root.root, "store2",
                "BAD", ".tmp");
    assert(_write_raw(bad_name_temp, "junk", 4U));

    assert(app_storage_write("store2", "dd", "old", 3U) == ESP_OK);
    char dd_final[256];
    char dd_temp[256];
    _build_path(dd_final, sizeof(dd_final), root.root, "store2", "dd", "");
    _build_path(dd_temp, sizeof(dd_temp), root.root, "store2", "dd", ".tmp");
    uint8_t *dd_old = NULL;
    size_t dd_old_length = 0U;
    assert(_read_raw(dd_final, &dd_old, &dd_old_length));
    assert(app_storage_write("store2", "dd", "newer", 5U) == ESP_OK);
    assert(rename(dd_final, dd_temp) == 0);
    assert(_write_raw(dd_final, dd_old, dd_old_length));

    list_context_t list = {0};
    assert(app_storage_list("store2", _collect_key, &list) == ESP_OK);
    assert(list.count == 3U);
    assert(_list_contains(&list, "aa"));
    assert(_list_contains(&list, "bb"));
    assert(_list_contains(&list, "dd"));
    assert(!_list_contains(&list, "cc"));
    assert(_exists(dd_final));
    _build_path(temp_path, sizeof(temp_path), root.root, "store2",
                "aa", ".tmp");
    assert(!_exists(temp_path));
    assert(!_exists(cc_temp));
    assert(_exists(bad_name_temp));

    uint8_t dd_buffer[8];
    assert(app_storage_read("store2", "dd", dd_buffer, sizeof(dd_buffer),
                            &length) == ESP_OK);
    assert(length == 5U && memcmp(dd_buffer, "newer", 5U) == 0);

    free(dd_old);
    free(bb_bad);
    free(bb_raw);
    assert(app_storage_deinit() == ESP_OK);
    _root_destroy(&root);
}

static void _assert_failed_write_keeps_old(const test_root_t *root,
        const char *key, const char *old_value, const char *new_value)
{
    char final_path[256];
    char temp_path[256];
    _build_path(final_path, sizeof(final_path), root->root, TEST_APP,
                key, "");
    _build_path(temp_path, sizeof(temp_path), root->root, TEST_APP,
                key, ".tmp");

    uint8_t *before = NULL;
    size_t before_length = 0U;
    assert(_read_raw(final_path, &before, &before_length));

    const esp_err_t result = app_storage_write(TEST_APP, key,
        new_value, strlen(new_value));
    _reset_faults();
    assert(result != ESP_OK);
    assert(_exists(final_path));
    assert(!_exists(temp_path));

    uint8_t *after = NULL;
    size_t after_length = 0U;
    assert(_read_raw(final_path, &after, &after_length));
    assert(after_length == before_length);
    assert(memcmp(after, before, before_length) == 0);
    free(before);
    free(after);

    uint8_t buffer[64];
    size_t length = 0U;
    assert(app_storage_read(TEST_APP, key, buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == strlen(old_value));
    assert(memcmp(buffer, old_value, length) == 0);
}

static void _test_faults_and_atomicity(void)
{
    test_root_t root;
    assert(_root_create(&root));
    assert(app_storage_init(root.root) == ESP_OK);
    _reset_faults();

    assert(app_storage_write(TEST_APP, "00000001", "keep", 4U) == ESP_OK);
    char app_directory[256];
    _build_path(app_directory, sizeof(app_directory), root.root,
                TEST_APP, NULL, NULL);

    if (geteuid() != 0)
    {
        assert(chmod(app_directory, 0555) == 0);
        assert(app_storage_write(TEST_APP, "00000001", "blocked", 7U) !=
               ESP_OK);
        assert(chmod(app_directory, 0755) == 0);
        uint8_t buffer[16];
        size_t length = 0U;
        assert(app_storage_read(TEST_APP, "00000001", buffer, sizeof(buffer),
                                &length) == ESP_OK);
        assert(length == 4U && memcmp(buffer, "keep", 4U) == 0);
        char temp_path[256];
        _build_path(temp_path, sizeof(temp_path), root.root, TEST_APP,
                    "00000001", ".tmp");
        assert(!_exists(temp_path));

        assert(chmod(root.root, 0555) == 0);
        assert(app_storage_write("locked", "entry", "data", 4U) != ESP_OK);
        assert(chmod(root.root, 0755) == 0);
        char locked_directory[256];
        _build_path(locked_directory, sizeof(locked_directory), root.root,
                    "locked", NULL, NULL);
        assert(!_exists(locked_directory));
    }

    assert(app_storage_write(TEST_APP, "00000002", "old-value", 9U) ==
           ESP_OK);
    s_open_fail_eacces = true;
    _assert_failed_write_keeps_old(&root, "00000002", "old-value",
                                   "replacement");

    assert(app_storage_write(TEST_APP, "00000003", "old-value", 9U) ==
           ESP_OK);
    s_write_mode = WRITE_MODE_FAIL_PARTIAL;
    s_write_budget = 20U;
    _assert_failed_write_keeps_old(&root, "00000003", "old-value",
                                   "new-long-value");

    assert(app_storage_write(TEST_APP, "00000004", "old-value", 9U) ==
           ESP_OK);
    s_fsync_mode = FSYNC_MODE_FAIL;
    _assert_failed_write_keeps_old(&root, "00000004", "old-value",
                                   "new-value");

    assert(app_storage_write(TEST_APP, "00000005", "old-value", 9U) ==
           ESP_OK);
    s_close_fail = true;
    _assert_failed_write_keeps_old(&root, "00000005", "old-value",
                                   "new-value");

    assert(app_storage_write(TEST_APP, "00000006", "old-value", 9U) ==
           ESP_OK);
    s_rename_fail = true;
    _assert_failed_write_keeps_old(&root, "00000006", "old-value",
                                   "new-value");

    _reset_faults();
    s_write_mode = WRITE_MODE_SHORT;
    assert(app_storage_write(TEST_APP, "00000007",
                             "short-write-payload-0123456789", 30U) == ESP_OK);
    _reset_faults();
    uint8_t buffer[64];
    size_t length = 0U;
    assert(app_storage_read(TEST_APP, "00000007", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 30U);
    assert(memcmp(buffer, "short-write-payload-0123456789", 30U) == 0);

    s_write_mode = WRITE_MODE_EINTR_ONCE;
    assert(app_storage_write(TEST_APP, "00000008", "eintr-write", 11U) ==
           ESP_OK);
    _reset_faults();
    assert(app_storage_read(TEST_APP, "00000008", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 11U && memcmp(buffer, "eintr-write", 11U) == 0);

    s_fsync_mode = FSYNC_MODE_EINTR_ONCE;
    assert(app_storage_write(TEST_APP, "00000009", "eintr-sync", 10U) ==
           ESP_OK);
    _reset_faults();
    assert(app_storage_read(TEST_APP, "00000009", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 10U && memcmp(buffer, "eintr-sync", 10U) == 0);

    assert(app_storage_remove(TEST_APP, "00000001") == ESP_OK);
    char final_path[256];
    _build_path(final_path, sizeof(final_path), root.root, TEST_APP,
                "00000001", "");
    assert(!_exists(final_path));
    assert(app_storage_remove(TEST_APP, "00000001") == ESP_ERR_NOT_FOUND);
    assert(app_storage_read(TEST_APP, "00000001", buffer, sizeof(buffer),
                            &length) == ESP_ERR_NOT_FOUND);

    assert(app_storage_remove(TEST_APP, "00000002") == ESP_OK);
    (void)app_storage_remove(TEST_APP, "00000002");
    assert(app_storage_remove(TEST_APP, "00000002") == ESP_ERR_NOT_FOUND);

    assert(app_storage_deinit() == ESP_OK);
    _root_destroy(&root);
}

typedef struct worker_arguments
{
    unsigned index;
    atomic_int *failures;
} worker_arguments_t;

static void *_concurrency_worker(void *argument)
{
    const worker_arguments_t *arguments = argument;
    for (unsigned iteration = 0U; iteration < 25U; ++iteration)
    {
        const char fill = (char)('A' +
                                 ((arguments->index * 31U + iteration) % 26U));
        char payload[64];
        memset(payload, fill, sizeof(payload));
        esp_err_t result = app_storage_write(TEST_APP, "00000001",
                                             payload, sizeof(payload));
        if (result != ESP_OK)
        {
            atomic_fetch_add(arguments->failures, 1);
            continue;
        }
        uint8_t buffer[128];
        size_t length = 0U;
        result = app_storage_read(TEST_APP, "00000001", buffer,
                                  sizeof(buffer), &length);
        if (result != ESP_OK || length != sizeof(payload))
        {
            atomic_fetch_add(arguments->failures, 1);
            continue;
        }
        for (size_t index = 0U; index < length; ++index)
        {
            if (buffer[index] != buffer[0])
            {
                atomic_fetch_add(arguments->failures, 1);
                break;
            }
        }
    }
    return NULL;
}

static void _test_concurrency(void)
{
    test_root_t root;
    assert(_root_create(&root));
    assert(app_storage_init(root.root) == ESP_OK);
    _reset_faults();

    char initial[64];
    memset(initial, 'A', sizeof(initial));
    assert(app_storage_write(TEST_APP, "00000001", initial,
                             sizeof(initial)) == ESP_OK);

    atomic_int failures = 0;
    pthread_t threads[4];
    worker_arguments_t arguments[4];
    for (unsigned index = 0U; index < 4U; ++index)
    {
        arguments[index].index = index;
        arguments[index].failures = &failures;
        assert(pthread_create(&threads[index], NULL, _concurrency_worker,
                              &arguments[index]) == 0);
    }
    for (unsigned index = 0U; index < 4U; ++index)
    {
        assert(pthread_join(threads[index], NULL) == 0);
    }
    assert(atomic_load(&failures) == 0);

    uint8_t buffer[64];
    size_t length = 0U;
    assert(app_storage_read(TEST_APP, "00000001", buffer, sizeof(buffer),
                            &length) == ESP_OK);
    assert(length == 64U);
    for (size_t index = 1U; index < length; ++index)
    {
        assert(buffer[index] == buffer[0]);
    }

    assert(app_storage_deinit() == ESP_OK);
    _root_destroy(&root);
}

int main(void)
{
    _test_lifecycle();
    _test_invalid_names();
    _test_round_trip_and_limits();
    _test_read_semantics();
    _test_envelope_and_corruption();
    _test_list_and_filters();
    _test_temp_recovery();
    _test_faults_and_atomicity();
    _test_concurrency();
    (void)puts("app_storage host tests passed");
    return 0;
}
