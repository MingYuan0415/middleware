#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>

#include "compass_math.h"

#define DEG_EPS 0.25F
#define PI_F 3.14159265358979323846F

static bool _compass_near_deg(float actual, float expected)
{
    float diff = fabsf(actual - expected);
    if (diff > 180.0F)
    {
        diff = 360.0F - diff;
    }
    return isfinite(actual) && actual >= 0.0F && actual < 360.0F && diff < DEG_EPS;
}

static compass_vector_t _compass_rotate_vector(compass_vector_t v, float deg)
{
    const float r = deg * PI_F / 180.0F;
    const float c = cosf(r);
    const float s = sinf(r);
    return (compass_vector_t)
    {
        v.x * c - v.y * s, v.x * s + v.y * c, v.z
    };
}

static compass_vector_t _compass_to_sensor(compass_vector_t panel, const compass_correction_t *cal)
{
    /* Invert the rotation first, then undo the mounting flip. */
    const float turns = (float)(cal->orientation & 3U) * -90.0F;
    compass_vector_t v = _compass_rotate_vector(panel, turns);
    if ((cal->orientation & 4U) != 0U)
    {
        v.y = -v.y;
        v.z = -v.z;
    }
    return (compass_vector_t)
    {
        v.x + cal->bias.x, v.y + cal->bias.y, v.z + cal->bias.z
    };
}

static compass_profile_t _compass_flat_profile(void)
{
    return (compass_profile_t)
    {
        .sensor =
        {
            { .bias = { 0.0F, 0.0F, 0.0F }, .strength_ut = 50.0F, .orientation = 0U },
            { .bias = { 0.0F, 0.0F, 0.0F }, .strength_ut = 50.0F, .orientation = 0U },
        },
    };
}

static compass_sample_t _compass_flat_sample(compass_vector_t field)
{
    return (compass_sample_t)
    {
        .acceleration = { 0.0F, 0.0F, 9.81F },
        .field = { field, field },
        .valid = { true, true },
    };
}

static void _compass_expect_heading(compass_vector_t field, float heading)
{
    const compass_profile_t profile = _compass_flat_profile();
    const compass_sample_t sample = _compass_flat_sample(field);
    const compass_fix_t fix = compass_measure(&sample, &profile);
    assert(fix.status == COMPASS_OK);
    assert(_compass_near_deg(fix.heading_deg, heading));
}

static void test_profile_valid(void)
{
    assert(!compass_profile_valid(NULL));
    compass_profile_t profile = _compass_flat_profile();
    assert(compass_profile_valid(&profile));

    profile.sensor[1].strength_ut = 0.0F;
    assert(compass_profile_valid(&profile));
    profile.sensor[0].strength_ut = 0.0F;
    assert(!compass_profile_valid(&profile));

    profile = _compass_flat_profile();
    profile.sensor[0].bias.x = NAN;
    assert(!compass_profile_valid(&profile));
    profile = _compass_flat_profile();
    profile.sensor[1].bias.z = INFINITY;
    assert(!compass_profile_valid(&profile));
    profile = _compass_flat_profile();
    profile.sensor[0].strength_ut = -50.0F;
    assert(!compass_profile_valid(&profile));
    profile = _compass_flat_profile();
    profile.sensor[0].orientation = 8U;
    assert(!compass_profile_valid(&profile));
}

static void test_cardinals_diagonals_and_tilt(void)
{
    _compass_expect_heading((compass_vector_t)
    {
        0.0F, 30.0F, -40.0F
    }, 0.0F);
    _compass_expect_heading((compass_vector_t)
    {
        -30.0F, 0.0F, -40.0F
    }, 90.0F);
    _compass_expect_heading((compass_vector_t)
    {
        0.0F, -30.0F, -40.0F
    }, 180.0F);
    _compass_expect_heading((compass_vector_t)
    {
        30.0F, 0.0F, -40.0F
    }, 270.0F);
    _compass_expect_heading((compass_vector_t)
    {
        -21.2132F, 21.2132F, -40.0F
    }, 45.0F);
    _compass_expect_heading((compass_vector_t)
    {
        -21.2132F, -21.2132F, -40.0F
    }, 135.0F);
    _compass_expect_heading((compass_vector_t)
    {
        21.2132F, -21.2132F, -40.0F
    }, 225.0F);
    _compass_expect_heading((compass_vector_t)
    {
        21.2132F, 21.2132F, -40.0F
    }, 315.0F);

    /* 30-degree tilt about panel X: top still points along world north. */
    const compass_profile_t profile = _compass_flat_profile();
    compass_sample_t sample = _compass_flat_sample((compass_vector_t)
    {
        0.0F, 5.980762F, -49.641018F
    });
    sample.acceleration = (compass_vector_t)
    {
        0.0F, 4.905F, 8.495709F
    };
    compass_fix_t fix = compass_measure(&sample, &profile);
    assert(fix.status == COMPASS_OK);
    assert(_compass_near_deg(fix.heading_deg, 0.0F));

    /* 30-degree tilt about the north axis (panel Y): field X becomes 20 uT. */
    sample = _compass_flat_sample((compass_vector_t)
    {
        20.0F, 30.0F, -34.641016F
    });
    sample.acceleration = (compass_vector_t)
    {
        -4.905F, 0.0F, 8.495709F
    };
    fix = compass_measure(&sample, &profile);
    assert(fix.status == COMPASS_OK);
    assert(_compass_near_deg(fix.heading_deg, 0.0F));

    /* Combined tilt: world top and north from an orthonormal panel basis. */
    const float a = 0.2F;
    const float b = 0.3F;
    const float up_len = sqrtf(1.0F + a * a + b * b);
    const compass_vector_t up = { a / up_len, b / up_len, 1.0F / up_len };
    /* Screen top is panel +Y projected off UP; rotate world north=+Y into panel. */
    const float gy = up.y;
    compass_vector_t top = { -up.x * gy, 1.0F - up.y * gy, -up.z * gy };
    const float tlen = sqrtf(top.x * top.x + top.y * top.y + top.z * top.z);
    top.x /= tlen;
    top.y /= tlen;
    top.z /= tlen;
    /* Choose magnetic north horizontal direction at a known 40 deg bearing from top. */
    const compass_vector_t right = { top.y *up.z - top.z * up.y,
                                     top.z *up.x - top.x * up.z,
                                     top.x *up.y - top.y *up.x
                                   };
    const float h = 40.0F * PI_F / 180.0F;
    compass_vector_t north = { top.x * cosf(h) - right.x * sinf(h),
                               top.y * cosf(h) - right.y * sinf(h),
                               top.z * cosf(h) - right.z * sinf(h)
                             };
    /* World down (0,0,-40) and north 30 uT expressed directly in panel coordinates. */
    const compass_vector_t mag =
    {
        30.0F * north.x - 40.0F * up.x,
        30.0F * north.y - 40.0F * up.y,
        30.0F * north.z - 40.0F * up.z,
    };
    sample = _compass_flat_sample(mag);
    sample.acceleration = (compass_vector_t)
    {
        9.81F * up.x, 9.81F * up.y, 9.81F * up.z
    };
    fix = compass_measure(&sample, &profile);
    assert(fix.status == COMPASS_OK);
    assert(_compass_near_deg(fix.heading_deg, 40.0F));
}

static void test_bias_orientation_and_fallback(void)
{
    compass_profile_t profile = _compass_flat_profile();
    profile.sensor[0].bias = (compass_vector_t)
    {
        3.0F, -7.0F, 5.0F
    };
    profile.sensor[0].orientation = 5U;
    const compass_vector_t wanted = { -21.2132F, 21.2132F, -40.0F };
    const compass_vector_t raw = _compass_to_sensor(wanted, &profile.sensor[0]);
    compass_sample_t sample = _compass_flat_sample(raw);
    sample.valid[1] = false;
    compass_fix_t fix = compass_measure(&sample, &profile);
    assert(fix.status == COMPASS_OK);
    assert(_compass_near_deg(fix.heading_deg, 45.0F));
    assert(fix.sensors == 1U);

    /* Ignore the uncalibrated sensor even when it is available again. */
    sample.valid[1] = true;
    profile.sensor[1].strength_ut = 0.0F;
    fix = compass_measure(&sample, &profile);
    assert(fix.status == COMPASS_OK && fix.sensors == 1U);

    /* Average two directions across north, never through south. */
    profile = _compass_flat_profile();
    const compass_vector_t north = {0.0F, 30.0F, -40.0F};
    sample.field[0] = _compass_rotate_vector(north, -4.0F);
    sample.field[1] = _compass_rotate_vector(north, 4.0F);
    fix = compass_measure(&sample, &profile);
    assert(fix.status == COMPASS_OK && fix.sensors == 2U);
    assert(_compass_near_deg(fix.heading_deg, 0.0F));
}

static void test_errors_and_boundaries(void)
{
    const compass_profile_t profile = _compass_flat_profile();
    compass_sample_t good = _compass_flat_sample((compass_vector_t)
    {
        0.0F, 30.0F, -40.0F
    });

    assert(compass_measure(&good, NULL).status == COMPASS_UNCALIBRATED);

    compass_sample_t sample = good;
    sample.valid[0] = false;
    sample.valid[1] = false;
    assert(compass_measure(&sample, &profile).status == COMPASS_NO_FIELD);

    sample = good;
    sample.field[0] = (compass_vector_t)
    {
        0.0F, 0.0F, 0.0F
    };
    sample.field[1] = sample.field[0];
    assert(compass_measure(&sample, &profile).status != COMPASS_OK);

    sample = good;
    sample.field[0].x = NAN;
    assert(compass_measure(&sample, &profile).status != COMPASS_OK);
    sample = good;
    sample.field[1].z = INFINITY;
    assert(compass_measure(&sample, &profile).status != COMPASS_OK);
    sample = good;
    sample.acceleration.x = NAN;
    assert(compass_measure(&sample, &profile).status != COMPASS_OK);

    /* Static gravity horizontal: device on its edge (90-degree tilt). */
    sample = good;
    sample.acceleration = (compass_vector_t)
    {
        0.0F, 9.81F, 0.0F
    };
    assert(compass_measure(&sample, &profile).status == COMPASS_TILTED);

    /* Freefall / moving acceleration is not a trustworthy level reference. */
    sample = good;
    sample.acceleration = (compass_vector_t)
    {
        0.0F, 0.0F, 0.0F
    };
    assert(compass_measure(&sample, &profile).status != COMPASS_OK);

    /* Near-vertical field (horizontal component tiny, magnitude still 50 uT). */
    sample = good;
    sample.field[0] = (compass_vector_t)
    {
        0.05F, 0.0F, -49.999975F
    };
    sample.field[1] = sample.field[0];
    assert(compass_measure(&sample, &profile).status != COMPASS_OK);

    /* Extreme 150 uT disturbance. */
    sample = _compass_flat_sample((compass_vector_t)
    {
        0.0F, 150.0F, 0.0F
    });
    assert(compass_measure(&sample, &profile).status == COMPASS_DISTURBED);

    /* Opposed calibrated sensors. */
    sample = good;
    sample.field[1] = (compass_vector_t)
    {
        0.0F, -30.0F, 40.0F
    };
    assert(compass_measure(&sample, &profile).status == COMPASS_DISTURBED);

    /* Profile with no calibrated sensor cannot yield a fix. */
    compass_profile_t empty = _compass_flat_profile();
    empty.sensor[0].strength_ut = 0.0F;
    empty.sensor[1].strength_ut = 0.0F;
    assert(!compass_profile_valid(&empty));
    assert(compass_measure(&good, &empty).status != COMPASS_OK);
}

static void test_interpolate_and_degrees(void)
{
    assert(fabsf(compass_interpolate(350.0F, 10.0F, 0.5F) - 0.0F) < DEG_EPS);
    assert(fabsf(compass_interpolate(10.0F, 350.0F, 0.5F) - 0.0F) < DEG_EPS);
    assert(fabsf(compass_interpolate(350.0F, 10.0F, 0.25F) - 355.0F) < DEG_EPS);
    assert(fabsf(compass_interpolate(20.0F, 100.0F, 0.0F) - 20.0F) < DEG_EPS);
    assert(fabsf(compass_interpolate(20.0F, 100.0F, 1.0F) - 100.0F) < DEG_EPS);
    const float wrapped = compass_interpolate(355.0F, 5.0F, 0.75F);
    assert(wrapped >= 0.0F && wrapped < 360.0F);
    assert(_compass_near_deg(wrapped, 2.5F));

    assert(compass_degrees(0.0F) == 0U);
    assert(compass_degrees(10.4F) == 10U);
    assert(compass_degrees(10.6F) == 11U);
    assert(compass_degrees(359.4F) == 359U);
    assert(compass_degrees(359.5F) == 0U);
}

int main(void)
{
    test_profile_valid();
    test_cardinals_diagonals_and_tilt();
    test_bias_orientation_and_fallback();
    test_errors_and_boundaries();
    test_interpolate_and_degrees();
    printf("compass math: ok\n");
    return 0;
}
