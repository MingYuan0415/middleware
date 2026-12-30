#ifndef __COMPASS_SERVICE_H__
#define __COMPASS_SERVICE_H__

#include "compass_math.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Outcome of pairing a magnetic observation and an IMU sample. */
typedef enum
{
    COMPASS_READING_READY,
    COMPASS_READING_UNAVAILABLE,
    COMPASS_READING_NO_FIELD,
    COMPASS_READING_NO_ATTITUDE,
    COMPASS_READING_STALE,
    COMPASS_READING_CALIBRATING,
    COMPASS_READING_CALIBRATED,
} compass_reading_status_t;

/** @brief Caller-owned state for one continuous reading or calibration session. */
typedef struct compass_reader
{
    compass_fix_t fix; /**< Current bearing and quality when COMPASS_READING_READY. */
    int64_t sampled_at_us; /**< Last consumed magnetic observation. */
    int64_t overflow_since_us; /**< Start of continuous overflow on the same sensor. */
    int64_t fallback_deadline_us; /**< End of the recovery window after a single fit passes. */
    uint32_t overflow_samples; /**< Fresh observations with a raw overflow. */
    uint8_t overflow_mask; /**< Probes currently reporting raw overflow. */
    int64_t last_fast_us; /**< Last rapid turn during calibration, or zero. */
} compass_reader_t;

/**
 * @brief Pair cached sensor data and update a bearing or a six-face calibration.
 *
 * Polling performs no device I/O. A sweep skips rapid motion and waits for an
 * IMU sample at least as recent as the field before accepting the next pose.
 * @param reader Zero-initialized state. Reset when changing the profile or sweep.
 * @param profile Stored corrections for normal readings, or NULL before calibration.
 * @param sweep Calibration workspace, or NULL to update the bearing.
 * @param candidate Receives fitted corrections on completion. Required with a sweep.
 * @return Reading status. Only COMPASS_READING_CALIBRATED publishes a candidate.
 */
compass_reading_status_t compass_service_poll(compass_reader_t *reader,
        const compass_profile_t *profile, compass_sweep_t *sweep, compass_profile_t *candidate);

#ifdef __cplusplus
}
#endif

#endif /* __COMPASS_SERVICE_H__ */
