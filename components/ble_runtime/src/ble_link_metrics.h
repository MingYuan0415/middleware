#ifndef __BLE_LINK_METRICS_H__
#define __BLE_LINK_METRICS_H__

#include <stdbool.h>
#include <stdint.h>

/** @brief Host-owned link observations. Negative values indicate missing events. */
typedef struct ble_link_metrics
{
    uint64_t start_us;
    uint32_t generation;
    uint16_t handle;
    int32_t first_att_ms;
    int32_t mtu_ms;
    int32_t auth_ms;
    int32_t control_ms;
    int32_t interval_us;
    int32_t latency;
    int32_t timeout_ms;
    uint16_t mtu;
    int dle_result;
    int dle_tx;
    int dle_rx;
    int dle_tx_us;
    int dle_rx_us;
    int phy_tx;
    int phy_rx;
    bool authenticated;
    bool control_ready;
} ble_link_metrics_t;

/** @brief Start an accepted connection, with the default fixed ATT bearer MTU. */
void ble_link_metrics_start(ble_link_metrics_t *metrics, uint32_t generation, uint16_t handle, uint64_t now_us);
/** @brief Record the first observable ATT activity, excluding restored subscriptions. */
void ble_link_metrics_att(ble_link_metrics_t *metrics, uint16_t handle, uint64_t now_us);
/** @brief Record fixed bearer MTU, preserving the first exchange time. */
void ble_link_metrics_mtu(ble_link_metrics_t *metrics, uint32_t generation, uint16_t mtu, uint64_t now_us);
/** @brief Return true on a current authentication or readiness transition. */
bool ble_link_metrics_status(ble_link_metrics_t *metrics, uint32_t generation, bool authenticated,
                             bool ready, uint64_t now_us);

#endif /* __BLE_LINK_METRICS_H__ */
