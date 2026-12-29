#include "connectivity_manager.h"

#include <stddef.h>
#include <string.h>

_Static_assert(sizeof(bool) == 1U,
               "status snapshot validation requires one-byte booleans");

/** @brief Check boolean representations before the bytes are read as typed fields. */
static bool _connectivity_status_bools_valid(const uint8_t *bytes)
{
    static const size_t offsets[] =
    {
        offsetof(connectivity_manager_status_snapshot_t, available),
        offsetof(connectivity_manager_status_snapshot_t, radio_available),
        offsetof(connectivity_manager_status_snapshot_t, saved_profile),
        offsetof(connectivity_manager_status_snapshot_t, profile_persisted),
        offsetof(connectivity_manager_status_snapshot_t, wifi_enabled),
        offsetof(connectivity_manager_status_snapshot_t, manual_hold),
        offsetof(connectivity_manager_status_snapshot_t, radio_idle_timeout),
        offsetof(connectivity_manager_status_snapshot_t, recovery_waiting),
        offsetof(connectivity_manager_status_snapshot_t, recovery_closing),
        offsetof(connectivity_manager_status_snapshot_t, operation_canceled),
        offsetof(connectivity_manager_status_snapshot_t, operation_complete),
    };
    for (size_t i = 0U; i < sizeof(offsets) / sizeof(offsets[0]); ++i)
    {
        if (bytes[offsets[i]] > 1U)
        {
            return false;
        }
    }
    return true;
}

bool connectivity_manager_decode_status(
    const void *payload, size_t size,
    connectivity_manager_status_snapshot_t *status)
{
    if (payload == NULL || status == NULL ||
            size != sizeof(connectivity_manager_status_snapshot_t) ||
            !_connectivity_status_bools_valid(payload))
    {
        return false;
    }
    connectivity_manager_status_snapshot_t snapshot;
    memcpy(&snapshot, payload, sizeof(snapshot));
    if (snapshot.generation == 0U ||
            (snapshot.operation_complete && snapshot.operation_id == 0U) ||
            snapshot.state < CONNECTIVITY_MANAGER_STATE_OFFLINE ||
            snapshot.state > CONNECTIVITY_MANAGER_STATE_SUSPENDED ||
            snapshot.failure < CONNECTIVITY_MANAGER_FAILURE_NONE ||
            snapshot.failure > CONNECTIVITY_MANAGER_FAILURE_INTERNAL ||
            snapshot.connected_security < CONNECTIVITY_MANAGER_SECURITY_OPEN ||
            snapshot.connected_security > CONNECTIVITY_MANAGER_SECURITY_UNSUPPORTED ||
            memchr(snapshot.ssid, '\0', sizeof(snapshot.ssid)) == NULL ||
            memchr(snapshot.requested_ssid, '\0', sizeof(snapshot.requested_ssid)) == NULL ||
            memchr(snapshot.attempt_ssid, '\0', sizeof(snapshot.attempt_ssid)) == NULL ||
            memchr(snapshot.connected_ssid, '\0', sizeof(snapshot.connected_ssid)) == NULL)
    {
        return false;
    }
    *status = snapshot;
    return true;
}
