#ifndef __BT_HEADSET_LINK_H__
#define __BT_HEADSET_LINK_H__

#include "bt_headset_service.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The worker owns the snapshot and all deadlines. Times are monotonic ms. */
typedef struct bt_headset_link
{
    bt_headset_status_t status;
    uint32_t deadline;
    bool opening;
} bt_headset_link_t;

typedef enum
{
    BT_HEADSET_WAIT,
    BT_HEADSET_OPEN,
    BT_HEADSET_CLOSE,
    BT_HEADSET_EXPIRED,
} bt_headset_action_t;

static inline void bt_headset_set_result(bt_headset_status_t *status, bt_headset_operation_t operation,
        esp_err_t result)
{
    status->last_error = result;
    status->failed_operation = result == ESP_OK ? BT_HEADSET_OP_NONE : operation;
}

/** @brief Select a saved or nearby device from idle. The worker cancels inquiry. */
bool bt_headset_link_select(bt_headset_link_t *link, const bt_headset_address_t *address, uint32_t now);

/** @brief Cancel all retries. Return true when an A2DP disconnect must be sent. */
bool bt_headset_link_cancel(bt_headset_link_t *link, uint32_t now);

/** @brief Accept a completed open only while its request is outstanding. */
bool bt_headset_link_connected(bt_headset_link_t *link, const bt_headset_address_t *address);

/** @brief Finish a selected open or connection and schedule any remaining retry. */
void bt_headset_link_lost(bt_headset_link_t *link, bool abnormal, uint32_t now);

/** @brief Advance the current deadline and return one action for the worker. */
bt_headset_action_t bt_headset_link_poll(bt_headset_link_t *link, uint32_t now);

#ifdef __cplusplus
}
#endif

#endif /* __BT_HEADSET_LINK_H__ */
