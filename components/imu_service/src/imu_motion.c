#include "imu_motion.h"

#include <math.h>

/* A flip requires a settled face-up position first. A short interval in
 * between accommodates the edge-on part of the rotation. */
static bool _flip(imu_motion_detector_t *d, int64_t now, float x, float y, float z)
{
    const float norm2 = x * x + y * y + z * z;
    int position = 0;
    if (norm2 >= 64.0f && norm2 <= 144.0f && fabsf(z) >= 8.0f && x * x + y * y < 25.0f)
    {
        position = z > 0 ? 1 : -1;
    }
    if (position != d->position)
    {
        d->position = position;
        d->position_since = now;
    }

    const int64_t duration = now - d->position_since;
    if (position == 1 && duration >= 150000)
    {
        d->armed_until = now + 2500000;
    }
    if (position == -1 && now < d->armed_until && duration >= 550000)
    {
        d->armed_until = 0;
        return true;
    }
    return false;
}

static bool _shake(imu_motion_detector_t *d, int64_t now, float x, float y, float z)
{
    if (now < d->cooldown_until || now - d->impulse_us < 35000)
    {
        return false;
    }
    float peak = x;
    int axis = 1;
    if (fabsf(y) > fabsf(peak))
    {
        peak = y;
        axis = 2;
    }
    if (fabsf(z) > fabsf(peak))
    {
        peak = z;
        axis = 3;
    }
    if (fabsf(peak) < 18.0f)
    {
        return false;
    }
    if (peak < 0)
    {
        axis = -axis;
    }
    if (now - d->impulse_start > 500000 || axis != -d->impulse_axis)
    {
        if (axis == d->impulse_axis && now - d->impulse_start <= 500000)
        {
            return false;
        }
        d->impulse_start = now;
        d->impulses = 0;
    }
    d->impulse_axis = axis;
    d->impulse_us = now;
    if (++d->impulses < 4)
    {
        return false;
    }
    d->impulses = 0;
    d->armed_until = 0;
    d->cooldown_until = now + 1000000;
    return true;
}

imu_motion_event_t imu_motion_update(imu_motion_detector_t *d, int64_t now,
                                     float x, float y, float z)
{
    if (!isfinite(x) || !isfinite(y) || !isfinite(z))
    {
        *d = (imu_motion_detector_t)
        {
            0
        };
        return IMU_MOTION_NONE;
    }
    if (now <= d->last_us || now - d->last_us > 150000)
    {
        *d = (imu_motion_detector_t)
        {
            0
        };
    }
    d->last_us = now;
    if (_shake(d, now, x, y, z))
    {
        return IMU_MOTION_SHAKE;
    }
    return _flip(d, now, x, y, z) ? IMU_MOTION_FLIP : IMU_MOTION_NONE;
}
