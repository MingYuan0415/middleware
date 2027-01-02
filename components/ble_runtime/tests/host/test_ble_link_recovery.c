#include <assert.h>
#include <stdint.h>
#include "ble_link_recovery.h"

#define SEC_US UINT64_C(1000000)

static ble_link_recovery_t s_recovery;

static void _init(bool eligible, uint16_t handle)
{
    s_recovery = (ble_link_recovery_t)
    {
        .policy = { .authentication_timeout_ms = 30000, .authentication_grace_ms = 5000,
                    .recovery_cooldown_ms = 120000, .reconnect_cooldown_ms = 300000
                  },
    };
    ble_link_recovery_begin(&s_recovery, 7U, handle, eligible, 1000U * SEC_US);
}

/* Advance an observing ACL through warn, grace and the first terminate poll. */
static uint64_t _terminate(uint64_t now)
{
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + 30U * SEC_US) == BLE_RECOVERY_WARN);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + 35U * SEC_US - 1U) == BLE_RECOVERY_NONE);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + 35U * SEC_US) == BLE_RECOVERY_TERMINATE);
    return now + 35U * SEC_US;
}

static void _test_eligibility_and_timing(void)
{
    _init(false, 9U);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, 9999U * SEC_US) == BLE_RECOVERY_NONE);
    _init(true, 9U);
    s_recovery.policy.authentication_timeout_ms = 0U;
    ble_link_recovery_begin(&s_recovery, 7U, 9U, true, 1000U * SEC_US);
    assert(ble_link_recovery_remaining_us(&s_recovery, 9999U * SEC_US) == UINT64_MAX);
    _init(true, 9U);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, 1030U * SEC_US - 1U) == BLE_RECOVERY_NONE);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, 1030U * SEC_US) == BLE_RECOVERY_WARN);
    ble_link_recovery_authenticated(&s_recovery, 7U);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, 1100U * SEC_US) == BLE_RECOVERY_NONE);
    _init(true, 9U);
    ble_link_recovery_authenticated(&s_recovery, 7U);
    assert(ble_link_recovery_remaining_us(&s_recovery, 1030U * SEC_US) == UINT64_MAX);
    assert(!ble_link_recovery_pending(&s_recovery));
    _init(true, 0U);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 0U, true, 1030U * SEC_US) == BLE_RECOVERY_WARN);
    assert(ble_link_recovery_pending(&s_recovery));
    assert(ble_link_recovery_poll(&s_recovery, 7U, 0U, false, 1035U * SEC_US) == BLE_RECOVERY_NONE);
    assert(!ble_link_recovery_pending(&s_recovery));
    _init(true, 9U);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, false, 1030U * SEC_US) == BLE_RECOVERY_NONE);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, 2000U * SEC_US) == BLE_RECOVERY_NONE);
}

static void _test_identity_and_retries(void)
{
    _init(true, 0U);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 1U, true, 1100U * SEC_US) == BLE_RECOVERY_NONE);
    _init(true, 9U);
    assert(ble_link_recovery_poll(&s_recovery, 6U, 9U, true, 1100U * SEC_US) == BLE_RECOVERY_NONE);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, 1100U * SEC_US) == BLE_RECOVERY_NONE);
    _init(true, 9U);
    uint64_t now = _terminate(1000U * SEC_US);
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_FAILED, now);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + SEC_US / 4U - 1U) == BLE_RECOVERY_NONE);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + SEC_US / 4U) == BLE_RECOVERY_TERMINATE);
    now += SEC_US / 4U;
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_FAILED, now);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + SEC_US - 1U) == BLE_RECOVERY_NONE);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + SEC_US) == BLE_RECOVERY_TERMINATE);
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_FAILED, now + SEC_US);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + 100U * SEC_US) == BLE_RECOVERY_NONE);

    _init(true, 9U);
    now = _terminate(1000U * SEC_US);
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_ACCEPTED, now);
    assert(!ble_link_recovery_failed(&s_recovery, 7U, 8U, now + SEC_US));
    assert(ble_link_recovery_failed(&s_recovery, 7U, 9U, now + SEC_US));
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + 2U * SEC_US) == BLE_RECOVERY_TERMINATE);
}

static void _test_confirmation_and_fast_reconnect(void)
{
    _init(true, 9U);
    uint64_t now = _terminate(1000U * SEC_US);
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_ACCEPTED, now);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + 10U * SEC_US - 1U) == BLE_RECOVERY_NONE);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + 10U * SEC_US) == BLE_RECOVERY_UNCONFIRMED);
    uint64_t gate = now + 11U * SEC_US;
    assert(ble_link_recovery_disconnected(&s_recovery, 7U, 9U, true, true, false, gate));
    assert(!s_recovery.fast_after_us);
    gate += SEC_US;
    ble_link_recovery_fast_started(&s_recovery, gate);
    /* Cooldown and the 300s fast gate survive teardown and the next ACL. */
    ble_link_recovery_reset(&s_recovery);
    ble_link_recovery_begin(&s_recovery, 8U, 0U, true, gate + SEC_US);
    assert(!ble_link_recovery_disconnected(&s_recovery, 8U, 0U, true, true, false, gate + 300U * SEC_US - 1U));
    assert(!ble_link_recovery_disconnected(&s_recovery, 8U, 0U, true, true, false, gate + 300U * SEC_US));
    ble_link_recovery_begin(&s_recovery, 9U, 0U, true, gate + 300U * SEC_US);
    assert(!ble_link_recovery_disconnected(&s_recovery, 8U, 0U, true, true, false, gate + 300U * SEC_US));
    assert(ble_link_recovery_disconnected(&s_recovery, 9U, 0U, true, true, false, gate + 300U * SEC_US));

    _init(true, 9U);
    assert(!ble_link_recovery_disconnected(&s_recovery, 7U, 9U, false, true, false, 1030U * SEC_US));

    _init(true, 9U);
    assert(!ble_link_recovery_disconnected(&s_recovery, 7U, 9U, true, false, false, 2000U * SEC_US));
    _init(true, 9U);
    now = _terminate(1000U * SEC_US);
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_FAILED, now);
    assert(!ble_link_recovery_disconnected(&s_recovery, 7U, 9U, true, false, true, now + SEC_US));
    _init(true, 9U);
    now = _terminate(1000U * SEC_US);
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_ALREADY_PENDING, now);
    assert(!ble_link_recovery_disconnected(&s_recovery, 7U, 9U, true, false, true, now + SEC_US));

    _init(true, 9U);
    now = _terminate(1000U * SEC_US);
    uint32_t before = s_recovery.recoveries;
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_ACCEPTED, now);
    assert(s_recovery.recoveries == before + 1U);
    assert(ble_link_recovery_disconnected(&s_recovery, 7U, 9U, true, false, true, now + SEC_US));
    ble_link_recovery_begin(&s_recovery, 8U, 9U, true, now + 2U * SEC_US);
    assert(s_recovery.recoveries == before + 1U && s_recovery.recover_after_us > now + 2U * SEC_US);
    assert(ble_link_recovery_poll(&s_recovery, 8U, 9U, true, now + 115U * SEC_US - 1U) == BLE_RECOVERY_NONE);
    assert(ble_link_recovery_poll(&s_recovery, 8U, 9U, true, now + 115U * SEC_US) == BLE_RECOVERY_WARN);
    assert(ble_link_recovery_poll(&s_recovery, 8U, 9U, true, now + 120U * SEC_US) == BLE_RECOVERY_TERMINATE);
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_NOT_CONNECTED, now + 120U * SEC_US);
    assert(!ble_link_recovery_pending(&s_recovery));
}

static void _test_authenticated_idle_and_reused_handles(void)
{
    _init(true, 0U);
    uint64_t now = 1000U * SEC_US;
    for (uint32_t gen = 7U; gen < 37U; ++gen)
    {
        ble_link_recovery_begin(&s_recovery, gen, 0U, true, now);
        ble_link_recovery_authenticated(&s_recovery, gen - 1U);
        assert(ble_link_recovery_remaining_us(&s_recovery, now) == 30U * SEC_US);
        ble_link_recovery_authenticated(&s_recovery, gen);
        now += 1800U * SEC_US;
        assert(ble_link_recovery_remaining_us(&s_recovery, now) == UINT64_MAX);
        assert(ble_link_recovery_poll(&s_recovery, gen, 0U, true, now) == BLE_RECOVERY_NONE);
        assert(!ble_link_recovery_disconnected(&s_recovery, gen - 1U, 0U, true, true, false, now));
        assert(!ble_link_recovery_disconnected(&s_recovery, gen, 0U, true, false, false, now));
    }
    assert(!s_recovery.recoveries && !s_recovery.fast_after_us);

    _init(true, 9U);
    now = _terminate(1000U * SEC_US);
    ble_link_recovery_result(&s_recovery, BLE_RECOVERY_FAILED, now);
    ble_link_recovery_authenticated(&s_recovery, 7U);
    assert(ble_link_recovery_poll(&s_recovery, 7U, 9U, true, now + SEC_US) == BLE_RECOVERY_NONE);
    assert(!ble_link_recovery_pending(&s_recovery));
}

int main(void)
{
    _test_authenticated_idle_and_reused_handles();
    _test_eligibility_and_timing();
    _test_identity_and_retries();
    _test_confirmation_and_fast_reconnect();
    return 0;
}
