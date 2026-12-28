#ifndef __FILE_TRANSFER_STORE_H__
#define __FILE_TRANSFER_STORE_H__

#include <stdbool.h>
#include <stdint.h>
#include "device_stream.h"
#include "file_service.h"
#include "freertos/FreeRTOS.h"
#include "psa/crypto.h"
#include "sd_storage_service.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TRANSFER_BLOCK 262144U
#define TRANSFER_PAYLOAD 4096U
#define TRANSFER_HASH 32U

typedef enum transfer_error
{
    TRANSFER_OK,
    TRANSFER_INVALID,
    TRANSFER_UNAVAILABLE,
    TRANSFER_BUSY,
    TRANSFER_STALE,
    TRANSFER_NOT_FOUND,
    TRANSFER_NO_SPACE,
    TRANSFER_IO,
    TRANSFER_INTEGRITY,
    TRANSFER_DENIED,
    TRANSFER_TOO_LARGE,
    TRANSFER_CANCELLED,
    TRANSFER_NO_MEMORY,
    TRANSFER_CLOSED,
    TRANSFER_PEER_ERROR,
} transfer_error_t;

/* Fixed little-endian SD record. Each slot occupies a separate sector. */
typedef struct transfer_record
{
    uint32_t magic;
    uint32_t sequence;
    uint16_t phase;
    /* Previously the zero high half of phase. Zero means the full FAT name limit. */
    uint16_t leaf_limit;
    uint32_t suffix;
    uint64_t size;
    uint64_t offset;
    uint8_t key[TRANSFER_HASH];
    uint8_t path_hash[TRANSFER_HASH];
    uint8_t digest[TRANSFER_HASH];
    uint8_t prefix[TRANSFER_HASH];
    uint8_t checksum[TRANSFER_HASH];
} transfer_record_t;

typedef struct file_transfer
{
    device_stream_t *stream;
    sd_storage_service_usage_t lease;
    const char *mount;
    uint32_t revision;
    bool browse;
    bool epoch_matches;
    bool resume;
    bool complete;
    bool lookahead;
    uint8_t pending;
    uint8_t identity[32];
    char path[FILE_SERVICE_PATH_BYTES];
    uint64_t size;
    uint64_t offset;
    uint8_t digest[TRANSFER_HASH];
    uint8_t prefix[TRANSFER_HASH];
    psa_hash_operation_t hash;
    TickType_t scan_tick;
    TickType_t ready_tick;
    uint64_t summary_bytes;
    bool ready_sent;
    int fd;
    int journal;
    transfer_record_t record;
    char staging[160];
    char sidecar[160];
    char actual[FILE_SERVICE_PATH_BYTES];
    char absolute[FILE_SERVICE_PATH_BYTES];
    uint8_t frame[3 + TRANSFER_PAYLOAD];
} file_transfer_t;

transfer_error_t file_send_checkpoint(file_transfer_t *transfer, uint64_t offset);
transfer_error_t file_store_reason(file_service_error_reason_t reason);
transfer_error_t file_store_error(int error);
transfer_error_t file_store_check(file_transfer_t *transfer);
transfer_error_t file_store_path(file_transfer_t *transfer, bool parent);
transfer_error_t file_store_prepare_dcim(file_transfer_t *transfer);
transfer_error_t file_store_verify(file_transfer_t *transfer, uint64_t size, const uint8_t *expected);
transfer_error_t file_store_get(file_transfer_t *transfer);
transfer_error_t file_store_put(file_transfer_t *transfer, bool cancel);
transfer_error_t file_store_checkpoint(file_transfer_t *transfer);
transfer_error_t file_store_commit(file_transfer_t *transfer);
transfer_error_t file_store_digest(psa_hash_operation_t *hash, uint8_t *digest);

#ifdef __cplusplus
}
#endif

#endif /* __FILE_TRANSFER_STORE_H__ */
