#include "compass_service.h"

#include "esp_timer.h"
#include "imu_service.h"
#include "power_service.h"

#include <math.h>
#include <stddef.h>

#define COMPASS_FIELD_MAX_AGE_US 400000LL
#define COMPASS_ACCEL_MAX_AGE_US 150000LL
#define COMPASS_SWEEP_MAX_DPS 125.0F
#define COMPASS_SETTLE_US 100000LL
#define COMPASS_OVERFLOW_GRACE_US 10000000LL

static compass_reading_status_t _compass_pair(power_service_diagnostics_t *field,
        imu_service_snapshot_t *imu, int64_t *now)
{
    if (power_service_get_diagnostics(field) != ESP_OK)
    {
        return COMPASS_READING_UNAVAILABLE;
    }
    if (field->sampled_at_us <= 0 || (!field->valid[0] && !field->valid[1]))
    {
        return COMPASS_READING_NO_FIELD;
    }
    if (imu_service_get_snapshot(imu) != ESP_OK || !imu->valid || imu->sampled_at_us <= 0)
    {
        return COMPASS_READING_NO_ATTITUDE;
    }
    *now = esp_timer_get_time();
    if (*now - imu->sampled_at_us > COMPASS_ACCEL_MAX_AGE_US)
    {
        return COMPASS_READING_NO_ATTITUDE;
    }
    if (field->sampled_at_us > *now || imu->sampled_at_us > *now ||
            *now - field->sampled_at_us > COMPASS_FIELD_MAX_AGE_US)
    {
        return COMPASS_READING_STALE;
    }
    return COMPASS_READING_READY;
}

/* Give the second sensor time to complete its fit. Brief recoveries of
 * individual axes must not restart the window on every rotation. */
static bool _compass_calibrate(compass_reader_t *reader, compass_sweep_t *sweep,
                               const compass_sample_t *sample, compass_profile_t *candidate)
{
    if (compass_sweep_add(sweep, sample, candidate))
    {
        return true;
    }
    compass_profile_t fallback;
    if (!compass_sweep_fallback(sweep, &fallback))
    {
        reader->fallback_deadline_us = 0;
    }
    else if (!reader->fallback_deadline_us)
    {
        reader->fallback_deadline_us = reader->sampled_at_us + COMPASS_OVERFLOW_GRACE_US;
    }
    else if (reader->sampled_at_us >= reader->fallback_deadline_us)
    {
        *candidate = fallback;
        return true;
    }
    return false;
}

compass_reading_status_t compass_service_poll(compass_reader_t *reader,
        const compass_profile_t *profile, compass_sweep_t *sweep, compass_profile_t *candidate)
{
    power_service_diagnostics_t field;
    imu_service_snapshot_t imu;
    int64_t now;
    const compass_reading_status_t status = _compass_pair(&field, &imu, &now);
    if (status != COMPASS_READING_READY)
    {
        /* A transient IMU failure cannot make a consumed calibration pose new. */
        if (sweep == NULL)
        {
            reader->sampled_at_us = 0;
        }
        reader->overflow_mask = 0;
        reader->overflow_since_us = 0;
        return status;
    }
    if (sweep != NULL)
    {
        const imu_service_vector_t *w = &imu.sample.angular_velocity_dps;
        const float speed_squared = w->x * w->x + w->y * w->y + w->z * w->z;
        if (!isfinite(speed_squared) || speed_squared > COMPASS_SWEEP_MAX_DPS * COMPASS_SWEEP_MAX_DPS)
        {
            reader->last_fast_us = now;
        }
        if (imu.sampled_at_us < field.sampled_at_us ||
                (reader->last_fast_us && now - reader->last_fast_us < COMPASS_SETTLE_US))
        {
            return COMPASS_READING_CALIBRATING;
        }
    }
    if (field.sampled_at_us == reader->sampled_at_us)
    {
        return sweep != NULL ? COMPASS_READING_CALIBRATING : COMPASS_READING_READY;
    }
    if (sweep && (reader->overflow_mask != field.overflow_mask ||
                  field.sampled_at_us - reader->sampled_at_us > COMPASS_FIELD_MAX_AGE_US))
    {
        reader->overflow_mask = field.overflow_mask;
        reader->overflow_since_us = field.overflow_mask ? field.sampled_at_us : 0;
    }
    reader->sampled_at_us = field.sampled_at_us;
    const imu_service_vector_t *acc = &imu.sample.acceleration_mps2;
    compass_sample_t sample = {.acceleration = {acc->x, acc->y, acc->z}};
    for (unsigned i = 0U; i < 2U; ++i)
    {
        const float *v = field.field_ut[i];
        sample.field[i] = (compass_vector_t)
        {
            v[0], v[1], v[2]
        };
        sample.valid[i] = field.valid[i];
    }
    if (sweep != NULL)
    {
        sample.overflow_mask = field.overflow_mask;
        if (field.overflow_mask)
        {
            ++reader->overflow_samples;
        }
        return _compass_calibrate(reader, sweep, &sample, candidate) ?
               COMPASS_READING_CALIBRATED : COMPASS_READING_CALIBRATING;
    }
    reader->fix = compass_measure(&sample, profile);
    return COMPASS_READING_READY;
}
