#include "connectivity_manager_internal.h"

static TickType_t _policy_ticks(uint32_t ms)
{
    const TickType_t ticks = pdMS_TO_TICKS(ms);
    return ticks == 0U ? 1U : ticks;
}

bool manager_sweeping(const manager_worker_t *worker)
{
    return worker->mode == MANAGER_MODE_FOREGROUND || worker->mode == MANAGER_MODE_AUTO ||
           worker->mode == MANAGER_MODE_PROBE;
}

bool manager_recovering(const manager_worker_t *worker)
{
    return worker->mode == MANAGER_MODE_AUTO && worker->config->recovery_window_ms != 0U;
}

void manager_transition(manager_worker_t *worker, manager_phase_t phase)
{
    worker->phase = phase;
    if (phase != MANAGER_PHASE_PAUSED)
    {
        worker->resume_phase = MANAGER_PHASE_IDLE;
    }
}

void manager_pause(manager_worker_t *worker, manager_phase_t resume)
{
    worker->resume_phase = resume;
    manager_transition(worker, MANAGER_PHASE_PAUSED);
}

void manager_begin_cycle(manager_worker_t *worker, manager_mode_t mode, uint8_t start,
                         connectivity_manager_operation_id_t operation, TickType_t now)
{
    const bool next_round = mode == MANAGER_MODE_AUTO && manager_recovering(worker);
    worker->mode = mode;
    worker->cycle_operation_id = operation;
    worker->cycle_start_index = start;
    worker->cycle_profile_generation = worker->profile_generation;
    worker->attempt_position = 0U;
    worker->attempt_ordinal = 0U;
    worker->cycle_scan_attempts = 0U;
    worker->cycle_attempt_count = 0U;
    worker->scan_matched_mask = 0U;
    if (!next_round)
    {
        worker->rejected_profiles = 0U;
        worker->recovery_delay_ms = 0U;
        worker->cycle_retry_deadline = now + _policy_ticks(manager_recovering(worker) ?
            worker->config->recovery_window_ms : CONNECTIVITY_MANAGER_CYCLE_MAX_MS);
    }
    manager_transition(worker, mode == MANAGER_MODE_MANUAL ?
                       MANAGER_PHASE_CONNECTING : MANAGER_PHASE_SCANNING);
}

void manager_attempt_begin(manager_worker_t *worker, uint8_t start_index)
{
    uint8_t count = 0U;
    if (start_index < worker->profile_count)
    {
        worker->candidate_order[count++] = start_index;
    }
    for (uint8_t step = 0U; step < worker->profile_count; ++step)
    {
        const uint8_t index = worker->attempt_order[step];
        if (index != start_index && count < worker->profile_count)
        {
            worker->candidate_order[count++] = index;
        }
    }
    worker->attempt_position = 0U;
    worker->attempt_ordinal = 0U;
}

uint8_t manager_attempt_next(manager_worker_t *worker)
{
    while (worker->attempt_position < worker->profile_count)
    {
        const uint8_t index = worker->candidate_order[worker->attempt_position++];
        if (index < worker->profile_count && (worker->scan_matched_mask & (1U << index)))
        {
            ++worker->attempt_ordinal;
            worker->cycle_attempt_count = 0U;
            return index;
        }
    }
    return CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
}

static bool _policy_transient(connectivity_manager_failure_t failure)
{
    return failure == CONNECTIVITY_MANAGER_FAILURE_AP_NOT_FOUND ||
           failure == CONNECTIVITY_MANAGER_FAILURE_ASSOCIATION_TIMEOUT ||
           failure == CONNECTIVITY_MANAGER_FAILURE_DHCP_TIMEOUT ||
           failure == CONNECTIVITY_MANAGER_FAILURE_LINK_LOST;
}

bool manager_retry_scan(manager_worker_t *worker, TickType_t now)
{
    if (worker->cycle_scan_attempts >= CONNECTIVITY_MANAGER_SCAN_ATTEMPTS)
    {
        return false;
    }
    manager_transition(worker, MANAGER_PHASE_SCAN_RETRY);
    worker->retry_deadline = now + _policy_ticks(CONNECTIVITY_MANAGER_SCAN_RETRY_DELAY_MS);
    return true;
}

bool manager_retry_attempt(manager_worker_t *worker, connectivity_manager_failure_t failure, TickType_t now)
{
    if (failure == CONNECTIVITY_MANAGER_FAILURE_AUTHENTICATION && manager_recovering(worker) &&
            worker->attempt_position > 0U)
    {
        worker->rejected_profiles |= (uint8_t)(1U << worker->candidate_order[worker->attempt_position - 1U]);
    }
    ++worker->cycle_attempt_count;
    if (!manager_sweeping(worker) || manager_recovering(worker) || worker->mode == MANAGER_MODE_PROBE ||
            !_policy_transient(failure) ||
            worker->cycle_attempt_count >= CONNECTIVITY_MANAGER_MAX_CONNECT_FAILURES)
    {
        return false;
    }
    manager_transition(worker, MANAGER_PHASE_ATTEMPT_RETRY);
    worker->retry_deadline = now + _policy_ticks(CONNECTIVITY_MANAGER_ATTEMPT_RETRY_DELAY_MS);
    return true;
}

static void _policy_backoff(manager_worker_t *worker, TickType_t now)
{
    const uint32_t limit = worker->config->recovery_max_delay_ms ?
                           worker->config->recovery_max_delay_ms : 60000U;
    uint32_t delay = worker->config->recovery_initial_delay_ms ?
                     worker->config->recovery_initial_delay_ms : 10000U;
    if (worker->recovery_delay_ms != 0U)
    {
        delay = worker->recovery_delay_ms > limit / 2U ? limit : worker->recovery_delay_ms * 2U;
    }
    worker->recovery_delay_ms = delay > limit ? limit : delay;
    const TickType_t ticks = _policy_ticks(worker->recovery_delay_ms);
    worker->recovery_next_scan = ticks >= worker->cycle_retry_deadline - now ?
                                 worker->cycle_retry_deadline : now + ticks;
    manager_transition(worker, MANAGER_PHASE_RECOVERY_WAIT);
}

manager_disposition_t manager_finish_cycle(manager_worker_t *worker, manager_end_t reason,
        connectivity_manager_failure_t failure, TickType_t now)
{
    const bool manual = worker->mode == MANAGER_MODE_MANUAL;
    worker->cycle_operation_id = 0U;
    worker->attempt_position = 0U;
    worker->attempt_ordinal = 0U;
    worker->scan_matched_mask = 0U;
    if (reason == MANAGER_END_FAILURE && manager_recovering(worker) &&
            (_policy_transient(failure) || failure == CONNECTIVITY_MANAGER_FAILURE_AUTHENTICATION) &&
            (int32_t)(worker->cycle_retry_deadline - now) > 0)
    {
        _policy_backoff(worker, now);
        return MANAGER_BACKOFF;
    }
    worker->mode = MANAGER_MODE_NONE;
    worker->recovery_delay_ms = 0U;
    worker->rejected_profiles = 0U;
    worker->cycle_attempt_count = 0U;
    manager_transition(worker, reason == MANAGER_END_CONNECTED ? MANAGER_PHASE_CONNECTED :
                       MANAGER_PHASE_IDLE);
    if (reason == MANAGER_END_CONNECTED)
    {
        return MANAGER_KEEP_LINK;
    }
    if (reason == MANAGER_END_CANCELED ||
            (reason == MANAGER_END_FAILURE && manual && !worker->radio_fault &&
             !worker->radio.pending && worker->radio.state == WIFI_RUNTIME_READY))
    {
        return MANAGER_IDLE_RADIO;
    }
    return MANAGER_STOP_RADIO;
}
