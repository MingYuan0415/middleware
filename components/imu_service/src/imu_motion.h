#pragma once

#include "imu_service.h"

typedef struct imu_motion_detector
{
    int64_t last_us;
    int64_t position_since;
    int64_t armed_until;
    int64_t impulse_start;
    int64_t impulse_us;
    int64_t cooldown_until;
    int8_t position;
    int8_t impulse_axis;
    uint8_t impulses;
} imu_motion_detector_t;

/** @brief Feed one acceleration sample in m/s², using monotonic microseconds. */
imu_motion_event_t imu_motion_update(imu_motion_detector_t *detector, int64_t now_us,
                                     float x, float y, float z);
