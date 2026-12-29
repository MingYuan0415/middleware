#ifndef __COMPASS_MATH_H__
#define __COMPASS_MATH_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Panel coordinates are right, top and out of the screen. */
typedef struct compass_vector
{
    float x;
    float y;
    float z;
} compass_vector_t;

/** @brief One gravity observation in m/s² and two raw field vectors in µT. */
typedef struct compass_sample
{
    compass_vector_t acceleration;
    compass_vector_t field[2];
    bool valid[2];
} compass_sample_t;

/** @brief Sensor-local hard iron and mapping into panel coordinates. */
typedef struct compass_correction
{
    compass_vector_t bias;
    float strength_ut; /**< Zero denotes an unused sensor. */
    uint32_t orientation; /**< Bit 2 flips Y and Z, bits 0..1 then rotate CCW by quarter turns. */
} compass_correction_t;

/** @brief Independently fitted corrections for the two physical sensors. */
typedef struct compass_profile
{
    compass_correction_t sensor[2];
} compass_profile_t;

/** @brief Reason to withhold a bearing, or a trustworthy magnetic heading. */
typedef enum
{
    COMPASS_OK,
    COMPASS_NO_FIELD,
    COMPASS_UNCALIBRATED,
    COMPASS_MOVING,
    COMPASS_TILTED,
    COMPASS_DISTURBED,
} compass_status_t;

/** @brief A clockwise magnetic bearing from north to the screen's upper edge. */
typedef struct compass_fix
{
    compass_status_t status;
    float heading_deg; /**< In [0, 360) only for COMPASS_OK. */
    float strength_ut;
    unsigned sensors;
} compass_fix_t;

/**
 * @brief Check finite offsets, plausible strength and valid sensor mappings.
 * @param profile Candidate persisted calibration.
 * @return True if at least one sensor is calibrated and all fields are valid.
 */
bool compass_profile_valid(const compass_profile_t *profile);

/**
 * @brief Project the screen top and magnetic field onto the local horizontal.
 * @param sample Latest paired accelerometer and field samples.
 * @param profile Valid corrections, or NULL before calibration.
 * @return Bearing and field quality. Invalid readings never reuse an old fix.
 */
compass_fix_t compass_measure(const compass_sample_t *sample, const compass_profile_t *profile);

/**
 * @brief Interpolate along the shortest arc, including across magnetic north.
 * @param from Previous heading in degrees.
 * @param to Target heading in degrees.
 * @param weight Fraction of the remaining angle, from 0 to 1.
 * @return Heading normalized to [0, 360).
 */
float compass_interpolate(float from, float to, float weight);

/**
 * @brief Round a normalized bearing to the nearest whole degree.
 * @param heading Heading in degrees.
 * @return An integer from 0 through 359.
 */
unsigned compass_degrees(float heading);

/** @brief Opaque, bounded workspace used only while the user calibrates. */
typedef struct compass_sweep compass_sweep_t;

/** @brief Allocate an empty calibration sweep, returning NULL on allocation failure. */
compass_sweep_t *compass_sweep_create(void);

/**
 * @brief Release a calibration sweep.
 * @param sweep A workspace, or NULL.
 */
void compass_sweep_destroy(compass_sweep_t *sweep);

/**
 * @brief Collect one fresh orientation, trying a fit once all six faces have been visited.
 * @param sweep Active workspace.
 * @param sample New acceleration and magnetic samples.
 * @param result Receives a validated profile only on success.
 * @return True on a complete fit. Flat spins and ambiguous fits are rejected.
 */
bool compass_sweep_add(compass_sweep_t *sweep, const compass_sample_t *sample,
                       compass_profile_t *result);

/**
 * @brief Report which panel faces have pointed up.
 * @param sweep Active workspace.
 * @return Bits for +X, -X, +Y, -Y, +Z, -Z in that order.
 */
unsigned compass_sweep_faces(const compass_sweep_t *sweep);

#ifdef __cplusplus
}
#endif

#endif /* __COMPASS_MATH_H__ */
