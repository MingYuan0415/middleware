#include <assert.h>
#include <math.h>
#include <stdint.h>
#include "../../src/imu_motion.h"

#define STEP 10000LL
#define UP 9.81f
#define DOWN (-9.81f)
#define PULSE 22.0f

static void _feed(imu_motion_detector_t *d, int64_t *t, float x, float y, float z,
                  int n, int64_t step, imu_motion_event_t expected)
{
    int seen = 0;
    for (int i = 0; i < n; ++i)
    {
        *t += step;
        imu_motion_event_t e = imu_motion_update(d, *t, x, y, z);
        assert(e == IMU_MOTION_NONE || e == expected);
        seen += (e != IMU_MOTION_NONE);
    }
    assert(seen == (expected != IMU_MOTION_NONE));
}

static void _impulses(imu_motion_detector_t *d, int64_t *t, int *sign, imu_motion_event_t expected)
{
    for (int i = 0; i < 4; ++i)
    {
        float x = *sign ? -PULSE : PULSE;
        *sign = !*sign;
        _feed(d, t, x, 0.0f, UP, 1, 60000LL, i == 3 ? expected : IMU_MOTION_NONE);
    }
}

int main(void)
{
    imu_motion_detector_t d = {0};
    int64_t t = 0;

    // Stable face-up then face-down flips; repeated down does not retrigger.
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 80, STEP, IMU_MOTION_FLIP);
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 80, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 80, STEP, IMU_MOTION_FLIP);

    // Startup face-down, short face-up, and short flips are rejected.
    d = (imu_motion_detector_t)
    {
        0
    };
    t = 0;
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 80, STEP, IMU_MOTION_NONE);
    d = (imu_motion_detector_t)
    {
        0
    };
    t = 0;
    _feed(&d, &t, 0.0f, 0.0f, UP, 10, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 80, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 50, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 80, STEP, IMU_MOTION_FLIP);

    // Long gaps reject accumulated face-down time.
    d = (imu_motion_detector_t)
    {
        0
    };
    t = 0;
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 30, STEP, IMU_MOTION_NONE);
    t += 200000;
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 80, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, DOWN, 80, STEP, IMU_MOTION_FLIP);

    // Nonfinite samples never trigger.
    d = (imu_motion_detector_t)
    {
        0
    };
    t = 0;
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, NAN, 0.0f, UP, 80, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, INFINITY, 80, STEP, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, -PULSE, 1, 60000LL, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, PULSE, 1, 60000LL, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, -PULSE, 1, 60000LL, IMU_MOTION_NONE);

    // Four alternating impulses shake; same sign and cooldown do not.
    d = (imu_motion_detector_t)
    {
        0
    };
    t = 0;
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    int sign = 0;
    _impulses(&d, &t, &sign, IMU_MOTION_SHAKE);
    _impulses(&d, &t, &sign, IMU_MOTION_NONE);
    _feed(&d, &t, 0.0f, 0.0f, UP, 110, STEP, IMU_MOTION_NONE);
    _impulses(&d, &t, &sign, IMU_MOTION_SHAKE);
    d = (imu_motion_detector_t)
    {
        0
    };
    t = 0;
    _feed(&d, &t, 0.0f, 0.0f, UP, 30, STEP, IMU_MOTION_NONE);
    for (int i = 0; i < 4; ++i)
    {
        _feed(&d, &t, PULSE, 0.0f, UP, 1, 60000LL, IMU_MOTION_NONE);
    }
    return 0;
}
