#include "compass_math.h"
#include "compass_vector.h"

#include <math.h>
#include <stdlib.h>
#ifdef ESP_PLATFORM
    #include "esp_heap_caps.h"
#endif

/* Keep each face represented even if the user spends a long time on one edge.
 * The sweep owns at most 72 samples and exists only during calibration. */
#define COMPASS_PER_FACE 12U
#define COMPASS_FACE_COUNT 6U
#define COMPASS_MIN_SAMPLES 30U
#define COMPASS_DROPOUT_POSES 8U

typedef struct compass_face
{
    compass_sample_t samples[COMPASS_PER_FACE];
    unsigned count;
    unsigned next;
} compass_face_t;

struct compass_sweep
{
    compass_face_t face[COMPASS_FACE_COUNT];
    unsigned visited;
    unsigned missing[2];
};

compass_sweep_t *compass_sweep_create(void)
{
#ifdef ESP_PLATFORM
    return heap_caps_calloc(1, sizeof(compass_sweep_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return calloc(1, sizeof(compass_sweep_t));
#endif
}

void compass_sweep_destroy(compass_sweep_t *sweep)
{
    free(sweep);
}

unsigned compass_sweep_faces(const compass_sweep_t *sweep)
{
    return sweep->visited;
}

static unsigned _compass_face(compass_vector_t up, float *alignment)
{
    const float axis[] = {up.x, up.y, up.z};
    unsigned best = 0;
    for (unsigned i = 1; i < 3; ++i)
    {
        if (fabsf(axis[i]) > fabsf(axis[best]))
        {
            best = i;
        }
    }
    *alignment = fabsf(axis[best]);
    return best * 2U + (axis[best] < 0.0F);
}

static bool _compass_distinct(const compass_face_t *face, const compass_sample_t *sample)
{
    for (unsigned j = 0; j < face->count; ++j)
    {
        const compass_sample_t *prior = &face->samples[j];
        if (_compass_dot(sample->acceleration, prior->acceleration) < 0.993F)
        {
            continue;
        }
        bool moved = false;
        for (unsigned i = 0; i < 2; ++i)
        {
            if (sample->valid[i])
            {
                const compass_vector_t d = _compass_subtract(sample->field[i], prior->field[i]);
                moved |= !prior->valid[i] || _compass_dot(d, d) > 5.0F * 5.0F;
            }
        }
        if (!moved)
        {
            return false;
        }
    }
    return true;
}

/* Solve the centered sphere normal equations. A flat spin leaves a missing
 * pivot even if many distinct azimuths were sampled. */
static bool _compass_solve(float a[3][4], float center[3])
{
    const float min_pivot = 0.025F * (a[0][0] + a[1][1] + a[2][2]);
    for (unsigned k = 0; k < 3; ++k)
    {
        if (a[k][k] <= min_pivot)
        {
            return false;
        }
        for (unsigned i = k + 1U; i < 3; ++i)
        {
            const float factor = a[i][k] / a[k][k];
            for (unsigned j = k + 1U; j < 4; ++j)
            {
                a[i][j] -= factor * a[k][j];
            }
        }
    }
    for (int i = 2; i >= 0; --i)
    {
        float b = a[i][3];
        for (int j = i + 1; j < 3; ++j)
        {
            b -= a[i][j] * center[j];
        }
        center[i] = b / a[i][i];
    }
    return true;
}

static bool _compass_center(const compass_sample_t *const samples[], unsigned n, unsigned id,
                            compass_correction_t *out)
{
    compass_vector_t mean = {0};
    for (unsigned i = 0; i < n; ++i)
    {
        const compass_vector_t f = samples[i]->field[id];
        mean.x += f.x;
        mean.y += f.y;
        mean.z += f.z;
    }
    mean.x /= n;
    mean.y /= n;
    mean.z /= n;

    /* Subtract the mean before squaring. Local magnet offsets can be much
     * larger than the radius we are fitting. For v = raw - mean, solve
     * sum(v v') (bias - mean) = sum(v |v|²) / 2. */
    float a[3][4] = {0};
    for (unsigned i = 0; i < n; ++i)
    {
        const compass_vector_t v = _compass_subtract(samples[i]->field[id], mean);
        const float row[4] = {v.x, v.y, v.z, 0.5F * _compass_dot(v, v)};
        for (unsigned j = 0; j < 3; ++j)
        {
            for (unsigned k = 0; k < 4; ++k)
            {
                a[j][k] += row[j] * row[k];
            }
        }
    }
    float offset[3];
    if (!_compass_solve(a, offset))
    {
        return false;
    }
    out->bias = (compass_vector_t)
    {
        mean.x + offset[0], mean.y + offset[1], mean.z + offset[2]
    };
    float total = 0.0F;
    float squared = 0.0F;
    for (unsigned i = 0; i < n; ++i)
    {
        const compass_vector_t v = _compass_subtract(samples[i]->field[id], out->bias);
        const float radius_sq = _compass_dot(v, v);
        total += sqrtf(radius_sq);
        squared += radius_sq;
    }
    out->strength_ut = total / n;
    const float variance = squared / n - out->strength_ut * out->strength_ut;
    return variance < 16.0F;
}

/* Earth's field has a constant vertical component as the board rotates.
 * Use its scatter to resolve each chip's orientation independently. Never
 * choose arbitrarily between indistinguishable mounting rotations. */
static bool _compass_orientation(const compass_sample_t *const samples[], unsigned n, unsigned id,
                                 compass_correction_t *out)
{
    float best = INFINITY;
    float second = INFINITY;
    float vertical_ut = 0.0F;
    for (unsigned orientation = 0; orientation < 8U; ++orientation)
    {
        float total = 0.0F;
        float squared = 0.0F;
        for (unsigned i = 0; i < n; ++i)
        {
            const compass_vector_t v = _compass_subtract(samples[i]->field[id], out->bias);
            const float vertical = _compass_dot(_compass_rotate(v, orientation),
                                                samples[i]->acceleration);
            total += vertical;
            squared += vertical * vertical;
        }
        const float mean = total / n;
        const float variance = squared / n - mean * mean;
        if (variance < best)
        {
            second = best;
            best = variance;
            vertical_ut = mean;
            out->orientation = orientation;
        }
        else if (variance < second)
        {
            second = variance;
        }
    }
    return best < 25.0F && second > best * 2.0F + 9.0F &&
           out->strength_ut * out->strength_ut - vertical_ut * vertical_ut >=
           COMPASS_MIN_HORIZONTAL_UT * COMPASS_MIN_HORIZONTAL_UT;
}

/* Two spheres can both fit perfectly while their horizontal components
 * disagree. Compare simultaneous samples in the common panel frame. */
static bool _compass_pair_consistent(const compass_sweep_t *sweep, const compass_profile_t *profile)
{
    float residual = 0.0F;
    unsigned pairs = 0;
    for (unsigned k = 0; k < COMPASS_FACE_COUNT; ++k)
    {
        const compass_face_t *face = &sweep->face[k];
        for (unsigned j = 0; j < face->count; ++j)
        {
            const compass_sample_t *s = &face->samples[j];
            if (!s->valid[0] || !s->valid[1])
            {
                continue;
            }
            const compass_vector_t a = _compass_correct(s->field[0], &profile->sensor[0]);
            const compass_vector_t b = _compass_correct(s->field[1], &profile->sensor[1]);
            const compass_vector_t delta = _compass_subtract(a, b);
            residual += _compass_dot(delta, delta);
            ++pairs;
        }
    }
    return pairs >= 12U && residual <= pairs * 8.0F * 8.0F;
}

static bool _compass_fit(const compass_sweep_t *sweep, compass_profile_t *result)
{
    compass_profile_t candidate = {0};
    for (unsigned id = 0; id < 2; ++id)
    {
        /* A probe lost mid-sweep must not block its healthy peer forever.
         * Require a sustained absence across distinct poses, not one miss. */
        if (sweep->missing[id] >= COMPASS_DROPOUT_POSES)
        {
            continue;
        }
        const compass_sample_t *samples[COMPASS_FACE_COUNT * COMPASS_PER_FACE];
        unsigned n = 0;
        for (unsigned k = 0; k < COMPASS_FACE_COUNT; ++k)
        {
            const compass_face_t *face = &sweep->face[k];
            const unsigned before = n;
            for (unsigned j = 0; j < face->count; ++j)
            {
                if (face->samples[j].valid[id])
                {
                    samples[n++] = &face->samples[j];
                }
            }
            if (before == n)
            {
                return false;
            }
        }
        if (n < COMPASS_MIN_SAMPLES ||
                !_compass_center(samples, n, id, &candidate.sensor[id]) ||
                !_compass_orientation(samples, n, id, &candidate.sensor[id]))
        {
            return false;
        }
    }
    if (!compass_profile_valid(&candidate) ||
            (candidate.sensor[0].strength_ut && candidate.sensor[1].strength_ut &&
             !_compass_pair_consistent(sweep, &candidate)))
    {
        return false;
    }
    *result = candidate;
    return true;
}

bool compass_sweep_add(compass_sweep_t *sweep, const compass_sample_t *sample,
                       compass_profile_t *result)
{
    compass_sample_t pose = *sample;
    if (!_compass_up(sample->acceleration, &pose.acceleration))
    {
        return false;
    }
    for (unsigned i = 0; i < 2; ++i)
    {
        pose.valid[i] = sample->valid[i] && _compass_field_valid(sample->field[i]);
    }
    if (!pose.valid[0] && !pose.valid[1])
    {
        return false;
    }
    float alignment;
    const unsigned index = _compass_face(pose.acceleration, &alignment);
    compass_face_t *face = &sweep->face[index];
    if (!_compass_distinct(face, &pose))
    {
        return false;
    }
    for (unsigned i = 0; i < 2U; ++i)
    {
        sweep->missing[i] = pose.valid[i] ? 0U : sweep->missing[i] + 1U;
    }
    face->samples[face->next] = pose;
    face->next = (face->next + 1U) % COMPASS_PER_FACE;
    if (face->count < COMPASS_PER_FACE)
    {
        ++face->count;
    }
    if (alignment >= 0.90F)
    {
        sweep->visited |= 1U << index;
    }
    return sweep->visited == (1U << COMPASS_FACE_COUNT) - 1U && _compass_fit(sweep, result);
}
