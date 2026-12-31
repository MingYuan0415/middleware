#ifndef __BLE_RUNTIME_H__
#define __BLE_RUNTIME_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Persist an authenticated weather override, or erase it when set is false. */
typedef esp_err_t (*ble_runtime_weather_location_fn_t)(bool set, int16_t latitude_e2,
        int16_t longitude_e2);

/** @brief Install the product handler before starting the BLE host.
 * @param handler Boot-lifetime handler, or NULL for an unavailable service.
 */
void ble_runtime_set_weather_location_handler(ble_runtime_weather_location_fn_t handler);

/** @brief Concurrent activities of an authenticated connection. */
enum
{
    BLE_RUNTIME_ACTIVITY_FILE = 1U << 0, /**< File handler in progress. */
    BLE_RUNTIME_ACTIVITY_NETWORK = 1U << 1, /**< At least one active phone socket. */
    BLE_RUNTIME_ACTIVITY_PLAYBACK = 1U << 2, /**< A phone socket carries media playback. */
    BLE_RUNTIME_ACTIVITY_DIAGNOSTICS = 1U << 3, /**< Diagnostic transaction in progress. */
};

/** @brief Device-side reconnect policy, independent of negotiated connection parameters. */
typedef struct ble_runtime_recovery_policy
{
    uint32_t authentication_timeout_ms; /**< Time to observe a bound ACL, zero disables recovery. */
    uint32_t authentication_grace_ms; /**< Allow late identity and encryption events. */
    uint32_t recovery_cooldown_ms; /**< Minimum interval between automatic disconnect sequences. */
    uint32_t reconnect_cooldown_ms; /**< Minimum interval between fast reconnects, zero disables them. */
} ble_runtime_recovery_policy_t;

/** @brief Runtime lifecycle states. */
typedef enum
{
    BLE_RUNTIME_STATE_STOPPED = 0,
    BLE_RUNTIME_STATE_STARTING,
    BLE_RUNTIME_STATE_RUNNING,
    BLE_RUNTIME_STATE_STOPPING,
    BLE_RUNTIME_STATE_FAULTED,
} ble_runtime_state_t;

/**
 * @brief Transport backend owned exclusively by the runtime.
 *
 * The port is injected so the lifecycle and all higher managers stay
 * host-testable. The product binds a single adapter that owns the host,
 * controller and any profiles sharing that controller.
 *
 * All callbacks run synchronously in the caller's context and must not call
 * back into the runtime API. Caller constraints:
 *
 * - init must not leave the host stack initialized when it fails. It may
 *   retain other resources, but then it must latch a terminal fault whose
 *   teardown returns the latched error until a device reboot; otherwise it
 *   must release everything itself on failure;
 * - start must not return before the host stack is synchronized;
 * - stop must drain callbacks and quiesce the host before returning;
 * - deinit must leave no host resources behind (a latched terminal fault is
 *   released only by reboot and returns the latched error instead).
 */
typedef struct ble_runtime_host_port
{
    /** @brief Initialize the host stack. Called once per start. */
    esp_err_t (*init)(void);

    /** @brief Start the host task and wait until the stack is synchronized. */
    esp_err_t (*start)(void);

    /**
     * @brief Stop advertising and synchronously apply the SMP pairing gate.
     *
     * The implementation must not return success until advertising is
     * stopped and the host-core gate reflects @p open. The caller resumes
     * advertising only after the surrounding security transition commits.
     */
    esp_err_t (*set_pairing_gate)(bool open);

    /**
     * @brief Verify the journaled factory-reset peer-store sweep completed.
     *
     * Called after host synchronization in factory-reset-gated mode. It
     * returns success only after every bond and persisted CCCD is absent.
     */
    esp_err_t (*reset_peer_store)(void);

    /** @brief Stop the host stack; must not return before teardown completes. */
    esp_err_t (*stop)(void);

    /** @brief Release all host resources. Called once per stop. */
    esp_err_t (*deinit)(void);

    /** @brief Device Link operations for the selected host. */
    esp_err_t (*wait_for_host_sync)(uint32_t timeout_ms);
    esp_err_t (*begin_cleanup_drain)(void);
    bool (*cleanup_pending)(void);
    esp_err_t (*storage_error)(void);
    esp_err_t (*request_disconnect)(void);
    esp_err_t (*numeric_comparison_reply)(uint64_t token, bool accept);
    void (*numeric_comparison_cancel)(void);
    esp_err_t (*revoke_binding)(void);

    /** @brief Optional upgrade hint until the phone has paired again. */
    bool (*repair_needed)(void);

    /** @brief Optional standby guard for profiles sharing this controller. */
    bool (*is_busy)(void);

    /** @brief Optional pre-start policy. The host may only call the nonblocking permission query. */
    void (*configure_recovery)(const ble_runtime_recovery_policy_t *policy, bool (*permitted)(void));
} ble_runtime_host_port_t;

/** @brief Get the product's Bluetooth host adapter. */
const ble_runtime_host_port_t *ble_runtime_port_get(void);

/**
 * @brief Runtime configuration.
 */
typedef struct ble_runtime_config
{
    const ble_runtime_host_port_t *port; /**< Transport backend, required. */
} ble_runtime_config_t;

/**
 * @brief Initialize the runtime in STOPPED state.
 *
 * STOPPED means the port holds no resources. A later start performs a full
 * init/start sequence and a stop performs the full stop/deinit teardown, so
 * restarts always run stop -> deinit -> init.
 *
 * @param[in] config Runtime configuration, kept for the runtime lifetime.
 * @return ESP_OK, ESP_ERR_INVALID_ARG, or ESP_ERR_INVALID_STATE when already
 *         initialized.
 */
esp_err_t ble_runtime_init(const ble_runtime_config_t *config);

/**
 * @brief Start the runtime: STOPPED -> STARTING -> RUNNING.
 *
 * A port start failure rolls the runtime back to STOPPED with all port
 * resources released and returns the start error, unless the rollback
 * teardown itself fails; a failed teardown leaves the runtime FAULTED and
 * returns the teardown error (cleanup errors take precedence over the start
 * error). A port init failure leaves the runtime FAULTED; the runtime keeps
 * port ownership so the outstanding teardown can be retried from FAULTED. If
 * the port init failed while holding a terminal fault (host resources
 * retained), the retried stop/deinit return the latched error and the runtime
 * stays FAULTED until reboot; if the port released everything itself, the
 * retried teardown completes and the runtime returns to STOPPED.
 *
 * @return ESP_OK, ESP_ERR_INVALID_STATE, or a port error.
 */
esp_err_t ble_runtime_start(void);

/**
 * @brief Stop the runtime: RUNNING -> STOPPING -> STOPPED.
 *
 * A successful stop releases all port resources. From FAULTED, stop retries
 * the outstanding teardown and returns to STOPPED when it succeeds.
 *
 * @return ESP_OK, ESP_ERR_INVALID_STATE, or a port error.
 */
esp_err_t ble_runtime_stop(void);

/**
 * @brief Deinitialize the runtime.
 *
 * Valid from STOPPED and from FAULTED; from FAULTED it retries the outstanding
 * teardown. A failed teardown keeps the runtime FAULTED and returns the port
 * error.
 *
 * @return ESP_OK, ESP_ERR_INVALID_STATE, or a port error.
 */
esp_err_t ble_runtime_deinit(void);

/**
 * @brief Query the current runtime state.
 *
 * All lifecycle APIs, including this one, must be called serially from a
 * single owner task; port callbacks must not re-enter the runtime API.
 */
ble_runtime_state_t ble_runtime_get_state(void);

#ifdef __cplusplus
}
#endif

#endif /* __BLE_RUNTIME_H__ */
