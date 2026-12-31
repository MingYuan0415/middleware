#ifndef __BT_HEADSET_HOST_H__
#define __BT_HEADSET_HOST_H__

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Start the profiles on the already enabled shared Bluedroid host. */
esp_err_t bt_headset_host_start(void);

/** @brief Quiesce profile callbacks before disabling the shared controller. */
esp_err_t bt_headset_host_stop(void);

/** @brief Remove all classic bonds and saved headsets for factory reset. */
esp_err_t bt_headset_host_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* __BT_HEADSET_HOST_H__ */
