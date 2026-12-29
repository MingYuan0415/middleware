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
        return compass_sweep_add(sweep, &sample, candidate) ?
               COMPASS_READING_CALIBRATED : COMPASS_READING_CALIBRATING;
    }
    reader->fix = compass_measure(&sample, profile);
    return COMPASS_READING_READY;
}
