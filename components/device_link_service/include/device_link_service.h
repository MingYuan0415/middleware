#ifndef __DEVICE_LINK_SERVICE_H__
#define __DEVICE_LINK_SERVICE_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "event_bus.h"

#include "ble_runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DEVICE_LINK_SERVICE_WAIT_FOREVER UINT32_MAX

/** @brief Binding window duration in milliseconds accepted by the service. */
#define DEVICE_LINK_SERVICE_WINDOW_MS 120000U

EVENT_BUS_DECLARE_ID(DEVICE_LINK_SERVICE_MSG);

/** @brief Nonzero, boot-scoped identity of a local binding decision. */
typedef uint64_t device_link_confirmation_token_t;

/** @brief Startup exposure policy. */
typedef enum
{
    DEVICE_LINK_SERVICE_STARTUP_NORMAL = 0,
    DEVICE_LINK_SERVICE_STARTUP_FACTORY_RESET_GATED,
} device_link_service_startup_mode_t;

/** @brief Device Link service lifecycle policy. */
typedef struct device_link_service_config
{
    const ble_runtime_host_port_t *runtime_port; /**< Required, e.g. ble_runtime_port_get(). */
    uint32_t task_priority; /**< Worker task priority. */
    uint32_t window_ms; /**< Binding window duration in milliseconds. */
    ble_runtime_recovery_policy_t recovery; /**< Bound reconnect observation and recovery. */
    device_link_service_startup_mode_t startup_mode; /**< Advertising gate. */
    uint8_t firmware_major; /**< Product compatibility major version. */
    uint8_t firmware_minor; /**< Product compatibility minor version. */
    uint8_t firmware_patch; /**< Product compatibility patch version. */
} device_link_service_config_t;

/** @brief Device Link service state visible to applications. */
typedef enum
{
    DEVICE_LINK_SERVICE_STATE_STOPPED = 0,
    DEVICE_LINK_SERVICE_STATE_DISABLED,
    DEVICE_LINK_SERVICE_STATE_STARTING,
    DEVICE_LINK_SERVICE_STATE_ADVERTISING,
    DEVICE_LINK_SERVICE_STATE_CONNECTED,
    DEVICE_LINK_SERVICE_STATE_WINDOW,
    DEVICE_LINK_SERVICE_STATE_SUSPENDED,
    DEVICE_LINK_SERVICE_STATE_ERROR,
} device_link_service_state_t;

/** @brief Event-bus message subtypes published by the service. */
typedef enum
{
    DEVICE_LINK_SERVICE_MSG_SUB_TYPE_STATUS = 1,
} device_link_service_msg_sub_type_t;

#define DEVICE_LINK_SERVICE_MSG_SUB_TYPE_STATUS_SNAPSHOT \
    DEVICE_LINK_SERVICE_MSG_SUB_TYPE_STATUS

/** @brief Device Link service status snapshot. */
typedef struct device_link_service_status
{
    uint64_t generation; /**< Monotonic status generation for this boot. */
    device_link_service_state_t state; /**< Current service state. */
    int32_t last_error; /**< Local diagnostic error, never sent over BLE. */
    int32_t policy_error; /**< Last Bluetooth policy transition result. */
    int32_t revoke_error; /**< Last local revoke failure, independent of policy. */
    uint32_t window_remaining_ms; /**< Remaining binding window time. */
    bool available; /**< Service lifecycle is initialized. */
    bool enabled; /**< Effective persistent Bluetooth policy. */
    bool desired_enabled; /**< Requested target; equals enabled when idle. */
    bool transitioning; /**< Runtime is converging to the requested policy. */
    bool public_discovery; /**< Public discovery advertisement is active. */
    bool active; /**< A binding window owns the bindable advertisement. */
    bool client_connected; /**< One BLE transport client is connected. */
    bool authenticated; /**< Current ACL verified against the durable binding. */
    bool control_ready; /**< Authenticated, full control MTU and server TX indications enabled. */
    bool recovery_pending; /**< Authentication grace or automatic disconnect in progress. */
    bool fast_reconnect; /**< Non-bindable fast reconnect advertising is active. */
    uint8_t activity_flags; /**< Current BLE_RUNTIME_ACTIVITY_* business flags. */
    bool bound; /**< A durable Device Link bond is present. */
    bool repair_needed; /**< Phone must forget its old bond after a host migration. */
    bool binding_unknown; /**< Peer store not yet verified on this boot. */
    bool revoke_pending; /**< Admitted revoke awaiting durable completion. */
    bool pending_confirmation; /**< A binding awaits local confirmation. */
    device_link_confirmation_token_t confirmation_token; /**< Exact
                                                          * transaction to
                                                          * confirm. */
    uint32_t numeric_comparison; /**< Six-digit passkey, or zero. */
} device_link_service_status_t;

typedef device_link_service_status_t device_link_service_snapshot_t;

/**
 * @brief Initialize the Device Link service and start the BLE runtime.
 *
 * The service owns the ble_runtime lifecycle for its whole lifetime: the
 * selected host starts, the persistent connectable advertisement lease is
 * acquired, and the binding window machinery becomes available. A failed
 * start releases resources when teardown succeeds. If teardown fails, the
 * service retains its dependencies; finish device_link_service_deinit()
 * before retrying init.
 *
 * Lifecycle admission is exclusive but all init/deinit calls must come
 * from a single owner task (the runtime owner), as with ble_runtime.
 * Status snapshots carry a monotonic generation; consumers must ignore
 * generations that do not advance, because the initial publication may
 * race a subsequent worker publication in arrival order.
 *
 * @param[in] config Service policy, copied before the worker starts.
 * @return ESP_OK on success; otherwise an argument, lifecycle, or port error.
 */
esp_err_t device_link_service_init(const device_link_service_config_t *config);

/**
 * @brief Persist and apply the local Bluetooth enable policy.
 *
 * This API is intended for the local settings owner. It is deliberately not
 * exposed as a Device Link method: a remote peer must not be able to disable
 * the only recovery transport. The call only records the latest target; the
 * service worker persists it before changing the NimBLE runtime, so callers
 * do not need a stack that survives cache-disable flash operations and never
 * block on the BLE teardown. Repeating a target is idempotent, and the latest
 * target supersedes any queued/intermediate state. The status snapshot exposes
 * desired_enabled, enabled, transitioning, and policy_error.
 *
 * @param enabled Desired effective policy.
 * @param timeout_ms Zero returns once the target is recorded; otherwise wait
 *                   for the transition to settle, or
 *                   DEVICE_LINK_SERVICE_WAIT_FOREVER.
 * @return ESP_OK when the target is recorded (zero timeout) or the effective
 *         policy matches it; the last policy error if the transition failed;
 *         ESP_ERR_INVALID_STATE when the service is not running;
 *         ESP_ERR_TIMEOUT when a bounded wait expires (the target remains).
 */
esp_err_t device_link_service_set_enabled(bool enabled, uint32_t timeout_ms);

/**
 * @brief Release advertising after factory-reset recovery completed.
 *
 * Only valid for FACTORY_RESET_GATED startup. Init has already acquired the
 * slow non-bindable lease while advertising is paused and the reset marker is
 * still durable. This call commits visibility after the caller clears that
 * marker. A physical advertising-start failure remains owned by the runtime's
 * bounded retry state and does not fail this reset transaction.
 */
esp_err_t device_link_service_release_startup_gate(void);

/**
 * @brief Stop the service and release all resources.
 * @param[in] timeout_ms Maximum wait or DEVICE_LINK_SERVICE_WAIT_FOREVER.
 * @return ESP_OK when stopped; otherwise a lifecycle or timeout error.
 */
esp_err_t device_link_service_deinit(uint32_t timeout_ms);

/**
 * @brief Open the Numeric Comparison pairing window.
 *
 * The worker acquires a fast bindable advertisement lease and opens the
 * link session pairing window.
 *
 * @return ESP_OK when admitted, otherwise a lifecycle or queue error.
 */
esp_err_t device_link_service_open_window(void);

/**
 * @brief Close the binding window and cancel pending local confirmation.
 * @return ESP_OK when admitted or already idle; otherwise a lifecycle error.
 */
esp_err_t device_link_service_close_window(void);

/**
 * @brief Accept or deny the pending binding confirmation.
 *
 * The decision is applied serially in the service worker and must match the
 * exact token currently exposed in the status snapshot. A successful host
 * reply consumes the prompt; an injection failure keeps it available for
 * retry unless a disconnect or cancellation has already retired it.
 *
 * @param[in] token Token from the status snapshot that exposed the prompt.
 * @param[in] accept True to confirm the binding, false to deny it.
 * @return ESP_OK when admitted; otherwise a lifecycle error.
 */
esp_err_t device_link_service_confirm_binding(
    device_link_confirmation_token_t token, bool accept);

/**
 * @brief Revoke the current binding (local operation, no wire command).
 *
 * The worker journals the intent before deleting the bond/CCCD. The snapshot
 * retains the last verified binding until deletion completes. When disabled,
 * the host completes the journal on the next enable before advertising.
 *
 * @return ESP_OK on admission; check revoke_pending and revoke_error for completion.
 */
esp_err_t device_link_service_revoke_binding(void);

/**
 * @brief Report whether a binding awaits local confirmation.
 *
 * Reads the service snapshot; the fact is refreshed by the worker.
 *
 * @return True while Numeric Comparison awaits the local decision.
 */
bool device_link_service_pending_confirmation(void);

/**
 * @brief Stop the BLE host and controller before manual light sleep.
 *
 * The worker rechecks standby admission in FIFO order. An active link,
 * pairing window or reconnect requirement vetoes standby. A temporary
 * stop preserves the saved Bluetooth policy and peer store. Follow success
 * or timeout with resume on wake or rollback, as the command may run late.
 *
 * @param[in] timeout_ms Maximum wait for the state to be applied.
 * @return ESP_OK when the radio is off, ESP_ERR_INVALID_STATE on rejection,
 *         ESP_ERR_TIMEOUT, or a queue error.
 */
esp_err_t device_link_service_suspend(uint32_t timeout_ms);

/**
 * @brief Close pairing admission before explicit shutdown or restart.
 *
 * Bound and connected peers may remain until power-off. Use resume if
 * shutdown is cancelled or preparation times out.
 *
 * @param[in] timeout_ms Maximum wait for the pairing window to close.
 * @return ESP_OK when applied, ESP_ERR_TIMEOUT, or a lifecycle or queue error.
 */
esp_err_t device_link_service_prepare_shutdown(uint32_t timeout_ms);

/**
 * @brief Queue recovery after wake or rollback.
 *
 * The worker restores the runtime and slow advertising when enabled,
 * respecting any newer settings request. No pairing window opens.
 *
 * @param[in] timeout_ms Maximum wait for space in the worker queue.
 * @return ESP_OK when admitted, otherwise a timeout, lifecycle or queue error.
 */
esp_err_t device_link_service_resume(uint32_t timeout_ms);

/**
 * @brief Copy the Device Link status snapshot.
 * @param[out] status Receives the immutable status snapshot.
 * @return ESP_OK on success; otherwise an argument or lifecycle error.
 */
esp_err_t device_link_service_get_status(
    device_link_service_status_t *status);

/**
 * @brief Report whether a binding window currently owns BLE.
 * @return true while a binding window is open; false otherwise.
 */
bool device_link_service_is_active(void);

/**
 * @brief Report whether the service blocks standby.
 *
 * An open or deferred binding window, a connected ACL and Bluetooth power
 * transitions or cleanup block standby. With Bluetooth enabled, a bound or
 * unverified peer store also blocks standby to preserve reconnect advertising.
 *
 * @return true while the service requires the system to stay awake.
 */
bool device_link_service_is_busy(void);

/** @brief True for an idle authenticated ACL or bound reconnection advertising. */
bool device_link_service_can_idle(void);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_LINK_SERVICE_H__ */
