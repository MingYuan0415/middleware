#ifndef __BATTERY_HISTORY_H__
#define __BATTERY_HISTORY_H__

#include "battery_service.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Five-minute bucket number and its last valid reading. */
typedef struct battery_bucket
{
    int32_t number;
    battery_point_t point;
} battery_bucket_t;

/** @brief Daily mode, charging and power statistics. */
typedef struct battery_day_record
{
    int32_t day;
    uint32_t mode_ms[POWER_MODE_COUNT];
    uint32_t charging_ms;
    uint32_t samples;
    uint32_t sum;
    uint32_t power_samples;
    uint64_t power_sum;
    int8_t minimum;
    int8_t maximum;
} battery_day_record_t;

/** @brief Application identifier and daily durations in milliseconds. */
typedef struct battery_app_record
{
    char id[BATTERY_ID_BYTES];
    uint32_t ms[BATTERY_DAYS];
} battery_app_record_t;

/** @brief Persistent payload. No pointers, monotonic timestamps or live app state. */
typedef struct battery_archive
{
    uint32_t version;
    battery_bucket_t buckets[BATTERY_BUCKETS];
    battery_day_record_t days[BATTERY_DAYS];
    battery_app_record_t apps[BATTERY_APPS];
} battery_archive_t;

/** @brief Optional tail of the dated archive, captured before clock sync. */
typedef struct battery_offline
{
    battery_archive_t archive;
    int64_t end_ms;
} battery_offline_t;

/** @brief The optional undated tail leaves the dated-only format readable. */
typedef struct battery_checkpoint
{
    battery_archive_t dated;
    battery_offline_t offline;
} battery_checkpoint_t;

/** @brief The untrusted clock window stays separate until a reliable local time arrives. */
typedef struct battery_history
{
    battery_archive_t saved;
    battery_archive_t relative;
    uint32_t relative_sample_ms[BATTERY_BUCKETS]; /**< Offset within the last undated bucket. */
    int64_t offset_ms;
    int64_t last_ms;
    int64_t charging_until_ms;
    int64_t off_since_ms;
    int64_t started_ms;
    power_mode_t mode;
    char app[BATTERY_ID_BYTES];
    bool dated;
    bool track_apps;
} battery_history_t;

/**
 * @brief Start an empty, undated recording at a monotonic time in milliseconds.
 * @param history History state to initialize.
 * @param now Current monotonic time in milliseconds.
 * @param track_apps Whether to track per-app times.
 */
void battery_history_init(battery_history_t *history, int64_t now, bool track_apps);

/**
 * @brief Validate a storage record after CRC and size checks.
 * @param archive Archive to validate.
 * @return true if the archive is valid, otherwise false.
 */
bool battery_archive_valid(const battery_archive_t *archive);

/**
 * @brief Anchor monotonic time to a trusted local timestamp in milliseconds since 1970.
 * @param history History state to update.
 * @param now Current monotonic time in milliseconds.
 * @param local_ms Trusted local timestamp in milliseconds since 1970.
 */
void battery_history_sync(battery_history_t *history, int64_t now, int64_t local_ms);

/**
 * @brief Account elapsed time, without synthesizing samples.
 * @param history History state to update.
 * @param now Current monotonic time in milliseconds.
 */
void battery_history_advance(battery_history_t *history, int64_t now);

/**
 * @brief Observe one sample at now. Invalid samples break charging attribution.
 * @param history History state to update.
 * @param now Sample time in milliseconds.
 * @param sample Power service snapshot to observe.
 */
void battery_history_sample(battery_history_t *history, int64_t now,
                            const power_service_snapshot_t *sample);

/**
 * @brief Set active, dim or screen-off mode from now.
 * @param history History state to update.
 * @param now Time from which the mode applies, in milliseconds.
 * @param mode Display power mode.
 */
void battery_history_display(battery_history_t *history, int64_t now, power_mode_t mode);

/**
 * @brief Attribute at most the current contiguous off interval to sleep.
 * @param history History state to update.
 * @param now Current time in milliseconds.
 * @param sleep_ms Sleep duration in milliseconds.
 */
void battery_history_sleep(battery_history_t *history, int64_t now, int64_t sleep_ms);

/**
 * @brief Switch the foreground app, including NULL for no app.
 * @param history History state to update.
 * @param now Current time in milliseconds.
 * @param id Application identifier or NULL.
 */
void battery_history_app(battery_history_t *history, int64_t now, const char *id);

/**
 * @brief Disabling per-app tracking also forgets all app times, including stored ones.
 * @param history History state to update.
 * @param now Current time in milliseconds.
 * @param enabled Whether per-app tracking is enabled.
 */
void battery_history_track(battery_history_t *history, int64_t now, bool enabled);

/**
 * @brief Reset both windows, keeping clock and foreground state.
 * @param history History state to reset.
 * @param now Current time in milliseconds.
 */
void battery_history_clear(battery_history_t *history, int64_t now);

/**
 * @brief Return the current window, optionally aggregating all seven days.
 * @param history History state to query.
 * @param now Current time in milliseconds.
 * @param day Day to query or aggregate.
 * @param usage Destination for the usage result.
 */
void battery_history_usage(battery_history_t *history, int64_t now, int day, battery_usage_t *usage);

/**
 * @brief Validate the relative time and the archive of one completed boot.
 * @param offline Offline record to validate.
 * @return true if the offline record is valid, otherwise false.
 */
bool battery_offline_valid(const battery_offline_t *offline);

/**
 * @brief Query the last undated recording without advancing any clock.
 * @param offline Offline record to query.
 * @param day Day to query.
 * @param usage Destination for the usage result.
 */
void battery_offline_usage(const battery_offline_t *offline, int day, battery_usage_t *usage);

#ifdef __cplusplus
}
#endif

#endif
