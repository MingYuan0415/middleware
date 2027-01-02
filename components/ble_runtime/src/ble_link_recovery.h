#ifndef __BLE_LINK_RECOVERY_H__
#define __BLE_LINK_RECOVERY_H__

#include "ble_runtime.h"
#include "ble_link_operation.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    BLE_RECOVERY_IDLE,
    BLE_RECOVERY_OBSERVING,
    BLE_RECOVERY_GRACE,
    BLE_RECOVERY_RETRY,
    BLE_RECOVERY_SUBMITTED,
    BLE_RECOVERY_FAULT,
} ble_recovery_phase_t;

typedef enum
{
    BLE_RECOVERY_NONE,
    BLE_RECOVERY_WARN,
    BLE_RECOVERY_TERMINATE,
    BLE_RECOVERY_UNCONFIRMED,
} ble_recovery_action_t;

typedef enum
{
    BLE_RECOVERY_ACCEPTED,
    BLE_RECOVERY_ALREADY_PENDING,
    BLE_RECOVERY_NOT_CONNECTED,
    BLE_RECOVERY_FAILED,
} ble_recovery_result_t;

/** @brief The link owner serializes all updates. Cooldowns outlive a single ACL. */
typedef struct ble_link_recovery
{
    ble_runtime_recovery_policy_t policy;
    ble_link_operation_identity_t identity;
    ble_recovery_phase_t phase;
    uint64_t deadline_us;
    uint64_t recover_after_us;
    uint64_t fast_after_us;
    uint32_t recoveries;
    uint8_t attempts;
    bool local;
} ble_link_recovery_t;

/** @brief Arm only for a bound, non-pairing ACL. Preserve boot-scoped cooldowns. */
void ble_link_recovery_begin(ble_link_recovery_t *state, uint32_t generation, uint16_t handle,
                             bool eligible, uint64_t now_us);
/** @brief Retire observation on teardown without forgiving a recent recovery. */
void ble_link_recovery_reset(ble_link_recovery_t *state);
/** @brief A verified ACL is never monitored for inactivity or missing subscriptions. */
void ble_link_recovery_authenticated(ble_link_recovery_t *state, uint32_t generation);
/** @brief Return UINT64_MAX when the timer owner can sleep indefinitely. */
uint64_t ble_link_recovery_remaining_us(const ble_link_recovery_t *state, uint64_t now_us);
/** @brief True during grace, bounded retry and confirmation wait. */
bool ble_link_recovery_pending(const ble_link_recovery_t *state);
/** @brief Host only. Check current identity and permission immediately before submission. */
ble_recovery_action_t ble_link_recovery_poll(ble_link_recovery_t *state,
        uint32_t generation, uint16_t handle, bool permitted, uint64_t now_us);
/** @brief Record the synchronous outcome for the exact host submission. */
void ble_link_recovery_result(ble_link_recovery_t *state, ble_recovery_result_t result, uint64_t now_us);
/** @brief Route an asynchronous controller failure to the matching submission. */
bool ble_link_recovery_failed(ble_link_recovery_t *state, uint32_t generation, uint16_t handle, uint64_t now_us);
/** @brief Retire the exact physical ACL and return whether to start fast public advertising. */
bool ble_link_recovery_disconnected(ble_link_recovery_t *state, uint32_t generation, uint16_t handle,
                                    bool eligible, bool link_loss, bool local_reason, uint64_t now_us);
/** @brief Charge the cooldown when the host starts fast public advertising. */
void ble_link_recovery_fast_started(ble_link_recovery_t *state, uint64_t now_us);

#ifdef __cplusplus
}
#endif

#endif /* __BLE_LINK_RECOVERY_H__ */
