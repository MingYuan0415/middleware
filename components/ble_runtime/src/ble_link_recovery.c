#include "ble_link_recovery.h"

#define BLE_RECOVERY_MAX_ATTEMPTS 3U
#define BLE_RECOVERY_CONFIRM_US UINT64_C(10000000)

static uint64_t _recovery_us(uint32_t ms)
{
    return (uint64_t)ms * 1000U;
}

static bool _recovery_current(const ble_link_recovery_t *state, uint32_t generation, uint16_t handle)
{
    return generation && state->identity.generation == generation && state->identity.conn_handle == handle;
}

void ble_link_recovery_reset(ble_link_recovery_t *state)
{
    state->identity = (ble_link_operation_identity_t)
    {
        0
    };
    state->phase = BLE_RECOVERY_IDLE;
    state->attempts = 0U;
    state->local = false;
}

void ble_link_recovery_begin(ble_link_recovery_t *state, uint32_t generation, uint16_t handle,
                             bool eligible, uint64_t now_us)
{
    ble_link_recovery_reset(state);
    if (!eligible || !generation)
    {
        return;
    }
    state->identity = (ble_link_operation_identity_t)
    {
        .generation = generation,
        .conn_handle = handle,
        .kind = BLE_LINK_OPERATION_TERMINATE,
    };
    if (state->policy.authentication_timeout_ms)
    {
        state->phase = BLE_RECOVERY_OBSERVING;
        state->deadline_us = now_us + _recovery_us(state->policy.authentication_timeout_ms);
        /* Keep the visible grace short even when this ACL arrived in cooldown. */
        const uint64_t grace = _recovery_us(state->policy.authentication_grace_ms);
        if (state->deadline_us + grace < state->recover_after_us)
        {
            state->deadline_us = state->recover_after_us - grace;
        }
    }
}

void ble_link_recovery_authenticated(ble_link_recovery_t *state, uint32_t generation)
{
    if (generation == state->identity.generation && state->phase != BLE_RECOVERY_SUBMITTED)
    {
        state->phase = BLE_RECOVERY_IDLE;
    }
}

uint64_t ble_link_recovery_remaining_us(const ble_link_recovery_t *state, uint64_t now_us)
{
    if (state->phase == BLE_RECOVERY_IDLE || state->phase == BLE_RECOVERY_FAULT)
    {
        return UINT64_MAX;
    }
    return now_us >= state->deadline_us ? 0U : state->deadline_us - now_us;
}

bool ble_link_recovery_pending(const ble_link_recovery_t *state)
{
    return state->phase == BLE_RECOVERY_GRACE || state->phase == BLE_RECOVERY_RETRY ||
           state->phase == BLE_RECOVERY_SUBMITTED;
}

ble_recovery_action_t ble_link_recovery_poll(ble_link_recovery_t *state,
        uint32_t generation, uint16_t handle, bool permitted, uint64_t now_us)
{
    if (ble_link_recovery_remaining_us(state, now_us) != 0U)
    {
        return BLE_RECOVERY_NONE;
    }
    if (!_recovery_current(state, generation, handle))
    {
        ble_link_recovery_reset(state);
        return BLE_RECOVERY_NONE;
    }
    if (state->phase == BLE_RECOVERY_SUBMITTED)
    {
        /* The physical ACL remains authoritative, including after a missed callback. */
        state->phase = BLE_RECOVERY_FAULT;
        return BLE_RECOVERY_UNCONFIRMED;
    }
    if (!permitted)
    {
        state->phase = BLE_RECOVERY_IDLE;
        return BLE_RECOVERY_NONE;
    }
    if (state->phase == BLE_RECOVERY_OBSERVING)
    {
        state->phase = BLE_RECOVERY_GRACE;
        state->deadline_us = now_us + _recovery_us(state->policy.authentication_grace_ms);
        return BLE_RECOVERY_WARN;
    }
    ++state->attempts;
    return BLE_RECOVERY_TERMINATE;
}

void ble_link_recovery_result(ble_link_recovery_t *state, ble_recovery_result_t result, uint64_t now_us)
{
    state->local = result == BLE_RECOVERY_ACCEPTED;
    if (state->local || result == BLE_RECOVERY_ALREADY_PENDING)
    {
        state->phase = BLE_RECOVERY_SUBMITTED;
        state->deadline_us = now_us + BLE_RECOVERY_CONFIRM_US;
        if (state->local)
        {
            ++state->recoveries;
            state->recover_after_us = now_us + _recovery_us(state->policy.recovery_cooldown_ms);
        }
    }
    else if (result == BLE_RECOVERY_NOT_CONNECTED || state->attempts >= BLE_RECOVERY_MAX_ATTEMPTS)
    {
        state->phase = BLE_RECOVERY_FAULT;
        state->recover_after_us = now_us + _recovery_us(state->policy.recovery_cooldown_ms);
    }
    else
    {
        state->phase = BLE_RECOVERY_RETRY;
        state->deadline_us = now_us + _recovery_us(state->attempts == 1U ? 250U : 1000U);
    }
}

bool ble_link_recovery_failed(ble_link_recovery_t *state, uint32_t generation, uint16_t handle, uint64_t now_us)
{
    if (!_recovery_current(state, generation, handle) || state->phase != BLE_RECOVERY_SUBMITTED)
    {
        return false;
    }
    ble_link_recovery_result(state, BLE_RECOVERY_FAILED, now_us);
    return true;
}

bool ble_link_recovery_disconnected(ble_link_recovery_t *state, uint32_t generation, uint16_t handle,
                                    bool eligible, bool link_loss, bool local_reason, uint64_t now_us)
{
    if (!_recovery_current(state, generation, handle))
    {
        return false;
    }
    const bool fast = eligible && state->policy.reconnect_cooldown_ms &&
                      (link_loss || (local_reason && state->local)) && now_us >= state->fast_after_us;
    ble_link_recovery_reset(state);
    return fast;
}

void ble_link_recovery_fast_started(ble_link_recovery_t *state, uint64_t now_us)
{
    state->fast_after_us = now_us + _recovery_us(state->policy.reconnect_cooldown_ms);
}
