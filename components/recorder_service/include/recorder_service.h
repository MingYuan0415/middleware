#ifndef __RECORDER_SERVICE_H__
#define __RECORDER_SERVICE_H__

#include "esp_err.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Bytes reserved for one full backend path, including the terminator. */
#define RECORDER_SERVICE_PATH_BYTES 192U

typedef enum
{
    RECORDER_SERVICE_IDLE = 0,
    RECORDER_SERVICE_RECORDING,
    RECORDER_SERVICE_PAUSED,
    RECORDER_SERVICE_PLAYING,
    RECORDER_SERVICE_ERROR,
} recorder_service_state_t;

typedef struct recorder_service_config
{
    /**
     * @brief Recording directory as a UTF-8 path relative to the volume root.
     *
     * "MicroTech/Recordings", for example. The service resolves the active
     * mount point through sd_storage_service on every use, so a remount to a
     * different path keeps working without reconfiguration.
     */
    const char *directory;
    uint32_t max_duration_seconds;
    uint64_t minimum_free_bytes;
    /**
     * @brief Digital gain applied to captured PCM, 0 through 18 dB.
     *
     * The ES8311 capture path is mono at a fixed analog gain, so a voice memo
     * recorded at arm's length reaches the file at roughly -33 dBFS while the
     * synthesised playback path of the same device runs near full scale. This
     * gain is applied in the capture worker before the samples are stored, so
     * every player sees the same level. Zero keeps the PCM untouched.
     *
     * Steps are rounded down to the 6 dB grid of the hardware; the value also
     * reproduces the mono capture into both stereo slots either way.
     */
    uint8_t input_gain_db;
    /**
     * @brief Capture discarded when a take starts, in milliseconds.
     *
     * Enabling the codec and the power amplifier steps the analog rail, and
     * the first tens of milliseconds of ADC output are that transient rather
     * than the room. Discarding them keeps the click out of the file and the
     * duration, because the capture clock restarts once the window closes.
     * Zero stores the stream from the first block, which is what deterministic
     * tests use.
     */
    uint32_t warmup_ms;
    /**
     * @brief Space excluded from the PCM budget for headers and allocation.
     *
     * A nonzero reserve limits a take to the whole seconds that fit at
     * start time. The stream checks for competing writes every 32 KiB and
     * can finalize a shorter WAV on ENOSPC. Zero keeps the configured
     * duration and admission floor without midstream space checks.
     */
    uint32_t capture_reserve_bytes;
} recorder_service_config_t;

/** @brief Exact storage epoch and full backend path selected from the index. */
typedef struct recorder_service_target
{
    char name[RECORDER_SERVICE_PATH_BYTES]; /**< Full backend UTF-8 path. */
    uint32_t generation; /**< Mount generation of the published metadata. */
    uint32_t revision; /**< Content revision of the published metadata. */
} recorder_service_target_t;
typedef struct recorder_service_snapshot
{
    uint32_t generation;
    uint32_t operation_id;
    bool operation_pending;
    size_t deleted_count; /**< Files removed by this operation, including partial success. */
    recorder_service_state_t state;
    uint32_t duration_ms;
    uint32_t playback_position_ms;
    uint32_t playback_duration_ms;
    uint64_t bytes;
    uint64_t free_bytes;     /**< Remaining bytes when space_valid is true. */
    bool space_valid;        /**< Whether the capacity query succeeded. */
    esp_err_t space_error;   /**< Capacity query error while space_valid is false. */
    bool storage_ready;      /**< Whether a usable volume is mounted. */
    uint32_t storage_generation; /**< Current mount generation. */
    uint32_t content_revision; /**< Current storage content revision. */
    uint32_t index_generation; /**< Published index mount generation. */
    uint32_t index_revision; /**< Published index content revision. */
    bool index_valid; /**< Whether a complete index has been published. */
    size_t file_count; /**< Recordings published in the current index. */
    bool library_truncated; /**< The medium holds more recordings than the index. */
    uint32_t max_duration_ms; /**< Current take limit or idle capacity estimate. */
    bool limit_reached; /**< The stream stopped at its duration or PCM budget. */
    char name[RECORDER_SERVICE_PATH_BYTES]; /**< Full backend path of the file. */
    esp_err_t last_error;
} recorder_service_snapshot_t;

/** @brief Recordings retained by one published index, newest first. */
#define RECORDER_SERVICE_MAX_FILES 32U

/** @brief Largest capture gain recorder_service_config_t.input_gain_db accepts. */
#define RECORDER_SERVICE_MAX_INPUT_GAIN_DB 18U

/** @brief Bounded metadata for one completed WAV recording. */
typedef struct recorder_service_file
{
    recorder_service_target_t target; /**< Target captured with this metadata. */
    uint32_t duration_ms;
    uint64_t bytes;
    bool has_mtime;                     /**< Whether modified time is known. */
    uint32_t modified_epoch_s;          /**< UTC modified time when known. */
} recorder_service_file_t;

/**
 * @brief Check whether a selected target still belongs to the mounted, published index epoch.
 * @param snapshot Latest recorder and storage state.
 * @param target Identity copied from the recording list.
 * @return True when both the mount and the content revision match.
 */
static inline bool recorder_service_target_is_current(const recorder_service_snapshot_t *snapshot,
        const recorder_service_target_t *target)
{
    return snapshot->storage_ready && snapshot->index_valid &&
           target->generation == snapshot->storage_generation &&
           target->revision == snapshot->content_revision &&
           target->generation == snapshot->index_generation &&
           target->revision == snapshot->index_revision;
}

/**
 * @brief Initialize the recorder control service.
 *
 * The service initializes without a mounted card: recording is simply not
 * startable until the volume is ready. The recording directory is prepared by
 * the worker after a successful mount, never during initialization.
 */
esp_err_t recorder_service_init(const recorder_service_config_t *config);
esp_err_t recorder_service_deinit(void);
esp_err_t recorder_service_get_snapshot(recorder_service_snapshot_t *snapshot);
/**
 * @brief Copy cached completed WAV metadata without filesystem I/O.
 *
 * A stale mount/content index returns an empty list and requests an asynchronous
 * worker refresh. Device and host builds share this nonblocking read contract.
 */
esp_err_t recorder_service_list(recorder_service_file_t *files,
                                size_t capacity, size_t *count);
/**
 * @brief Ask the worker to republish a stale index.
 *
 * Non-consuming counterpart of recorder_service_list() for callers that only
 * read snapshot counters. Requests coalesce; a fresh index returns ESP_OK
 * without queueing work.
 */
esp_err_t recorder_service_refresh(void);
bool recorder_service_is_busy(void);
/** @brief Queue a recording command; completion is reported in the snapshot. */
esp_err_t recorder_service_start(void);
esp_err_t recorder_service_pause(void);
esp_err_t recorder_service_resume(void);
esp_err_t recorder_service_stop(void);
/** @brief Queue playback of an exact target; stale epochs fail before open. */
esp_err_t recorder_service_play(const recorder_service_target_t *target);
esp_err_t recorder_service_stop_playback(void);
/** @brief Queue deletion; ESP_OK is admission, not terminal success. */
esp_err_t recorder_service_delete(const recorder_service_target_t *target);
/**
 * @brief Stop playback and delete one selection under a single maintenance lease.
 *
 * The worker checks the original volume version before each removal. It stops
 * at the first error or cancellation and republishes the surviving files once.
 * @param targets Borrowed pointers to distinct targets from one index, copied on admission.
 * @param count Number of targets, from one to RECORDER_SERVICE_MAX_FILES.
 * @param operation_id Receives the accepted operation's nonzero snapshot ID.
 * @return ESP_OK on admission. Read deleted_count and last_error for completion.
 */
esp_err_t recorder_service_delete_batch(const recorder_service_target_t *const *targets,
                                        size_t count, uint32_t *operation_id);
/**
 * @brief Cancel unstarted removals in a pending batch. Stale requests are ignored.
 * @param operation_id Identifier returned by recorder_service_delete_batch().
 */
void recorder_service_cancel_delete_batch(uint32_t operation_id);

#ifdef __cplusplus
}
#endif

#endif /* __RECORDER_SERVICE_H__ */
