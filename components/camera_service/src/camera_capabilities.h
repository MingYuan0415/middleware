#ifndef __CAMERA_CAPABILITIES_H__
#define __CAMERA_CAPABILITIES_H__

#include "camera_service.h"

/** @brief Pace previews from the capture rate independently of frame geometry and controls. */
static inline camera_service_capabilities_t camera_preview_capabilities(
    const char *left_connector, uint32_t max_fps, bool mirror, bool flash)
{
    /* For slower streams wake just before the earliest possible frame, then
     * poll briefly for an exposure that takes longer. */
    const bool paced = max_fps > 0U && max_fps <= 30U;
    return (camera_service_capabilities_t)
    {
        .left_connector = left_connector,
        .mirror = mirror,
        .flash = flash,
        .initial_poll_ms = 15U,
        .next_frame_ms = paced ? 1000U / max_fps - 1U : 15U,
        .retry_frame_ms = paced ? 4U : 15U,
    };
}

#endif /* __CAMERA_CAPABILITIES_H__ */
