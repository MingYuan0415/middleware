#include "ble_link_metrics.h"

static int32_t _metrics_elapsed(const ble_link_metrics_t *metrics, uint64_t now_us)
{
    const uint64_t ms = (now_us - metrics->start_us) / 1000U;
    return ms > INT32_MAX ? INT32_MAX : (int32_t)ms;
}

void ble_link_metrics_start(ble_link_metrics_t *metrics, uint32_t generation, uint16_t handle, uint64_t now_us)
{
    *metrics = (ble_link_metrics_t)
    {
        .start_us = now_us,
        .generation = generation,
        .handle = handle,
        .first_att_ms = -1,
        .mtu_ms = -1,
        .auth_ms = -1,
        .control_ms = -1,
        .interval_us = -1,
        .latency = -1,
        .timeout_ms = -1,
        .mtu = 23U,
        .dle_result = -1,
        .dle_tx = -1,
        .dle_rx = -1,
        .dle_tx_us = -1,
        .dle_rx_us = -1,
        .phy_tx = -1,
        .phy_rx = -1,
    };
}

void ble_link_metrics_att(ble_link_metrics_t *metrics, uint16_t handle, uint64_t now_us)
{
    if (metrics->generation && metrics->handle == handle && metrics->first_att_ms < 0)
    {
        metrics->first_att_ms = _metrics_elapsed(metrics, now_us);
    }
}

void ble_link_metrics_mtu(ble_link_metrics_t *metrics, uint32_t generation, uint16_t mtu, uint64_t now_us)
{
    if (generation && metrics->generation == generation)
    {
        ble_link_metrics_att(metrics, metrics->handle, now_us);
        metrics->mtu = mtu;
        if (metrics->mtu_ms < 0)
        {
            metrics->mtu_ms = _metrics_elapsed(metrics, now_us);
        }
    }
}

bool ble_link_metrics_status(ble_link_metrics_t *metrics, uint32_t generation, bool authenticated,
                             bool ready, uint64_t now_us)
{
    if (!generation || metrics->generation != generation ||
            (metrics->authenticated == authenticated && metrics->control_ready == ready))
    {
        return false;
    }
    metrics->authenticated = authenticated;
    metrics->control_ready = ready;
    if (authenticated && metrics->auth_ms < 0)
    {
        metrics->auth_ms = _metrics_elapsed(metrics, now_us);
    }
    if (ready && metrics->control_ms < 0)
    {
        metrics->control_ms = _metrics_elapsed(metrics, now_us);
    }
    return true;
}
