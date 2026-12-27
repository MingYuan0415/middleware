#ifndef ESP_PLATFORM
    #define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "file_transfer_store.h"
#include "freertos/task.h"

#define RECORD_MAGIC 0x3154464dU
#define RECORD_STRIDE 4096
#define RECORD_PARTIAL 1U
#define RECORD_RENAMING 2U
#define RECORD_COMMITTED 3U
#define STORE_LEAF_MAX_BYTES 255U /* FatFs FF_LFN_BUF, excluding NUL. */
#define STORE_HEARTBEAT_MS 15000U

transfer_error_t file_store_reason(file_service_error_reason_t reason)
{
    switch (reason)
    {
    case FILE_SERVICE_ERROR_BUSY:
        return TRANSFER_BUSY;
    case FILE_SERVICE_ERROR_STALE:
        return TRANSFER_STALE;
    case FILE_SERVICE_ERROR_NOT_FOUND:
        return TRANSFER_NOT_FOUND;
    case FILE_SERVICE_ERROR_PERMISSION:
        return TRANSFER_DENIED;
    case FILE_SERVICE_ERROR_PATH_TOO_LONG:
        return TRANSFER_TOO_LARGE;
    case FILE_SERVICE_ERROR_NO_SPACE:
        return TRANSFER_NO_SPACE;
    case FILE_SERVICE_ERROR_CANCELLED:
        return TRANSFER_CANCELLED;
    case FILE_SERVICE_ERROR_INVALID:
        return TRANSFER_INVALID;
    case FILE_SERVICE_ERROR_NO_MEMORY:
        return TRANSFER_NO_MEMORY;
    case FILE_SERVICE_ERROR_UNAVAILABLE:
        return TRANSFER_UNAVAILABLE;
    default:
        return TRANSFER_IO;
    }
}

transfer_error_t file_store_error(int error)
{
    if (error == EFBIG) return TRANSFER_TOO_LARGE;
    if (error == EMFILE || error == ENFILE) return TRANSFER_BUSY;
    if (error == ENODEV) return TRANSFER_UNAVAILABLE;
    return file_store_reason(file_service_errno_reason(error));
}

transfer_error_t file_store_check(file_transfer_t *transfer)
{
    sd_storage_service_snapshot_t storage;
    if (sd_storage_service_get_snapshot(&storage) != ESP_OK || !storage.mounted ||
            storage.generation != transfer->lease.generation ||
            storage.revision != transfer->revision) return TRANSFER_STALE;
    if (storage.session_users && !transfer->browse) return TRANSFER_BUSY;
    return TRANSFER_OK;
}

static bool _store_regular(const struct stat *info)
{
#ifndef ESP_PLATFORM
    if (info->st_nlink != 1) return false;
#endif
    return S_ISREG(info->st_mode);
}

/* A short name can alias a different long name, including a private directory.
 * Require existing components to use the spelling returned by LIST. */
static transfer_error_t _store_component(const char *directory, const char *name, size_t length)
{
    DIR *entries = opendir(directory);
    if (!entries) return file_store_error(errno);
    transfer_error_t err = TRANSFER_NOT_FOUND;
    for (;;)
    {
        errno = 0;
        struct dirent *entry = readdir(entries);
        if (!entry)
        {
            if (errno) err = file_store_error(errno);
            break;
        }
        if (strlen(entry->d_name) == length && !memcmp(entry->d_name, name, length))
        {
            err = TRANSFER_OK;
            break;
        }
    }
    if (closedir(entries) && !err) err = file_store_error(errno);
    return err;
}

static int _store_stat(const char *path, struct stat *info)
{
#ifdef ESP_PLATFORM
    return stat(path, info);
#else
    return lstat(path, info);
#endif
}

transfer_error_t file_store_path(file_transfer_t *transfer, bool parent)
{
    char *absolute = transfer->absolute;
    size_t used = strlen(transfer->mount);
    if (used + 1 + strlen(transfer->path) >= sizeof(transfer->absolute))
        return TRANSFER_TOO_LARGE;
    strcpy(absolute, transfer->mount);
    const char *name = transfer->path;
    while (*name)
    {
        const char *end = strchr(name, '/');
        if (!end && parent) break;
        size_t length = end ? (size_t)(end - name) : strlen(name);
        transfer_error_t err = _store_component(absolute, name, length);
        if (err) return err;
        absolute[used++] = '/';
        memcpy(absolute + used, name, length);
        used += length;
        absolute[used] = 0;
        struct stat info;
        if (_store_stat(absolute, &info)) return file_store_error(errno);
        if (!S_ISDIR(info.st_mode) && (end || !S_ISREG(info.st_mode))) return TRANSFER_INVALID;
        if (!end) break;
        name = end + 1;
    }
    return TRANSFER_OK;
}

transfer_error_t file_store_prepare_dcim(file_transfer_t *transfer)
{
    strcpy(transfer->path, "DCIM");
    transfer_error_t err = file_store_path(transfer, false);
    if (err == TRANSFER_NOT_FOUND)
    {
        /* Only this fixed top-level directory may be created by the peer. */
        strcat(transfer->absolute, "/DCIM");
        if (mkdir(transfer->absolute, 0755)) return file_store_error(errno);
        if (sd_storage_service_note_content_change(&transfer->lease) != ESP_OK)
            return TRANSFER_STALE;
        transfer->revision = sd_storage_service_content_revision();
    }
    else if (err) return err;
    struct stat info;
    if (_store_stat(transfer->absolute, &info)) return file_store_error(errno);
    if (!S_ISDIR(info.st_mode)) return TRANSFER_INVALID;
    return file_store_check(transfer);
}

transfer_error_t file_store_digest(psa_hash_operation_t *hash, uint8_t *digest)
{
    size_t length;
    if (psa_hash_finish(hash, digest, TRANSFER_HASH, &length) != PSA_SUCCESS ||
            length != TRANSFER_HASH) return TRANSFER_IO;
    return TRANSFER_OK;
}

static transfer_error_t _store_hash(const void *data, size_t length, uint8_t *digest)
{
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    transfer_error_t err = TRANSFER_IO;
    if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS ||
            psa_hash_update(&hash, data, length) != PSA_SUCCESS) goto exit;
    err = file_store_digest(&hash, digest);
exit:
    (void)psa_hash_abort(&hash);
    return err;
}

static transfer_error_t _store_prefix(file_transfer_t *transfer, uint8_t *digest)
{
    psa_hash_operation_t copy = PSA_HASH_OPERATION_INIT;
    transfer_error_t err = TRANSFER_IO;
    if (psa_hash_clone(&transfer->hash, &copy) == PSA_SUCCESS)
        err = file_store_digest(&copy, digest);
    (void)psa_hash_abort(&copy);
    return err;
}

/* Preserve a byte already queued by the peer when probing stream liveness. */
static transfer_error_t _store_poll(file_transfer_t *transfer)
{
    if (!transfer->lookahead)
    {
        size_t count;
        esp_err_t result = device_stream_read(transfer->stream, &transfer->pending, 1, &count, 0);
        if (result == ESP_OK) transfer->lookahead = true;
        else if (result != ESP_ERR_TIMEOUT) return TRANSFER_CLOSED;
    }
    return file_store_check(transfer);
}

static transfer_error_t _store_scan(file_transfer_t *transfer, psa_hash_operation_t *hash,
                                    uint64_t length)
{
    while (length)
    {
        transfer_error_t err = _store_poll(transfer);
        if (err) return err;
        size_t chunk = length < TRANSFER_PAYLOAD ? (size_t)length : TRANSFER_PAYLOAD;
        ssize_t count = read(transfer->fd, transfer->frame, chunk);
        if (count < 0) return file_store_error(errno);
        if (!count) return TRANSFER_INTEGRITY;
        if (psa_hash_update(hash, transfer->frame, count) != PSA_SUCCESS) return TRANSFER_IO;
        length -= count;
        /* A prefix and the following scan share one preparation interval. */
        TickType_t now = xTaskGetTickCount();
        if ((TickType_t)(now - transfer->scan_tick) >= pdMS_TO_TICKS(STORE_HEARTBEAT_MS))
        {
            err = file_send_checkpoint(transfer, 0);
            if (err) return err;
            transfer->scan_tick = now;
        }
    }
    return TRANSFER_OK;
}

static transfer_error_t _store_verify_prefix(file_transfer_t *transfer)
{
    if (psa_hash_setup(&transfer->hash, PSA_ALG_SHA_256) != PSA_SUCCESS) return TRANSFER_IO;
    transfer->scan_tick = xTaskGetTickCount();
    transfer_error_t err = _store_scan(transfer, &transfer->hash, transfer->offset);
    if (err) return err;
    uint8_t digest[TRANSFER_HASH];
    err = _store_prefix(transfer, digest);
    if (err) return err;
    return memcmp(digest, transfer->prefix, TRANSFER_HASH) ? TRANSFER_INTEGRITY : TRANSFER_OK;
}

transfer_error_t file_store_get(file_transfer_t *transfer)
{
    if (!transfer->resume && !transfer->epoch_matches) return TRANSFER_STALE;
    transfer_error_t err = file_store_path(transfer, false);
    if (err) return err;
    strcpy(transfer->actual, transfer->path);
    struct stat info;
    if (_store_stat(transfer->absolute, &info)) return file_store_error(errno);
    if (!S_ISREG(info.st_mode)) return TRANSFER_INVALID;
    if ((uint64_t)info.st_size != transfer->size) return TRANSFER_STALE;
    transfer->fd = open(transfer->absolute, O_RDONLY);
    if (transfer->fd < 0) return file_store_error(errno);
    err = _store_verify_prefix(transfer);
    if (err) return err;

    /* Keep the prefix state to hash the bytes actually sent a second time. */
    psa_hash_operation_t whole = PSA_HASH_OPERATION_INIT;
    uint8_t digest[TRANSFER_HASH];
    if (psa_hash_clone(&transfer->hash, &whole) != PSA_SUCCESS)
    {
        err = TRANSFER_IO;
        goto exit;
    }
    err = _store_scan(transfer, &whole, transfer->size - transfer->offset);
    if (err) goto exit;
    err = file_store_digest(&whole, digest);
    if (err) goto exit;
    if (transfer->resume && memcmp(digest, transfer->digest, TRANSFER_HASH))
    {
        err = TRANSFER_INTEGRITY;
        goto exit;
    }
    memcpy(transfer->digest, digest, TRANSFER_HASH);
    if (lseek(transfer->fd, transfer->offset, SEEK_SET) < 0) err = file_store_error(errno);
exit:
    (void)psa_hash_abort(&whole);
    return err;
}

static transfer_error_t _store_space(file_transfer_t *transfer, uint64_t needed)
{
    uint64_t total;
    uint64_t available;
    if (sd_storage_service_get_space(&transfer->lease, &total, &available) == ESP_OK &&
            needed > available) return TRANSFER_NO_SPACE;
    return TRANSFER_OK;
}

static transfer_error_t _store_staging(file_transfer_t *transfer, bool cancel)
{
    char *directory = transfer->absolute;
    int length = snprintf(directory, sizeof(transfer->absolute), "%s/%s",
                          transfer->mount, FILE_SERVICE_STAGING_DIR);
    const size_t tail = 1 + 2 * TRANSFER_HASH + sizeof(".part");
    if (length < 0 || (size_t)length + tail > sizeof(transfer->staging))
        return TRANSFER_TOO_LARGE;
    struct stat info;
    if (_store_stat(directory, &info))
    {
        if (errno != ENOENT || cancel) return file_store_error(errno);
        if (!transfer->epoch_matches || transfer->offset) return TRANSFER_STALE;
        transfer_error_t err = _store_space(transfer, transfer->size + RECORD_STRIDE +
                                            sizeof(transfer_record_t));
        if (err) return err;
        if (mkdir(directory, 0700)) return file_store_error(errno);
    }
    else
    {
        if (!S_ISDIR(info.st_mode)) return TRANSFER_DENIED;
        transfer_error_t err = _store_component(transfer->mount, FILE_SERVICE_STAGING_DIR,
                                                sizeof(FILE_SERVICE_STAGING_DIR) - 1);
        if (err) return err;
    }

    transfer_record_t *record = &transfer->record;
    transfer_error_t err = _store_hash(transfer->identity, sizeof(transfer->identity), record->key);
    if (err) return err;
    err = _store_hash(transfer->path, strlen(transfer->path), record->path_hash);
    if (err) return err;
    static const char hex[] = "0123456789abcdef";
    strcpy(transfer->staging, directory);
    char *out = transfer->staging + length;
    *out++ = '/';
    for (size_t i = 0; i < TRANSFER_HASH; ++i)
    {
        *out++ = hex[record->key[i] >> 4];
        *out++ = hex[record->key[i] & 15];
    }
    *out = 0;
    strcpy(transfer->sidecar, transfer->staging);
    strcat(transfer->sidecar, ".meta");
    strcpy(out, ".part");
    return TRANSFER_OK;
}

static transfer_error_t _store_save(file_transfer_t *transfer, uint16_t phase)
{
    transfer_record_t *record = &transfer->record;
    record->phase = phase;
    ++record->sequence;
    transfer_error_t err = _store_hash(record, offsetof(transfer_record_t, checksum),
                                       record->checksum);
    if (err) return err;
    off_t position = (record->sequence & 1U) ? 0 : RECORD_STRIDE;
    if (lseek(transfer->journal, position, SEEK_SET) < 0) return file_store_error(errno);
    ssize_t count = write(transfer->journal, record, sizeof(*record));
    if (count < 0) return file_store_error(errno);
    if ((size_t)count != sizeof(*record)) return TRANSFER_NO_SPACE;
    if (fsync(transfer->journal))
    {
        err = file_store_error(errno);
        /* A failed sync can leave the new slot readable, even after close.
         * Invalidate only that slot so recovery selects the prior record. */
        const uint32_t invalid = 0;
        if (pwrite(transfer->journal, &invalid, sizeof(invalid), position) == sizeof(invalid))
        {
            (void)fsync(transfer->journal);
        }
        return err;
    }
    if (position)
    {
        /* FatFs can clip a seek past EOF when it runs out of clusters. */
        struct stat info;
        if (fstat(transfer->journal, &info)) return file_store_error(errno);
        if (info.st_size < position + (off_t)sizeof(*record)) return TRANSFER_NO_SPACE;
    }
    return TRANSFER_OK;
}

static transfer_error_t _store_load(file_transfer_t *transfer, bool cancel)
{
    transfer->journal = open(transfer->sidecar, O_RDWR);
    if (transfer->journal < 0) return file_store_error(errno);
    struct stat info;
    if (fstat(transfer->journal, &info)) return file_store_error(errno);
    transfer_record_t latest = {0};
    for (unsigned slot = 0; slot < 2; ++slot)
    {
        transfer_record_t record;
        off_t position = slot * RECORD_STRIDE;
        if (info.st_size < position + (off_t)sizeof(record)) continue;
        if (lseek(transfer->journal, position, SEEK_SET) < 0) return file_store_error(errno);
        ssize_t count = read(transfer->journal, &record, sizeof(record));
        if (count < 0) return file_store_error(errno);
        if ((size_t)count != sizeof(record)) return TRANSFER_IO;
        uint8_t digest[TRANSFER_HASH];
        transfer_error_t err = _store_hash(&record, offsetof(transfer_record_t, checksum), digest);
        if (err) return err;
        if (memcmp(digest, record.checksum, TRANSFER_HASH)) continue;
        if (record.sequence > latest.sequence) latest = record;
    }
    if (latest.magic != RECORD_MAGIC || latest.phase < RECORD_PARTIAL ||
            latest.phase > RECORD_COMMITTED || latest.leaf_limit > STORE_LEAF_MAX_BYTES ||
            latest.offset > latest.size || latest.size > UINT32_MAX ||
            memcmp(latest.key, transfer->record.key, TRANSFER_HASH)) return TRANSFER_INTEGRITY;
    if (memcmp(latest.path_hash, transfer->record.path_hash, TRANSFER_HASH))
        return cancel ? TRANSFER_NOT_FOUND : TRANSFER_STALE;
    if (!cancel && (latest.size != transfer->size ||
                    memcmp(latest.digest, transfer->digest, TRANSFER_HASH))) return TRANSFER_STALE;
    transfer->record = latest;
    return TRANSFER_OK;
}

static transfer_error_t _store_create(file_transfer_t *transfer)
{
    struct stat info;
    if (!_store_stat(transfer->staging, &info)) return TRANSFER_INTEGRITY;
    if (errno != ENOENT) return file_store_error(errno);
    transfer->journal = open(transfer->sidecar, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (transfer->journal < 0) return file_store_error(errno);
    transfer_record_t *record = &transfer->record;
    record->magic = RECORD_MAGIC;
    record->size = transfer->size;
    memcpy(record->digest, transfer->digest, TRANSFER_HASH);
    memcpy(record->prefix, transfer->prefix, TRANSFER_HASH);
    /* Allocate both sectors before accepting data, even on a nearly full card. */
    transfer_error_t err = _store_save(transfer, RECORD_PARTIAL);
    if (!err) err = _store_save(transfer, RECORD_PARTIAL);
    if (err)
    {
        (void)close(transfer->journal);
        transfer->journal = -1;
        (void)unlink(transfer->sidecar);
    }
    return err;
}

/* Rebuild each candidate from the requested path and journaled number, including
 * when the suffix grows by a digit or a receipt is replayed after restart. */
static transfer_error_t _store_actual_path(file_transfer_t *transfer)
{
    const char *path = transfer->path;
    if (!transfer->record.suffix)
    {
        strcpy(transfer->actual, path);
        return TRANSFER_OK;
    }

    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    const char *extension = strrchr(name, '.');
    if (!extension || extension == name) extension = name + strlen(name);

    char suffix[sizeof(" (4294967295)")];
    int length = snprintf(suffix, sizeof(suffix), " (%u)", (unsigned)transfer->record.suffix);
    if (length < 0 || (size_t)length >= sizeof(suffix)) return TRANSFER_TOO_LARGE;

    size_t limit = transfer->record.leaf_limit;
    if (!limit) limit = STORE_LEAF_MAX_BYTES;
    size_t tail = length + strlen(extension);
    if (tail >= limit) return TRANSFER_TOO_LARGE;

    size_t stem = extension - name;
    if (stem > limit - tail)
    {
        stem = limit - tail;
        while (((unsigned char)name[stem] & 0xc0) == 0x80) --stem;
        if (!stem) return TRANSFER_TOO_LARGE;
    }
    int kept = (int)(name - path + stem);
    length = snprintf(transfer->actual, sizeof(transfer->actual), "%.*s%s%s",
                      kept, path, suffix, extension);
    if (length < 0 || (size_t)length >= sizeof(transfer->actual)) return TRANSFER_TOO_LARGE;
    return TRANSFER_OK;
}

static transfer_error_t _store_candidate(file_transfer_t *transfer)
{
    transfer_error_t err = _store_actual_path(transfer);
    if (err) return err;
    int length = snprintf(transfer->absolute, sizeof(transfer->absolute), "%s/%s",
                          transfer->mount, transfer->actual);
    if (length < 0 || (size_t)length >= sizeof(transfer->absolute)) return TRANSFER_TOO_LARGE;
    return TRANSFER_OK;
}

static transfer_error_t _store_choose(file_transfer_t *transfer)
{
    for (;;)
    {
        transfer_error_t err = _store_candidate(transfer);
        if (err) return err;
        struct stat info;
        if (_store_stat(transfer->absolute, &info))
            return errno == ENOENT ? TRANSFER_OK : file_store_error(errno);
        ++transfer->record.suffix;
        err = _store_poll(transfer);
        if (err) return err;
    }
}

/* Resolve collisions before allocating any per-transfer files. */
static transfer_error_t _store_destination(file_transfer_t *transfer)
{
    transfer_error_t err = file_store_path(transfer, true);
    if (err) return err;
    /* Save a tighter path budget so remounting cannot change the committed name.
     * The absolute parent still needs a slash and a terminator. */
    size_t room = sizeof(transfer->absolute) - strlen(transfer->absolute) - 2;
    transfer->record.leaf_limit = room < STORE_LEAF_MAX_BYTES ? room : 0;
    transfer->record.suffix = 0;
    return _store_choose(transfer);
}

transfer_error_t file_store_verify(file_transfer_t *transfer, uint64_t size, const uint8_t *expected)
{
    struct stat info;
    if (_store_stat(transfer->absolute, &info)) return file_store_error(errno);
    if (!_store_regular(&info) || (uint64_t)info.st_size != size) return TRANSFER_STALE;
    transfer->fd = open(transfer->absolute, O_RDONLY);
    if (transfer->fd < 0) return file_store_error(errno);
    if (psa_hash_setup(&transfer->hash, PSA_ALG_SHA_256) != PSA_SUCCESS) return TRANSFER_IO;
    transfer->scan_tick = xTaskGetTickCount();
    transfer_error_t err = _store_scan(transfer, &transfer->hash, size);
    if (close(transfer->fd) && !err) err = file_store_error(errno);
    transfer->fd = -1;
    if (err) return err;
    uint8_t digest[TRANSFER_HASH];
    err = file_store_digest(&transfer->hash, digest);
    if (err) return err;
    if (memcmp(digest, expected, TRANSFER_HASH)) return TRANSFER_INTEGRITY;
    return file_store_check(transfer);
}

/* A durable rename intent and missing staging file can mean the reset landed
 * between rename and receipt. Only promote it after rechecking the destination. */
static transfer_error_t _store_recover(file_transfer_t *transfer)
{
    transfer_error_t err = _store_candidate(transfer);
    if (err) return err;
    err = file_store_verify(transfer, transfer->record.size, transfer->record.digest);
    if (err) return err;
    transfer->complete = true;
    return _store_save(transfer, RECORD_COMMITTED);
}

static transfer_error_t _store_resume(file_transfer_t *transfer, bool exists)
{
    transfer_record_t *record = &transfer->record;
    if (transfer->offset > record->offset || (!exists && record->offset)) return TRANSFER_STALE;
    transfer->fd = open(transfer->staging, exists ? O_RDWR : O_RDWR | O_CREAT | O_EXCL, 0600);
    if (transfer->fd < 0) return file_store_error(errno);
    transfer_error_t err = _store_verify_prefix(transfer);
    if (err) return err;
    /* The peer may have missed a checkpoint. Verify both prefixes in one pass. */
    err = _store_scan(transfer, &transfer->hash, record->offset - transfer->offset);
    if (err) return err;
    transfer->offset = record->offset;
    err = _store_prefix(transfer, transfer->prefix);
    if (err) return err;
    if (memcmp(record->prefix, transfer->prefix, TRANSFER_HASH)) return TRANSFER_INTEGRITY;
    struct stat info;
    if (fstat(transfer->fd, &info)) return file_store_error(errno);
    if ((uint64_t)info.st_size > transfer->offset && ftruncate(transfer->fd, transfer->offset))
        return file_store_error(errno);
    return _store_space(transfer, transfer->size - transfer->offset);
}

transfer_error_t file_store_put(file_transfer_t *transfer, bool cancel)
{
    transfer_error_t err = _store_staging(transfer, cancel);
    if (err == TRANSFER_NOT_FOUND && cancel) return TRANSFER_OK;
    if (err) return err;
    struct stat info;
    if (!_store_stat(transfer->sidecar, &info))
    {
        if (!_store_regular(&info)) return TRANSFER_DENIED;
        err = _store_load(transfer, cancel);
        if (cancel && err == TRANSFER_NOT_FOUND) return TRANSFER_OK;
        if (err) return err;
        if (transfer->record.phase == RECORD_COMMITTED)
        {
            transfer->complete = true;
            return _store_actual_path(transfer);
        }
    }
    else
    {
        if (errno != ENOENT) return file_store_error(errno);
        if (cancel) return TRANSFER_OK;
        if (!transfer->epoch_matches || transfer->offset) return TRANSFER_STALE;
        err = _store_destination(transfer);
        if (err) return err;
        err = _store_space(transfer, transfer->size + RECORD_STRIDE + sizeof(transfer_record_t));
        if (err) return err;
        err = _store_create(transfer);
        if (err) return err;
        return _store_resume(transfer, false);
    }

    bool exists = _store_stat(transfer->staging, &info) == 0;
    if (!exists && errno != ENOENT) return file_store_error(errno);
    if (exists && !_store_regular(&info)) return TRANSFER_DENIED;
    if (transfer->record.phase == RECORD_RENAMING)
    {
        if (!exists)
        {
            err = file_store_path(transfer, true);
            if (err) return err;
            return _store_recover(transfer);
        }
        /* The rename never happened. Disarm its intent before cancellation
         * can remove the staging file or a retry can modify its contents. */
        err = _store_save(transfer, RECORD_PARTIAL);
        if (err) return err;
    }
    if (cancel)
    {
        if (close(transfer->journal)) err = file_store_error(errno);
        transfer->journal = -1;
        if (err) return err;
        if (exists && unlink(transfer->staging)) return file_store_error(errno);
        if (unlink(transfer->sidecar)) return file_store_error(errno);
        return TRANSFER_OK;
    }
    err = _store_destination(transfer);
    if (err) return err;
    return _store_resume(transfer, exists);
}

transfer_error_t file_store_checkpoint(file_transfer_t *transfer)
{
    transfer_error_t err = _store_prefix(transfer, transfer->record.prefix);
    if (err) return err;
    if (transfer->offset == transfer->size &&
            memcmp(transfer->record.prefix, transfer->digest, TRANSFER_HASH))
        return TRANSFER_INTEGRITY;
    if (fsync(transfer->fd)) return file_store_error(errno);
    err = file_store_check(transfer);
    if (err) return err;
    transfer->record.offset = transfer->offset;
    return _store_save(transfer, RECORD_PARTIAL);
}

static int _store_publish(const char *staging, const char *destination)
{
#ifdef ESP_PLATFORM
    /* The ESP-IDF FatFs VFS calls f_rename, which refuses FR_EXIST. */
    return rename(staging, destination);
#else
    return renameat2(AT_FDCWD, staging, AT_FDCWD, destination, RENAME_NOREPLACE);
#endif
}

transfer_error_t file_store_commit(file_transfer_t *transfer)
{
    uint8_t digest[TRANSFER_HASH];
    transfer_error_t err = file_store_digest(&transfer->hash, digest);
    if (err) return err;
    if (memcmp(transfer->digest, digest, TRANSFER_HASH)) return TRANSFER_INTEGRITY;
    if (fsync(transfer->fd)) return file_store_error(errno);
    struct stat info;
    if (fstat(transfer->fd, &info)) return file_store_error(errno);
    if ((uint64_t)info.st_size != transfer->size) return TRANSFER_INTEGRITY;
    if (close(transfer->fd)) err = file_store_error(errno);
    transfer->fd = -1;
    if (err) return err;
    /* A disconnect after the rename intent can resume at the verified EOF. */
    transfer->record.offset = transfer->offset;
    memcpy(transfer->record.prefix, digest, TRANSFER_HASH);
    err = file_store_path(transfer, true);
    if (err) return err;
    for (;;)
    {
        err = _store_choose(transfer);
        if (err) return err;
        err = _store_save(transfer, RECORD_RENAMING);
        if (err) return err;
        err = _store_poll(transfer);
        if (err) return err;
        if (!_store_publish(transfer->staging, transfer->absolute)) break;
        if (errno != EEXIST) return file_store_error(errno);
        ++transfer->record.suffix;
    }
    if (sd_storage_service_note_content_change(&transfer->lease) != ESP_OK) return TRANSFER_STALE;
    return _store_save(transfer, RECORD_COMMITTED);
}
