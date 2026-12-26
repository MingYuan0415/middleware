#include "connectivity_manager_internal.h"
#include "freertos/task.h"

#include <string.h>

/**
 * @brief Report whether a scan record matches one saved entry.
 *
 * The scan snapshot keeps SSID and security together, so a network whose
 * advertised security differs from the saved entry is not the saved profile.
 */
static bool _snapshot_record_saved(
    const manager_worker_t *worker, const char *ssid,
    connectivity_manager_security_t security)
{
    const size_t ssid_length = strlen(ssid);
    const uint8_t index = manager_find_profile(
                              worker, (const uint8_t *)ssid, ssid_length);

    return index != CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE &&
           (connectivity_manager_security_t)
           worker->profiles[index].security == security;
}

static void _manager_copy_ssid(char destination[], const uint8_t source[],
                               size_t length)
{
    memset(destination, 0, CONNECTIVITY_MANAGER_SSID_MAX_BYTES + 1U);
    if (length > 0U && length <= CONNECTIVITY_MANAGER_SSID_MAX_BYTES)
    {
        memcpy(destination, source, length);
    }
}

/** @brief Rebuild the password-free saved-network snapshot. */
void manager_build_profile_snapshot(const manager_worker_t *worker,
                                    connectivity_manager_profile_snapshot_t *snapshot)
{
    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->count = worker->profile_count;
    snapshot->active_index = worker->profile_count == 0U ?
                             CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE :
                             worker->active_index;
    for (uint8_t index = 0U; index < worker->profile_count; ++index)
    {
        const manager_profile_entry_t *entry = &worker->profiles[index];
        connectivity_manager_profile_info_t *info = &snapshot->profiles[index];

        _manager_copy_ssid(info->ssid, entry->ssid, entry->ssid_length);
        info->ssid_length = entry->ssid_length;
        info->security = (connectivity_manager_security_t)entry->security;
        info->active = index == snapshot->active_index ? 1U : 0U;
    }
    for (size_t index = 0U; index < CONNECTIVITY_MANAGER_MAX_PROFILES; ++index)
    {
        const uint8_t ordered = worker->attempt_order[index];

        snapshot->order[index] = ordered < worker->profile_count ?
                                 ordered : CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
    }
}

static connectivity_manager_security_t _snapshot_map_security(
    wifi_service_security_t security)
{
    switch (security)
    {
    case WIFI_SERVICE_SECURITY_OPEN:
        return CONNECTIVITY_MANAGER_SECURITY_OPEN;
    case WIFI_SERVICE_SECURITY_PERSONAL:
        return CONNECTIVITY_MANAGER_SECURITY_PERSONAL;
    case WIFI_SERVICE_SECURITY_UNSUPPORTED:
    default:
        return CONNECTIVITY_MANAGER_SECURITY_UNSUPPORTED;
    }
}

void manager_project_scan(manager_worker_t *worker, const wifi_service_scan_snapshot_t *scan)
{
    worker->scan.operation_id = worker->operation_id;
    worker->scan.last_error = scan->operation_canceled ?
                              ESP_ERR_NOT_FINISHED : scan->last_error;
    worker->scan.running = scan->state == WIFI_SERVICE_SCAN_RUNNING;
    worker->scan.matched_mask = scan->matched_mask;
    worker->scan.truncated = scan->truncated;
    worker->scan.record_count = scan->record_count <
                                CONNECTIVITY_MANAGER_MAX_SCAN_RECORDS ?
                                scan->record_count :
                                CONNECTIVITY_MANAGER_MAX_SCAN_RECORDS;
    worker->scan.operation_canceled = scan->operation_canceled;
    memset(worker->scan.records, 0, sizeof(worker->scan.records));
    for (size_t index = 0U; index < worker->scan.record_count; ++index)
    {
        connectivity_manager_scan_record_t *record =
            &worker->scan.records[index];
        memcpy(record->ssid, scan->records[index].ssid,
               sizeof(record->ssid));
        record->rssi = scan->records[index].rssi;
        record->channel = scan->records[index].channel;
        record->security = _snapshot_map_security(scan->records[index].security);
        /* Any saved entry marks the network, not only the selected one. */
        record->saved = _snapshot_record_saved(worker, record->ssid,
                                               record->security);
    }
}

static connectivity_manager_state_t _snapshot_state(const manager_worker_t *worker)
{
    if (!worker->status.available || worker->radio_fault)
    {
        return CONNECTIVITY_MANAGER_STATE_OFFLINE;
    }
    if (worker->lifecycle == MANAGER_SUSPENDED)
    {
        return CONNECTIVITY_MANAGER_STATE_SUSPENDED;
    }
    if (worker->lifecycle != MANAGER_RUNNING)
    {
        return CONNECTIVITY_MANAGER_STATE_OFFLINE;
    }
    if (worker->ipv4)
    {
        return CONNECTIVITY_MANAGER_STATE_IP_READY;
    }
    if (worker->radio_use == MANAGER_RADIO_PARKED && worker->operation_kind == MANAGER_OPERATION_NONE)
    {
        return CONNECTIVITY_MANAGER_STATE_RETRY_WAIT;
    }
    switch (worker->phase)
    {
    case MANAGER_PHASE_SCANNING:
    case MANAGER_PHASE_SCAN_RETRY:
        return CONNECTIVITY_MANAGER_STATE_SCANNING;
    case MANAGER_PHASE_CONNECTING:
        return CONNECTIVITY_MANAGER_STATE_CONNECTING;
    case MANAGER_PHASE_WAITING_IP:
        return CONNECTIVITY_MANAGER_STATE_WAITING_IP;
    case MANAGER_PHASE_ATTEMPT_RETRY:
    case MANAGER_PHASE_RECOVERY_WAIT:
        return CONNECTIVITY_MANAGER_STATE_RETRY_WAIT;
    default:
        return worker->operation_kind == MANAGER_OPERATION_SCAN ?
               CONNECTIVITY_MANAGER_STATE_SCANNING : CONNECTIVITY_MANAGER_STATE_IDLE;
    }
}

void manager_project_status(manager_worker_t *worker)
{
    connectivity_manager_status_snapshot_t *status = &worker->status;
    status->state = _snapshot_state(worker);
    status->wifi_enabled = worker->desired_enabled;
    status->manual_hold = !worker->desired_enabled;
    status->ipv4_address = worker->ipv4;
    status->saved_profile = worker->profile_count != 0U;
    status->profile_count = worker->profile_count;
    status->profile_revision = worker->profile_count ? worker->profile_revision :
                               CONNECTIVITY_MANAGER_PROFILE_REVISION_INITIAL;
    status->ssid[0] = '\0';
    if (worker->active_index < worker->profile_count)
    {
        const manager_profile_entry_t *selected = &worker->profiles[worker->active_index];
        _manager_copy_ssid(status->ssid, selected->ssid, selected->ssid_length);
    }
    const bool linked = worker->ipv4 != 0U;
    status->profile_persisted = linked ? manager_link_persisted(worker) :
                                status->saved_profile && worker->target_kind != MANAGER_TARGET_CANDIDATE;
    status->connected_ssid[0] = '\0';
    status->connected_security = CONNECTIVITY_MANAGER_SECURITY_UNSUPPORTED;
    if (linked)
    {
        _manager_copy_ssid(status->connected_ssid, worker->link.ssid, worker->link.ssid_length);
        status->connected_security = (connectivity_manager_security_t)worker->link.security;
    }
    status->attempt_ssid[0] = '\0';
    status->attempt_index = CONNECTIVITY_MANAGER_NO_ATTEMPT;
    status->attempt_ordinal = 0U;
    status->attempt_total = 0U;
    const bool attempting = worker->phase == MANAGER_PHASE_CONNECTING ||
                            worker->phase == MANAGER_PHASE_WAITING_IP ||
                            worker->phase == MANAGER_PHASE_ATTEMPT_RETRY;
    if (attempting && worker->lifecycle == MANAGER_RUNNING)
    {
        _manager_copy_ssid(status->attempt_ssid, worker->target.ssid, worker->target.ssid_length);
        if (manager_sweeping(worker) && worker->attempt_position)
        {
            status->attempt_index = worker->candidate_order[worker->attempt_position - 1U];
            status->attempt_ordinal = worker->attempt_ordinal;
            for (uint8_t index = 0U; index < worker->profile_count; ++index)
            {
                status->attempt_total += (worker->scan_matched_mask >> index) & 1U;
            }
        }
    }
    status->retry_count = worker->cycle_attempt_count;
    status->recovery_waiting = worker->phase == MANAGER_PHASE_RECOVERY_WAIT ||
                               (worker->radio_use == MANAGER_RADIO_PARKED &&
                                worker->operation_kind == MANAGER_OPERATION_NONE);
    status->recovery_closing = worker->phase == MANAGER_PHASE_RECOVERY_WAIT &&
                               worker->recovery_next_scan == worker->cycle_retry_deadline;
    status->retry_delay_ms = 0U;
    if (status->recovery_waiting || worker->phase == MANAGER_PHASE_ATTEMPT_RETRY)
    {
        const TickType_t now = worker->lifecycle == MANAGER_SUSPENDED ? worker->suspended_at : xTaskGetTickCount();
        const TickType_t due = status->recovery_waiting ? worker->recovery_next_scan : worker->retry_deadline;
        const int32_t remaining = (int32_t)(due - now);
        status->retry_delay_ms = remaining > 0 ? (uint32_t)remaining * portTICK_PERIOD_MS : 0U;
    }
}
