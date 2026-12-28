#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define DBG_TAG "device_link_file"
#include "mt_log.h"

#include "device_link_file.h"
#include "esp_heap_caps.h"
#include "file_transfer_store.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define FILE_IDLE_MS 60000U
#define FILE_HEAP (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

static device_link_file_config_t s_config;

typedef enum file_opcode
{
    FILE_LIST = 1,
    FILE_STAT,
    FILE_PUT,
    FILE_GET,
    FILE_READY,
    FILE_DATA,
    FILE_CHECKPOINT,
    FILE_FINISH,
    FILE_COMPLETE,
    FILE_CANCEL,
    FILE_ERROR,
    FILE_WALLPAPER_INFO,
    FILE_WALLPAPER_PREPARE,
    FILE_WALLPAPER_APPLY,
    FILE_WALLPAPER_RESET,
} file_opcode_t;

static uint64_t _file_decode(const uint8_t *bytes, size_t count)
{
    uint64_t value = 0;
    while (count) value = (value << 8) | bytes[--count];
    return value;
}

static void _file_encode(uint8_t *bytes, uint64_t value, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        bytes[i] = (uint8_t)value;
        value >>= 8;
    }
}

static size_t _file_string(uint8_t *bytes, const char *path)
{
    size_t length = strlen(path);
    _file_encode(bytes, length, 2);
    memcpy(bytes + 2, path, length);
    return length + 2;
}

static transfer_error_t _file_send(file_transfer_t *transfer, file_opcode_t opcode, size_t size)
{
    _file_encode(transfer->frame, size + 1, 2);
    transfer->frame[2] = opcode;
    if (device_stream_write(transfer->stream, transfer->frame, size + 3, FILE_IDLE_MS) != ESP_OK)
        return TRANSFER_CLOSED;
    return TRANSFER_OK;
}

transfer_error_t file_send_checkpoint(file_transfer_t *transfer, uint64_t offset)
{
    _file_encode(transfer->frame + 3, offset, 8);
    return _file_send(transfer, FILE_CHECKPOINT, 8);
}

static transfer_error_t _file_read(file_transfer_t *transfer, uint8_t *bytes, size_t size)
{
    if (transfer->lookahead)
    {
        *bytes++ = transfer->pending;
        transfer->lookahead = false;
        --size;
    }
    while (size)
    {
        size_t count = 0;
        if (device_stream_read(transfer->stream, bytes, size, &count, FILE_IDLE_MS) != ESP_OK ||
                !count)
            return TRANSFER_CLOSED;
        bytes += count;
        size -= count;
    }
    return TRANSFER_OK;
}

static transfer_error_t _file_receive(file_transfer_t *transfer, size_t *size)
{
    transfer_error_t err = _file_read(transfer, transfer->frame, 2);
    if (err) return err;
    size_t length = _file_decode(transfer->frame, 2);
    if (!length || length > TRANSFER_PAYLOAD + 1) return TRANSFER_INVALID;
    *size = length - 1;
    err = _file_read(transfer, transfer->frame + 2, length);
    if (err) return err;
    if (transfer->frame[2] == FILE_ERROR)
    {
        if (*size != 1 || !transfer->frame[3] || transfer->frame[3] > TRANSFER_NO_MEMORY)
            return TRANSFER_INVALID;
        return TRANSFER_PEER_ERROR;
    }
    return TRANSFER_OK;
}

static transfer_error_t _file_entry(file_transfer_t *transfer, const char *name,
                                    uint8_t kind, uint64_t size, uint32_t modified)
{
    uint8_t *payload = transfer->frame + 3;
    payload[0] = kind;
    _file_encode(payload + 1, size, 8);
    _file_encode(payload + 9, modified, 4);
    return _file_send(transfer, FILE_STAT, 13 + _file_string(payload + 13, name));
}

static transfer_error_t _file_list(file_transfer_t *transfer, uint32_t session)
{
    file_service_batch_t *batch = heap_caps_malloc(sizeof(*batch), FILE_HEAP);
    if (!batch) return TRANSFER_NO_MEMORY;
    file_service_cursor_t next;
    transfer_error_t err = TRANSFER_IO;
    if (file_service_session_get_batch(session, batch) != ESP_OK ||
            file_service_session_get_cursor(session, &next) != ESP_OK) goto exit;

    uint64_t total = 0;
    uint64_t available = 0;
    (void)sd_storage_service_get_space(&transfer->lease, &total, &available);
    err = file_store_check(transfer);
    if (err) goto exit;
    /* The directory may contain names the peer cannot address. Keep the
     * service cursor, but count only representable entries on this page. */
    uint8_t visible[FILE_SERVICE_BATCH_ENTRIES];
    size_t count = 0;
    for (size_t i = 0; i < batch->count; ++i)
    {
        int length = snprintf(transfer->actual, sizeof(transfer->actual), "%s%s%s",
                              transfer->path, transfer->path[0] ? "/" : "", batch->entries[i].name);
        if (length > 0 && (size_t)length < sizeof(transfer->actual) &&
                file_service_check_relative(transfer->actual) == ESP_OK)
        {
            visible[count++] = i;
        }
    }
    uint8_t *payload = transfer->frame + 3;
    _file_encode(payload, batch->generation, 4);
    _file_encode(payload + 4, batch->revision, 4);
    _file_encode(payload + 8, batch->has_more ? next.offset : 0, 8);
    payload[16] = batch->has_more ? (next.files_pass ? 2 : 1) : 0;
    _file_encode(payload + 17, total, 8);
    _file_encode(payload + 25, available, 8);
    payload[33] = count;
    err = _file_send(transfer, FILE_LIST, 34);
    for (size_t i = 0; !err && i < count; ++i)
    {
        const file_service_entry_t *entry = &batch->entries[visible[i]];
        err = _file_entry(transfer, entry->name, entry->kind, entry->size_bytes,
                          entry->has_mtime ? entry->modified_epoch_s : 0);
    }
exit:
    heap_caps_free(batch);
    return err;
}

static transfer_error_t _file_stat(file_transfer_t *transfer, uint32_t session)
{
    file_service_detail_t *detail = heap_caps_malloc(sizeof(*detail), FILE_HEAP);
    if (!detail) return TRANSFER_NO_MEMORY;
    transfer_error_t err = TRANSFER_IO;
    if (file_service_session_get_detail(session, detail) == ESP_OK)
        err = _file_entry(transfer, detail->name, detail->kind, detail->size_bytes,
                          detail->has_mtime ? detail->modified_epoch_s : 0);
    heap_caps_free(detail);
    return err;
}

static transfer_error_t _file_browse(file_transfer_t *transfer, file_service_cursor_t *cursor)
{
    transfer_error_t err = file_store_path(transfer, false);
    if (err) return err;
    uint32_t session;
    if (file_service_session_open(&session) != ESP_OK) return TRANSFER_BUSY;
    file_service_result_t result = {0};
    esp_err_t status;
    if (cursor)
        status = file_service_session_list(session, transfer->path, cursor, &result);
    else
    {
        file_service_target_t *target = heap_caps_malloc(sizeof(*target), FILE_HEAP);
        if (!target)
        {
            err = TRANSFER_NO_MEMORY;
            goto exit;
        }
        strcpy(target->relative_path, transfer->path);
        target->generation = transfer->lease.generation;
        target->revision = transfer->revision;
        status = file_service_session_detail(session, target, &result);
        heap_caps_free(target);
    }
    while (status == ESP_OK && result.state < FILE_SERVICE_RESULT_DONE)
    {
        vTaskDelay(1);
        status = file_service_session_get_result(session, &result);
    }
    if (status != ESP_OK || result.state != FILE_SERVICE_RESULT_DONE)
        err = file_store_reason(result.reason);
    else
        err = cursor ? _file_list(transfer, session) : _file_stat(transfer, session);
exit:
    (void)file_service_session_close(session);
    return err;
}

static transfer_error_t _file_ready(file_transfer_t *transfer)
{
    uint8_t *payload = transfer->frame + 3;
    _file_encode(payload, transfer->size, 8);
    _file_encode(payload + 8, transfer->offset, 8);
    memcpy(payload + 16, transfer->digest, TRANSFER_HASH);
    memcpy(payload + 48, transfer->prefix, TRANSFER_HASH);
    const transfer_error_t err = _file_send(transfer, FILE_READY, 80 + _file_string(payload + 80, transfer->actual));
    if (!err)
    {
        transfer->ready_tick = xTaskGetTickCount();
        transfer->ready_sent = true;
    }
    return err;
}

static size_t _file_remaining(const file_transfer_t *transfer)
{
    size_t boundary = TRANSFER_BLOCK - transfer->offset % TRANSFER_BLOCK;
    uint64_t left = transfer->size - transfer->offset;
    return left < boundary ? (size_t)left : boundary;
}

static transfer_error_t _file_download(file_transfer_t *transfer)
{
    transfer_error_t err = file_store_get(transfer);
    if (err) return err;
    err = _file_ready(transfer);
    if (err) return err;
    uint8_t *payload = transfer->frame + 3;
    size_t size;
    while (transfer->offset < transfer->size)
    {
        err = file_store_check(transfer);
        if (err) return err;
        size_t remaining = _file_remaining(transfer);
        size_t chunk = remaining < TRANSFER_PAYLOAD ? remaining : TRANSFER_PAYLOAD;
        ssize_t count = read(transfer->fd, payload, chunk);
        if (count < 0) return file_store_error(errno);
        if (!count) return TRANSFER_STALE;
        if (psa_hash_update(&transfer->hash, payload, count) != PSA_SUCCESS) return TRANSFER_IO;
        err = _file_send(transfer, FILE_DATA, count);
        if (err) return err;
        transfer->summary_bytes += (uint64_t)count;
        transfer->offset += count;
        if (transfer->offset % TRANSFER_BLOCK == 0)
        {
            err = _file_receive(transfer, &size);
            if (err) return err;
            if (transfer->frame[2] != FILE_CHECKPOINT || size != 8 ||
                    _file_decode(payload, 8) != transfer->offset) return TRANSFER_INVALID;
        }
    }
    err = file_store_check(transfer);
    if (err) return err;
    err = file_store_digest(&transfer->hash, payload);
    if (err) return err;
    if (memcmp(payload, transfer->digest, TRANSFER_HASH)) return TRANSFER_STALE;
    err = _file_send(transfer, FILE_FINISH, TRANSFER_HASH);
    if (err) return err;
    err = _file_receive(transfer, &size);
    if (err) return err;
    size_t length = strlen(transfer->path);
    if (transfer->frame[2] != FILE_COMPLETE || size != length + 2 ||
            _file_decode(payload, 2) != length || memcmp(payload + 2, transfer->path, length))
        return TRANSFER_INVALID;
    return TRANSFER_OK;
}

static transfer_error_t _file_upload(file_transfer_t *transfer)
{
    transfer_error_t err = _file_ready(transfer);
    if (err) return err;
    const uint64_t ready_offset = transfer->offset;
    uint8_t *payload = transfer->frame + 3;
    for (;;)
    {
        size_t size;
        err = _file_receive(transfer, &size);
        /* Only complete, written and hashed DATA frames advance offset.
         * Save a dirty prefix once while the descriptor and lease are live. */
        if (err == TRANSFER_CLOSED && transfer->offset > transfer->record.offset &&
                file_store_check(transfer) == TRANSFER_OK)
        {
            (void)file_store_checkpoint(transfer);
        }
        if (err) return err;
        err = file_store_check(transfer);
        if (err) return err;
        if (transfer->frame[2] == FILE_CHECKPOINT && transfer->offset == ready_offset &&
                size == 8 && _file_decode(payload, 8) == 0)
            continue;
        if (transfer->frame[2] == FILE_FINISH)
        {
            if (size != TRANSFER_HASH) return TRANSFER_INVALID;
            if (transfer->offset != transfer->size || memcmp(payload, transfer->digest, size))
                return TRANSFER_INTEGRITY;
            return file_store_commit(transfer);
        }
        if (transfer->frame[2] != FILE_DATA || !size || size > _file_remaining(transfer))
            return TRANSFER_INVALID;
        ssize_t count = write(transfer->fd, payload, size);
        if (count < 0) return file_store_error(errno);
        if ((size_t)count != size) return TRANSFER_NO_SPACE;
        if (psa_hash_update(&transfer->hash, payload, size) != PSA_SUCCESS) return TRANSFER_IO;
        transfer->summary_bytes += (uint64_t)size;
        transfer->offset += size;
        if (transfer->offset % TRANSFER_BLOCK == 0)
        {
            err = file_store_checkpoint(transfer);
            if (err) return err;
            err = file_send_checkpoint(transfer, transfer->offset);
            if (err) return err;
        }
    }
}

static transfer_error_t _file_transfer_fields(file_transfer_t *transfer, const uint8_t *bytes,
        size_t size, bool download)
{
    static const uint8_t zero_digest[TRANSFER_HASH] = {0};
    static const uint8_t empty_hash[TRANSFER_HASH] =
    {
        0xe3, 0xb0, 0xc4, 0x42, 0x98, 0xfc, 0x1c, 0x14,
        0x9a, 0xfb, 0xf4, 0xc8, 0x99, 0x6f, 0xb9, 0x24,
        0x27, 0xae, 0x41, 0xe4, 0x64, 0x9b, 0x93, 0x4c,
        0xa4, 0x95, 0x99, 0x1b, 0x78, 0x52, 0xb8, 0x55
    };
    if (size != 89 || bytes[8] > 1) return TRANSFER_INVALID;
    transfer->resume = bytes[8];
    transfer->size = _file_decode(bytes + 9, 8);
    memcpy(transfer->digest, bytes + 17, TRANSFER_HASH);
    transfer->offset = _file_decode(bytes + 49, 8);
    memcpy(transfer->prefix, bytes + 57, TRANSFER_HASH);
    if (transfer->size > UINT32_MAX || (sizeof(off_t) == 4 && transfer->size > INT32_MAX))
        return TRANSFER_TOO_LARGE;
    if (transfer->offset > transfer->size) return TRANSFER_INVALID;
    if (!transfer->offset && memcmp(transfer->prefix, empty_hash, TRANSFER_HASH))
        return TRANSFER_INVALID;
    if (!transfer->resume)
    {
        if (transfer->offset) return TRANSFER_INVALID;
        if (download && memcmp(transfer->digest, zero_digest, TRANSFER_HASH))
            return TRANSFER_INVALID;
    }
    return TRANSFER_OK;
}

static transfer_error_t _file_acquire(file_transfer_t *transfer)
{
    esp_err_t acquired = sd_storage_service_usage_acquire(SD_STORAGE_SERVICE_USAGE_ACCESS,
        &transfer->lease);
    sd_storage_service_snapshot_t storage;
    if (sd_storage_service_get_snapshot(&storage) != ESP_OK) return TRANSFER_UNAVAILABLE;
    if (storage.faulted) return TRANSFER_IO;
    if (!storage.mounted) return TRANSFER_UNAVAILABLE;
    if (acquired != ESP_OK) return TRANSFER_BUSY;
    if (transfer->lease.generation != storage.generation) return TRANSFER_STALE;
    if (!transfer->browse && storage.session_users) return TRANSFER_BUSY;
    transfer->mount = storage.mount_path;
    transfer->revision = storage.revision;
    return TRANSFER_OK;
}

static transfer_error_t _file_wallpaper_error(esp_err_t result)
{
    switch (result)
    {
    case ESP_OK:
        return TRANSFER_OK;
    case ESP_ERR_NO_MEM:
        return TRANSFER_NO_MEMORY;
    case ESP_ERR_INVALID_STATE:
    case ESP_ERR_TIMEOUT:
        return TRANSFER_BUSY;
    case ESP_ERR_NOT_FOUND:
        return TRANSFER_NOT_FOUND;
    case ESP_ERR_INVALID_SIZE:
    case ESP_ERR_INVALID_ARG:
    case ESP_ERR_NOT_SUPPORTED:
        return TRANSFER_INVALID;
    default:
        return TRANSFER_IO;
    }
}

static transfer_error_t _file_wallpaper_info(file_transfer_t *transfer)
{
    device_link_wallpaper_info_t info = {0};
    esp_err_t result = s_config.wallpaper_info(&info);
    if (result != ESP_OK) return _file_wallpaper_error(result);
    if (!info.width || !info.height) return TRANSFER_UNAVAILABLE;
    sd_storage_service_snapshot_t storage;
    uint8_t *payload = transfer->frame + 3;
    _file_encode(payload, info.width, 2);
    _file_encode(payload + 2, info.height, 2);
    payload[4] = info.active;
    payload[5] = sd_storage_service_get_snapshot(&storage) == ESP_OK &&
                 storage.mounted && !storage.faulted;
    return _file_send(transfer, FILE_WALLPAPER_INFO, 6 + _file_string(payload + 6, info.filename));
}

static transfer_error_t _file_wallpaper(file_transfer_t *transfer, file_opcode_t opcode, size_t size)
{
    if (opcode != FILE_WALLPAPER_APPLY && size) return TRANSFER_INVALID;
    if (opcode == FILE_WALLPAPER_INFO) return _file_wallpaper_info(transfer);
    if (opcode == FILE_WALLPAPER_RESET)
    {
        esp_err_t result = s_config.wallpaper_apply("", 0, 0);
        if (result != ESP_OK) return _file_wallpaper_error(result);
        return _file_send(transfer, opcode, 0);
    }

    uint8_t *payload = transfer->frame + 3;
    transfer_error_t err = _file_acquire(transfer);
    if (err) return err;
    if (opcode == FILE_WALLPAPER_PREPARE)
    {
        err = file_store_prepare_dcim(transfer);
        if (err) return err;
        _file_encode(payload, transfer->lease.generation, 4);
        _file_encode(payload + 4, transfer->revision, 4);
        return _file_send(transfer, opcode, 8);
    }

    if (size < 2) return TRANSFER_INVALID;
    const size_t length = _file_decode(payload, 2);
    if (size != 2 + length + 8 + TRANSFER_HASH || length <= 5 || length > 5 + 255 ||
            memcmp(payload + 2, "DCIM/", 5) || memchr(payload + 2, 0, length))
        return TRANSFER_INVALID;
    memcpy(transfer->path, payload + 2, length);
    transfer->path[length] = 0;
    const char *name = transfer->path + 5;
    if (*name == '.' || strchr(name, '/') || file_service_check_relative(transfer->path) != ESP_OK)
        return TRANSFER_INVALID;
    transfer->size = _file_decode(payload + 2 + length, 8);
    if (!transfer->size) return TRANSFER_INVALID;
    if (transfer->size > 4U * 1024U * 1024U) return TRANSFER_TOO_LARGE;
    memcpy(transfer->digest, payload + 2 + length + 8, TRANSFER_HASH);
    err = file_store_path(transfer, false);
    if (err) return err;
    if (psa_crypto_init() != PSA_SUCCESS) return TRANSFER_IO;
    err = file_store_verify(transfer, transfer->size, transfer->digest);
    if (err) return err;
    esp_err_t result = s_config.wallpaper_apply(name, transfer->lease.generation,
        transfer->revision);
    if (result != ESP_OK) return _file_wallpaper_error(result);
    return _file_send(transfer, opcode, 0);
}

static transfer_error_t _file_request(file_transfer_t *transfer, size_t size)
{
    const uint8_t opcode = transfer->frame[2];
    if (opcode >= FILE_WALLPAPER_INFO && opcode <= FILE_WALLPAPER_RESET)
        return _file_wallpaper(transfer, opcode, size);
    const bool browse = opcode == FILE_LIST || opcode == FILE_STAT;
    transfer->browse = browse;
    const bool cancel = opcode == FILE_CANCEL;
    if (!browse && !cancel && opcode != FILE_GET && opcode != FILE_PUT) return TRANSFER_INVALID;
    const uint8_t *bytes = transfer->frame + 3;
    if (!browse)
    {
        if (size < 16) return TRANSFER_INVALID;
        memcpy(transfer->identity + 16, bytes, 16);
        bytes += 16;
        size -= 16;
    }
    if (size < 2) return TRANSFER_INVALID;
    size_t length = _file_decode(bytes, 2);
    bytes += 2;
    size -= 2;
    if (length > size || (!length && opcode != FILE_LIST) || memchr(bytes, 0, length))
        return TRANSFER_INVALID;
    if (length >= sizeof(transfer->path)) return TRANSFER_TOO_LARGE;
    memcpy(transfer->path, bytes, length);
    transfer->path[length] = 0;
    esp_err_t valid = file_service_check_relative(transfer->path);
    if (valid != ESP_OK)
        return valid == ESP_ERR_INVALID_SIZE ? TRANSFER_TOO_LARGE : TRANSFER_INVALID;
    bytes += length;
    size -= length;
    file_service_cursor_t cursor = {0};
    if (opcode == FILE_LIST)
    {
        if (size != 17 || bytes[16] > 2 || _file_decode(bytes + 8, 8) > LONG_MAX)
            return TRANSFER_INVALID;
        cursor.generation = _file_decode(bytes, 4);
        cursor.revision = _file_decode(bytes + 4, 4);
        cursor.offset = _file_decode(bytes + 8, 8);
        cursor.valid = bytes[16] != 0;
        cursor.files_pass = bytes[16] == 2;
        if (!cursor.valid && (cursor.generation || cursor.revision || cursor.offset))
            return TRANSFER_INVALID;
#ifdef ESP_PLATFORM
        /* FatFs seekdir replays entries even beyond EOF. */
        if (cursor.offset > 65536) return TRANSFER_INVALID;
#endif
    }
    else if (browse || cancel)
    {
        if (size) return TRANSFER_INVALID;
    }
    else
    {
        transfer_error_t err = _file_transfer_fields(transfer, bytes, size, opcode == FILE_GET);
        if (err) return err;
    }

    transfer_error_t err = _file_acquire(transfer);
    if (err) return err;
    if (browse)
    {
        if (cursor.valid && (cursor.generation != transfer->lease.generation ||
                             cursor.revision != transfer->revision)) return TRANSFER_STALE;
        return _file_browse(transfer, opcode == FILE_LIST ? &cursor : NULL);
    }

    if (!cancel)
    {
        transfer->epoch_matches = _file_decode(bytes, 4) == transfer->lease.generation &&
                                  _file_decode(bytes + 4, 4) == transfer->revision;
    }
    if (psa_crypto_init() != PSA_SUCCESS) return TRANSFER_IO;
    if (opcode == FILE_GET) return _file_download(transfer);
    err = file_store_put(transfer, cancel);
    if (err) return err;
    if (!transfer->complete)
    {
        if (cancel) return _file_send(transfer, FILE_CANCEL, 0);
        err = _file_upload(transfer);
        if (err) return err;
    }
    return _file_send(transfer, FILE_COMPLETE, _file_string(transfer->frame + 3, transfer->actual));
}

static void _file_log_summary(uint8_t opcode, uint64_t bytes, uint64_t elapsed_ms, transfer_error_t err)
{
    if (opcode == FILE_GET || opcode == FILE_PUT)
    {
        LOG_I("file summary op=%s bytes=%llu elapsed_ms=%llu bytes_per_sec=%llu outcome=%d",
              opcode == FILE_GET ? "get" : "put", (unsigned long long)bytes,
              (unsigned long long)elapsed_ms, (unsigned long long)(elapsed_ms ? bytes * 1000U / elapsed_ms : 0),
              (int)err);
    }
}

static void _file_handler(device_stream_t *stream, const uint8_t binding_id[16], void *ctx)
{
    (void)ctx;
    bool admitted = file_service_transfer_begin() == ESP_OK;
    file_transfer_t *transfer = NULL;
    transfer_error_t err = TRANSFER_BUSY;
    uint8_t opcode = 0;
    uint64_t elapsed_ms = 0;
    uint64_t summary_bytes = 0;
    if (!admitted) goto exit;
    if (s_config.activity) s_config.activity(true);
    transfer = heap_caps_malloc(sizeof(*transfer), FILE_HEAP);
    if (!transfer)
    {
        err = TRANSFER_NO_MEMORY;
        goto exit;
    }
    memset(transfer, 0, sizeof(*transfer));
    transfer->stream = stream;
    transfer->fd = -1;
    transfer->journal = -1;
    memcpy(transfer->identity, binding_id, 16);
    size_t size;
    err = _file_receive(transfer, &size);
    if (!err)
    {
        opcode = transfer->frame[2];
        err = _file_request(transfer, size);
    }
exit:
    if (transfer)
    {
        summary_bytes = transfer->summary_bytes;
        if (transfer->ready_sent)
        {
            /* Unsigned tick subtraction stays correct across counter wrap. */
            elapsed_ms = (uint64_t)(xTaskGetTickCount() - transfer->ready_tick) * 1000U /
                         configTICK_RATE_HZ;
        }
        if (transfer->fd >= 0)
        {
            (void)close(transfer->fd);
        }
        if (transfer->journal >= 0)
        {
            (void)close(transfer->journal);
        }
        (void)psa_hash_abort(&transfer->hash);
        if (transfer->lease.token)
        {
            (void)sd_storage_service_usage_release(&transfer->lease);
        }
        heap_caps_free(transfer);
    }
    if (err == TRANSFER_CLOSED || err == TRANSFER_PEER_ERROR)
        device_stream_close(stream);
    else if (err)
    {
        const uint8_t response[] = {2, 0, FILE_ERROR, err};
        if (device_stream_write(stream, response, sizeof(response), FILE_IDLE_MS) != ESP_OK)
            device_stream_close(stream);
    }
    if (admitted)
    {
        file_service_transfer_end();
        if (s_config.activity) s_config.activity(false);
    }
    /* Release storage and finish the protocol response before serial I/O. */
    _file_log_summary(opcode, summary_bytes, elapsed_ms, err);
}

esp_err_t device_link_file_register(const device_link_file_config_t *config)
{
    if (config)
    {
        if (!config->wallpaper_info || !config->wallpaper_apply) return ESP_ERR_INVALID_ARG;
        const esp_err_t err = device_stream_set_file_handler(_file_handler, NULL);
        if (err == ESP_OK) s_config = *config;
        return err;
    }

    /* Host shutdown wakes stream I/O before the worker releases its SD
     * handles. Keep file_service alive through that last callback. */
    TickType_t start = xTaskGetTickCount();
    esp_err_t err;
    while ((err = device_stream_set_file_handler(NULL, NULL)) == ESP_ERR_INVALID_STATE)
    {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(5000U)) return ESP_ERR_TIMEOUT;
        vTaskDelay(1);
    }
    if (err == ESP_OK) memset(&s_config, 0, sizeof(s_config));
    return err;
}
