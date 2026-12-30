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
    compass_progress_t progress;
    unsigned failing_sensor;
    uint8_t overflow_mask;
    compass_profile_t fallback;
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

const compass_progress_t *compass_sweep_progress(const compass_sweep_t *sweep)
{
    return &sweep->progress;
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

/* Upgrade a matching one-sensor pose when the other sensor recovers.
 * Under pressure, recycle unpaired slots first so a long overload on one
 * face cannot erase that face's earlier paired observations. */
static unsigned _compass_slot(const compass_face_t *face, const compass_sample_t *sample)
{
    const bool paired = sample->valid[0] && sample->valid[1];
    unsigned upgrade = COMPASS_PER_FACE;
    for (unsigned j = 0; j < face->count; ++j)
    {
        const compass_sample_t *prior = &face->samples[j];
        if (_compass_dot(sample->acceleration, prior->acceleration) < 0.993F)
        {
            continue;
        }
        bool common = false;
        bool moved = false;
        for (unsigned i = 0; i < 2; ++i)
        {
            if (sample->valid[i] && prior->valid[i])
            {
                const compass_vector_t d = _compass_subtract(sample->field[i], prior->field[i]);
                common = true;
                moved |= _compass_dot(d, d) > 5.0F * 5.0F;
            }
        }
        if (common && !moved)
        {
            if (!paired || (prior->valid[0] && prior->valid[1]))
            {
                return COMPASS_PER_FACE;
            }
            upgrade = j;
        }
    }
    if (upgrade != COMPASS_PER_FACE)
    {
        return upgrade;
    }
    if (face->count == COMPASS_PER_FACE)
    {
        for (unsigned i = 0; i < COMPASS_PER_FACE; ++i)
        {
            const unsigned k = (face->next + i) % COMPASS_PER_FACE;
            const compass_sample_t *prior = &face->samples[k];
            if ((!prior->valid[0] && sample->valid[1]) ||
                    (!prior->valid[1] && sample->valid[0]))
            {
                return k;
            }
        }
    }
    return face->next;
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

static compass_fit_status_t _compass_center(const compass_sample_t *const samples[], unsigned n, unsigned id,
        compass_correction_t *out, compass_fit_t *fit)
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
        return COMPASS_FIT_GEOMETRY;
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
    fit->radius_sd_ut = sqrtf(fmaxf(variance, 0.0F));
    return variance < 16.0F ? COMPASS_FIT_OK : COMPASS_FIT_FIELD;
}

/* Earth's field has a constant vertical component as the board rotates.
 * Use its scatter to resolve each chip's orientation independently. Never
 * choose arbitrarily between indistinguishable mounting rotations. */
static bool _compass_orientation(const compass_sample_t *const samples[], unsigned n, unsigned id,
                                 compass_correction_t *out, compass_fit_t *fit)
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
    fit->vertical_sd_ut = sqrtf(fmaxf(best, 0.0F));
    fit->orientation = out->orientation;
    return best < 25.0F && second > best * 2.0F + 9.0F &&
           out->strength_ut * out->strength_ut - vertical_ut * vertical_ut >=
           COMPASS_MIN_HORIZONTAL_UT * COMPASS_MIN_HORIZONTAL_UT;
}

/* Two spheres can both fit perfectly while their horizontal components
 * disagree. Compare simultaneous samples in the common panel frame. */
static bool _compass_pair_consistent(compass_sweep_t *sweep, const compass_profile_t *profile)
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
    sweep->progress.pairs = pairs;
    sweep->progress.pair_rms_ut = pairs ? sqrtf(residual / pairs) : 0.0F;
    return pairs >= COMPASS_MIN_PAIRS && residual <= pairs * 8.0F * 8.0F;
}

static compass_fit_status_t _compass_fit_sensor(const compass_sweep_t *sweep, unsigned id,
        compass_fit_t *fit, compass_correction_t *out)
{
    const compass_sample_t *samples[COMPASS_FACE_COUNT * COMPASS_PER_FACE];
    *fit = (compass_fit_t)
    {
        0
    };
    bool covered = true;
    for (unsigned k = 0; k < COMPASS_FACE_COUNT; ++k)
    {
        const compass_face_t *face = &sweep->face[k];
        for (unsigned j = 0; j < face->count; ++j)
        {
            if (face->samples[j].valid[id])
            {
                samples[fit->samples++] = &face->samples[j];
                ++fit->per_face[k];
            }
        }
        covered &= fit->per_face[k] != 0;
    }
    if (!(sweep->overflow_mask & (1U << id)) && sweep->missing[id] >= COMPASS_DROPOUT_POSES)
    {
        return COMPASS_FIT_MISSING;
    }
    if (!covered || sweep->visited != (1U << COMPASS_FACE_COUNT) - 1U ||
            fit->samples < COMPASS_MIN_SAMPLES)
    {
        return COMPASS_FIT_COLLECTING;
    }
    const compass_fit_status_t status = _compass_center(samples, fit->samples, id, out, fit);
    if (status != COMPASS_FIT_OK)
    {
        return status;
    }
    if (!_compass_orientation(samples, fit->samples, id, out, fit))
    {
        return COMPASS_FIT_ORIENTATION;
    }
    const compass_profile_t single = {.sensor[0] = *out};
    return compass_profile_valid(&single) ? COMPASS_FIT_OK : COMPASS_FIT_FIELD;
}

static bool _compass_fit(compass_sweep_t *sweep, const compass_sample_t *pose,
                         compass_profile_t *result)
{
    compass_profile_t candidate = {0};
    compass_progress_t *progress = &sweep->progress;
    progress->pairs = 0;
    progress->pair_rms_ut = 0.0F;
    unsigned good = 0;
    for (unsigned id = 0; id < 2; ++id)
    {
        compass_fit_t *fit = &progress->sensor[id];
        fit->status = _compass_fit_sensor(sweep, id, fit, &candidate.sensor[id]);
        good += fit->status == COMPASS_FIT_OK;
    }

    /* Only a persistent field failure can identify a faulty peer. An ambiguous
     * rotation or disagreement between two plausible fits cannot pick a winner. */
    const unsigned other = progress->sensor[0].status == COMPASS_FIT_OK ? 1U : 0U;
    const compass_fit_status_t status = progress->sensor[other].status;
    if (good == 1U && pose->valid[0] && pose->valid[1] &&
            (status == COMPASS_FIT_GEOMETRY || status == COMPASS_FIT_FIELD))
    {
        if (sweep->failing_sensor != other)
        {
            progress->failures = 0;
        }
        sweep->failing_sensor = other;
        ++progress->failures;
    }
    else
    {
        progress->failures = 0;
    }

    /* Re-evaluate on every pose. Never keep a stale fallback once the
     * peer has a conflicting fit or the healthy fit stops passing. */
    sweep->fallback = (compass_profile_t)
    {
        0
    };
    if (good == 1U && status == COMPASS_FIT_COLLECTING &&
            (sweep->overflow_mask & (1U << other)))
    {
        sweep->fallback.sensor[1U - other] = candidate.sensor[1U - other];
    }
    if (good == 2U)
    {
        if (!_compass_pair_consistent(sweep, &candidate))
        {
            return false;
        }
    }
    else if (good == 1U && (status == COMPASS_FIT_MISSING ||
                            progress->failures >= COMPASS_DROPOUT_POSES))
    {
        candidate.sensor[other] = (compass_correction_t)
        {
            0
        };
    }
    else
    {
        return false;
    }
    *result = candidate;
    return true;
}

bool compass_sweep_fallback(const compass_sweep_t *sweep, compass_profile_t *result)
{
    if (!compass_profile_valid(&sweep->fallback))
    {
        return false;
    }
    *result = sweep->fallback;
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
        pose.valid[i] = sample->valid[i] && !(sample->overflow_mask & (1U << i)) &&
                        _compass_field_valid(sample->field[i]);
    }
    if (!pose.valid[0] && !pose.valid[1])
    {
        return false;
    }
    float alignment;
    const unsigned index = _compass_face(pose.acceleration, &alignment);
    compass_face_t *face = &sweep->face[index];
    const unsigned slot = _compass_slot(face, &pose);
    if (slot == COMPASS_PER_FACE)
    {
        return false;
    }
    for (unsigned i = 0; i < 2U; ++i)
    {
        sweep->missing[i] = pose.valid[i] ? 0U : sweep->missing[i] + 1U;
    }
    sweep->overflow_mask |= pose.overflow_mask;
    face->samples[slot] = pose;
    if (slot == face->count)
    {
        ++face->count;
    }
    if (face->count == COMPASS_PER_FACE || slot == face->next)
    {
        face->next = (slot + 1U) % COMPASS_PER_FACE;
    }
    if (alignment >= 0.90F)
    {
        sweep->visited |= 1U << index;
    }
    return _compass_fit(sweep, &pose, result);
}
