#ifndef __COMPASS_VECTOR_H__
#define __COMPASS_VECTOR_H__

#include "compass_math.h"

#include <math.h>

#define COMPASS_MIN_HORIZONTAL_UT 6.0F

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Dot product of vectors a and b. */
static inline float _compass_dot(compass_vector_t a, compass_vector_t b)
{
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

/** @brief Difference between a measurement and a reference vector. */
static inline compass_vector_t _compass_subtract(compass_vector_t a, compass_vector_t b)
{
    const compass_vector_t difference = {a.x - b.x, a.y - b.y, a.z - b.z};
    return difference;
}

/** @brief Normalize a plausible stationary acceleration into the local up direction. */
static inline bool _compass_up(compass_vector_t acceleration, compass_vector_t *up)
{
    const float length = sqrtf(_compass_dot(acceleration, acceleration));
    if (!isfinite(length) || length < 8.3F || length > 11.3F)
    {
        return false;
    }
    up->x = acceleration.x / length;
    up->y = acceleration.y / length;
    up->z = acceleration.z / length;
    return true;
}

/** @brief Require a finite, nonzero vector after the backend's range check. */
static inline bool _compass_field_valid(compass_vector_t field)
{
    const float squared = _compass_dot(field, field);
    return isfinite(squared) && squared > 0.0F;
}

/** @brief Rotations possible for a sensor parallel to either side of a PCB. */
static inline compass_vector_t _compass_rotate(compass_vector_t v, unsigned orientation)
{
    if (orientation & 4U)
    {
        v.y = -v.y;
        v.z = -v.z;
    }
    for (unsigned i = 0; i < (orientation & 3U); ++i)
    {
        const float x = v.x;
        v.x = -v.y;
        v.y = x;
    }
    return v;
}

/** @brief Transform a raw reading into the panel frame after removing hard iron. */
static inline compass_vector_t _compass_correct(compass_vector_t raw,
        const compass_correction_t *correction)
{
    return _compass_rotate(_compass_subtract(raw, correction->bias), correction->orientation);
}

#ifdef __cplusplus
}
#endif

#endif /* __COMPASS_VECTOR_H__ */
