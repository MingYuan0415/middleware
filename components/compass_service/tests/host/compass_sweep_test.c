#include "compass_math.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define COMPASS_PI 3.14159265358979323846F
#define COMPASS_G 9.81F

/** @brief Cross product in panel coordinates. */
static compass_vector_t _compass_cross(compass_vector_t a, compass_vector_t b)
{
    compass_vector_t r = {a.y *b.z - a.z * b.y,
                          a.z *b.x - a.x * b.z,
                          a.x *b.y - a.y *b.x
                         };
    return r;
}

/** @brief Euclidean norm. */
static float _compass_norm(compass_vector_t v)
{
    return sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
}

/** @brief Scale a vector. */
static compass_vector_t _compass_scale(compass_vector_t v, float s)
{
    compass_vector_t r = {v.x * s, v.y * s, v.z * s};
    return r;
}

/** @brief Unit vector along v. */
static compass_vector_t _compass_unit(compass_vector_t v)
{
    return _compass_scale(v, 1.0f / _compass_norm(v));
}

/** @brief Panel to sensor-local inverse: undo quarter turns, then flip. */
static compass_vector_t _compass_to_sensor(compass_vector_t v, uint32_t orientation)
{
    for (unsigned i = 0; i < (orientation & 3u); ++i)
    {
        float x = v.y;
        v.y = -v.x;
        v.x = x;
    }
    if ((orientation & 4u) != 0u)
    {
        v.y = -v.y;
        v.z = -v.z;
    }
    return v;
}

/** @brief Build a raw sensor field from panel field plus sensor-local hard iron. */
static compass_vector_t _compass_raw(compass_vector_t panel_field, uint32_t orientation,
                                     compass_vector_t bias)
{
    compass_vector_t local = _compass_to_sensor(panel_field, orientation);
    compass_vector_t r = {local.x + bias.x, local.y + bias.y, local.z + bias.z};
    return r;
}

/** @brief Sentinel profile used to verify that failed fits never touch output. */
static compass_profile_t _compass_sentinel(void)
{
    const compass_profile_t p =
    {
        .sensor =
        {
            {{11.0F, 22.0F, 33.0F}, 44.0F, 3U},
            {{-55.0F, -66.0F, -77.0F}, 88.0F, 6U}
        },
    };
    return p;
}

static bool _compass_is_sentinel(const compass_profile_t *p)
{
    const compass_profile_t expected = _compass_sentinel();
    return memcmp(p, &expected, sizeof(*p)) == 0;
}

/** @brief Verify one fitted sensor against independently generated parameters. */
static void _compass_check_sensor(const compass_correction_t *got, uint32_t orientation,
                                  compass_vector_t bias, float strength)
{
    assert(got->orientation == orientation);
    assert(got->strength_ut > strength - 0.3f &&
           got->strength_ut < strength + 0.3f);
    assert(got->bias.x > bias.x - 0.3f && got->bias.x < bias.x + 0.3f);
    assert(got->bias.y > bias.y - 0.3f && got->bias.y < bias.y + 0.3f);
    assert(got->bias.z > bias.z - 0.3f && got->bias.z < bias.z + 0.3f);
}

/** @brief Make one physically consistent pose at the requested up direction. */
static compass_sample_t _compass_pose(compass_vector_t up, float heading_angle,
                                      bool sensor0_valid, bool sensor1_valid,
                                      float radius_scale, bool constant_field)
{
    const compass_vector_t biases[2] = {{320.0f, -90.0f, 70.0f},
        {-210.0f, 140.0f, -55.0f}
    };
    const uint32_t orientations[2] = {1u, 5u};
    const float g = COMPASS_G;
    compass_vector_t u = _compass_unit(up);
    compass_vector_t ref = {0.0f, 0.0f, 1.0f};
    if (fabsf(u.z) > 0.9f)
    {
        ref = (compass_vector_t)
        {
            1.0f, 0.0f, 0.0f
        };
    }
    compass_vector_t e1 = _compass_unit(_compass_cross(u, ref));
    compass_vector_t e2 = _compass_cross(u, e1);
    const float c = cosf(heading_angle);
    const float h = sinf(heading_angle);
    compass_vector_t heading =
    {
        c *e1.x + h * e2.x,
        c *e1.y + h * e2.y,
        c *e1.z + h *e2.z
    };
    compass_vector_t field = {17.0F, -23.0F, 11.0F};
    if (!constant_field)
    {
        field.x = radius_scale * (30.0F * heading.x - 40.0F * u.x);
        field.y = radius_scale * (30.0F * heading.y - 40.0F * u.y);
        field.z = radius_scale * (30.0F * heading.z - 40.0F * u.z);
    }
    compass_sample_t s;
    s.acceleration = _compass_scale(u, g);
    for (unsigned i = 0; i < 2u; ++i)
    {
        s.field[i] = _compass_raw(field, orientations[i], biases[i]);
    }
    s.valid[0] = sensor0_valid;
    s.valid[1] = sensor1_valid;
    return s;
}

/** @brief Six cardinal up directions in the order +X, -X, +Y, -Y, +Z, -Z. */
static compass_vector_t _compass_face(unsigned face)
{
    static const compass_vector_t dirs[6] =
    {
        {1.0f, 0.0f, 0.0f}, {-1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f},
        {0.0f, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, -1.0f}
    };
    return dirs[face % 6u];
}

/** @brief Full analytical sweep: 6 faces interleaved over 8 headings (48 poses). */
static void test_full_sweep(bool dual)
{
    const compass_vector_t bias0 = {320.0f, -90.0f, 70.0f};
    const compass_vector_t bias1 = {-210.0f, 140.0f, -55.0f};
    compass_sweep_t *sweep = compass_sweep_create();
    assert(sweep != NULL);
    assert(compass_sweep_faces(sweep) == 0u);
    compass_profile_t profile = _compass_sentinel();
    bool fitted = false;
    unsigned accepted_poses = 0;
    for (unsigned round = 0; round < 8u && !fitted; ++round)
    {
        for (unsigned face = 0; face < 6u && !fitted; ++face)
        {
            compass_profile_t out = _compass_sentinel();
            compass_sample_t s = _compass_pose(_compass_face(face),
                                               (float)round * (COMPASS_PI / 4.0f),
                                               dual, true, 1.0f, false);
            bool ok = compass_sweep_add(sweep, &s, &out);
            if (!ok)
            {
                assert(_compass_is_sentinel(&out));
            }
            else
            {
                fitted = true;
                profile = out;
            }
            ++accepted_poses;
        }
    }
    assert(accepted_poses >= 30u);
    assert(fitted);
    assert((compass_sweep_faces(sweep) & 0x3fu) == 0x3fu);
    assert(compass_profile_valid(&profile));
    if (dual)
    {
        _compass_check_sensor(&profile.sensor[0], 1u, bias0, 50.0f);
    }
    else
    {
        assert(profile.sensor[0].strength_ut == 0.0F);
    }
    _compass_check_sensor(&profile.sensor[1], 5u, bias1, 50.0f);

    /* Subsequent moderately tilted measurement using the fitted profile. */
    compass_vector_t up = _compass_unit((compass_vector_t)
    {
        0.20f, 0.10f, 0.97f
    });
    compass_sample_t tilted = _compass_pose(up, 0.7f, true, true, 1.0f, false);
    compass_fix_t fix = compass_measure(&tilted, &profile);
    assert(fix.status == COMPASS_OK);
    assert(isfinite(fix.heading_deg) && fix.heading_deg >= 0.0f &&
           fix.heading_deg < 360.0f);
    assert(isfinite(fix.strength_ut) && fix.strength_ut > 40.0f &&
           fix.strength_ut < 60.0f);
    compass_sweep_destroy(sweep);
}

/** @brief Feed many samples of one rejected kind and verify output is never replaced. */
static void _compass_expect_rejected(compass_sample_t samples[], unsigned count)
{
    compass_sweep_t *sweep = compass_sweep_create();
    assert(sweep != NULL);
    for (unsigned i = 0; i < count; ++i)
    {
        compass_profile_t out = _compass_sentinel();
        assert(!compass_sweep_add(sweep, &samples[i], &out));
        assert(_compass_is_sentinel(&out));
    }
    assert((compass_sweep_faces(sweep) & ~0x3fu) == 0u);
    compass_sweep_destroy(sweep);
}

/** @brief Degenerate and incomplete sweeps never calibrate. */
static void test_rejections(void)
{
    compass_sample_t batch[132];

    /* Flat spins: 132 poses, all on +Z, varied headings. */
    for (unsigned i = 0; i < 132u; ++i)
    {
        batch[i] = _compass_pose((compass_vector_t)
        {
            0.0f, 0.0f, 1.0f
        },
        (float)i * (COMPASS_PI / 16.0f), true, true, 1.0f, false);
    }
    _compass_expect_rejected(batch, 132u);

    /* Stationary: identical pose repeated. */
    for (unsigned i = 0; i < 120u; ++i)
    {
        batch[i] = _compass_pose((compass_vector_t)
        {
            0.0f, 0.0f, 1.0f
        }, 0.4f,
        true, true, 1.0f, false);
    }
    _compass_expect_rejected(batch, 120u);

    /* All invalid flags. */
    for (unsigned i = 0; i < 120u; ++i)
    {
        batch[i] = _compass_pose(_compass_face(i % 6u), (float)i * 0.37f,
                                 false, false, 1.0f, false);
    }
    _compass_expect_rejected(batch, 120u);

    /* Non-finite acceleration and magnetic values on otherwise valid poses. */
    for (unsigned i = 0; i < 120u; ++i)
    {
        batch[i] = _compass_pose(_compass_face(i % 6u), (float)i * 0.37f,
                                 true, true, 1.0f, false);
        if ((i % 3u) == 0u)
        {
            batch[i].acceleration.x = NAN;
            batch[i].field[0].x = NAN;
            batch[i].field[1].x = NAN;
        }
        else if ((i % 3u) == 1u)
        {
            batch[i].field[0].y = INFINITY;
            batch[i].field[1].y = INFINITY;
        }
        else
        {
            batch[i].field[0].z = -INFINITY;
            batch[i].field[1].z = -INFINITY;
        }
    }
    _compass_expect_rejected(batch, 120u);

    /* Six faces visited, but magnetic vectors are constant/degenerate. */
    for (unsigned i = 0; i < 120u; ++i)
    {
        batch[i] = _compass_pose(_compass_face((i / 8u) % 6u),
                                 (float)(i % 8u) * (COMPASS_PI / 4.0f),
                                 true, true, 1.0f, true);
    }
    _compass_expect_rejected(batch, 120u);

    /* Implausible field magnitude (~5000 uT radius instead of 50 uT). */
    for (unsigned i = 0; i < 120u; ++i)
    {
        batch[i] = _compass_pose(_compass_face(i % 6u), (float)(i / 6u) * 0.785398163f,
                                 true, true, 100.0f, false);
    }
    _compass_expect_rejected(batch, 120u);

    /* Incomplete: three faces and few poses, sentinel must survive each call. */
    for (unsigned i = 0; i < 24u; ++i)
    {
        batch[i] = _compass_pose(_compass_face(i % 3u), (float)i * 0.4f,
                                 true, true, 1.0f, false);
    }
    _compass_expect_rejected(batch, 24u);
}

static void test_sensor_dropout(void)
{
    const compass_vector_t bias1 = {-210.0f, 140.0f, -55.0f};
    compass_sweep_t *sweep = compass_sweep_create();
    assert(sweep != NULL);
    compass_profile_t profile = _compass_sentinel();
    bool fitted = false;
    unsigned count = 0;
    for (unsigned round = 0; round < 8u && !fitted; ++round)
    {
        for (unsigned face = 0; face < 6u && !fitted; ++face)
        {
            compass_profile_t out = _compass_sentinel();
            compass_sample_t s = _compass_pose(_compass_face(face),
                                               (float)round * (COMPASS_PI / 4.0f),
                                               count < 6u, true, 1.0f, false);
            if (compass_sweep_add(sweep, &s, &out))
            {
                fitted = true;
                profile = out;
            }
            else
            {
                assert(_compass_is_sentinel(&out));
            }
            ++count;
        }
    }
    assert(fitted && count >= 30u);
    assert(profile.sensor[0].strength_ut == 0.0F);
    _compass_check_sensor(&profile.sensor[1], 5u, bias1, 50.0f);
    compass_sweep_destroy(sweep);
}

static void test_inconsistent_sensors(void)
{
    compass_sample_t batch[120];
    for (unsigned i = 0; i < 120u; ++i)
    {
        compass_vector_t up = _compass_face(i % 6u);
        float heading = (float)(i / 6u) * (COMPASS_PI / 4.0f);
        batch[i] = _compass_pose(up, heading, true, true, 1.0f, false);
        batch[i].field[1] = _compass_pose(up, heading + COMPASS_PI,
                                          true, true, 1.0f, false).field[1];
    }
    _compass_expect_rejected(batch, 120u);
}

static void test_noisy_sweep(void)
{
    const compass_vector_t bias0 = {320.0f, -90.0f, 70.0f};
    const compass_vector_t bias1 = {-210.0f, 140.0f, -55.0f};
    compass_sweep_t *sweep = compass_sweep_create();
    assert(sweep != NULL);
    compass_profile_t profile = _compass_sentinel();
    bool fitted = false;
    unsigned count = 0;
    for (unsigned round = 0; round < 8u && !fitted; ++round)
    {
        for (unsigned face = 0; face < 6u && !fitted; ++face)
        {
            float t = (float)(round * 6u + face);
            compass_profile_t out = _compass_sentinel();
            compass_sample_t s = _compass_pose(_compass_face(face),
                                               round * (COMPASS_PI / 4.0f),
                                               true, true, 1.0f, false);
            for (unsigned k = 0; k < 2u; ++k)
            {
                s.field[k].x += 0.4f * sinf(t * 1.7f + (float)k);
                s.field[k].y += 0.4f * sinf(t * 2.3f + 1.0f + (float)k);
                s.field[k].z += 0.4f * sinf(t * 3.1f + 2.0f + (float)k);
            }
            s.acceleration.x += 0.02f * sinf(t * 1.3f);
            s.acceleration.y += 0.02f * cosf(t * 1.9f);
            s.acceleration.z += 0.02f * sinf(t * 2.9f);
            if (compass_sweep_add(sweep, &s, &out))
            {
                fitted = true;
                profile = out;
            }
            ++count;
        }
    }
    assert(fitted && count >= 30u);
    assert(compass_profile_valid(&profile));
    _compass_check_sensor(&profile.sensor[0], 1u, bias0, 50.0f);
    _compass_check_sensor(&profile.sensor[1], 5u, bias1, 50.0f);
    assert(fabsf(profile.sensor[0].strength_ut - 50.0f) < 2.0f);
    assert(fabsf(profile.sensor[1].strength_ut - 50.0f) < 2.0f);
    compass_sweep_destroy(sweep);
}

/** @brief Run all opaque sweep calibration tests. */
int main(void)
{
    compass_sweep_destroy(NULL);
    test_full_sweep(true);
    test_full_sweep(false);
    test_rejections();
    test_sensor_dropout();
    test_inconsistent_sensors();
    test_noisy_sweep();
    return EXIT_SUCCESS;
}
