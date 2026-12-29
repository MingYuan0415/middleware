#include "compass_math.h"
#include "compass_vector.h"

#include <math.h>
#include <stddef.h>

#define COMPASS_RAD_TO_DEG 57.29577951F

bool compass_profile_valid(const compass_profile_t *profile)
{
    if (profile == NULL)
    {
        return false;
    }
    /* Preserve the accepted offset range of persisted calibration records. */
    bool calibrated = false;
    for (unsigned i = 0; i < 2U; ++i)
    {
        const compass_correction_t *c = &profile->sensor[i];
        if (c->strength_ut == 0.0F && c->bias.x == 0.0F && c->bias.y == 0.0F &&
                c->bias.z == 0.0F && c->orientation == 0U)
        {
            continue;
        }
        if (!(c->strength_ut >= 18.0F && c->strength_ut <= 75.0F) ||
                !(fabsf(c->bias.x) <= 1300.0F && fabsf(c->bias.y) <= 1300.0F &&
                  fabsf(c->bias.z) <= 2500.0F) || c->orientation >= 8U)
        {
            return false;
        }
        calibrated = true;
    }
    return calibrated;
}

static float _compass_wrap(float degrees)
{
    if (degrees < 0.0F)
    {
        degrees += 360.0F;
    }
    return degrees >= 360.0F ? degrees - 360.0F : degrees;
}

float compass_interpolate(float from, float to, float weight)
{
    float delta = to - from;
    if (delta > 180.0F)
    {
        delta -= 360.0F;
    }
    else if (delta < -180.0F)
    {
        delta += 360.0F;
    }
    return _compass_wrap(from + weight * delta);
}

unsigned compass_degrees(float heading)
{
    return (unsigned)(heading + 0.5F) % 360U;
}

/* Project the top edge onto the horizontal plane. The perpendicular
 * (top x up) points right. This basis fixes the yaw even under roll. */
static bool _compass_bearing(compass_vector_t field, compass_vector_t up, float *heading)
{
    const float right = field.x * up.z - field.z * up.x;
    const float forward = field.y - up.y * _compass_dot(field, up);
    const float scale_squared = 1.0F - up.y * up.y;
    if (right * right + forward * forward <
            COMPASS_MIN_HORIZONTAL_UT * COMPASS_MIN_HORIZONTAL_UT * scale_squared)
    {
        return false;
    }
    *heading = _compass_wrap(atan2f(-right, forward) * COMPASS_RAD_TO_DEG);
    return true;
}

compass_fix_t compass_measure(const compass_sample_t *sample, const compass_profile_t *profile)
{
    compass_fix_t fix = {.status = COMPASS_NO_FIELD};
    if (sample == NULL || (!sample->valid[0] && !sample->valid[1]))
    {
        return fix;
    }
    if (!compass_profile_valid(profile))
    {
        fix.status = COMPASS_UNCALIBRATED;
        return fix;
    }
    compass_vector_t up;
    if (!_compass_up(sample->acceleration, &up))
    {
        fix.status = COMPASS_MOVING;
        return fix;
    }
    if (up.z < 0.42F)
    {
        fix.status = COMPASS_TILTED;
        return fix;
    }

    float bearing = 0.0F;
    float strength = 0.0F;
    compass_vector_t previous = {0};
    unsigned count = 0;
    for (unsigned i = 0; i < 2U; ++i)
    {
        const compass_correction_t *c = &profile->sensor[i];
        if (!sample->valid[i] || c->strength_ut == 0.0F)
        {
            continue;
        }
        const compass_vector_t raw = sample->field[i];
        const compass_vector_t field = _compass_correct(raw, c);
        const float norm = sqrtf(_compass_dot(field, field));
        float angle;
        if (!_compass_field_valid(raw) || fabsf(norm - c->strength_ut) >
                fmaxf(7.0F, 0.22F * c->strength_ut) || !_compass_bearing(field, up, &angle))
        {
            fix.status = COMPASS_DISTURBED;
            return fix;
        }
        if (count == 0U)
        {
            bearing = angle;
            previous = field;
        }
        else
        {
            const float delta = fabsf(bearing - angle);
            const compass_vector_t difference = _compass_subtract(field, previous);
            if ((delta > 22.0F && delta < 338.0F) ||
                    _compass_dot(difference, difference) > 12.0F * 12.0F)
            {
                fix.status = COMPASS_DISTURBED;
                return fix;
            }
            bearing = compass_interpolate(bearing, angle, 0.5F);
        }
        strength += norm;
        ++count;
    }
    if (count > 0U)
    {
        fix.status = COMPASS_OK;
        fix.heading_deg = bearing;
        fix.strength_ut = strength / (float)count;
        fix.sensors = count;
    }
    return fix;
}
