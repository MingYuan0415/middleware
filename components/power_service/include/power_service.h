#ifndef __POWER_SERVICE_H__
#define __POWER_SERVICE_H__

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "event_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Power information returned by the board PMU.
 */
typedef struct power_info
{
    uint16_t battery_voltage_mv; /**< Battery voltage in millivolts. */
    int8_t battery_percent;      /**< Estimated battery percentage. */
    bool is_charging;            /**< Whether charging is active. */
    bool is_discharging;         /**< Battery discharge confirmed by hardware. */
    bool is_vbus_connected;      /**< Whether an external VBUS is present. */
    int16_t battery_current_ma;  /**< Signed cell current, positive into the battery. */
    bool battery_current_valid;  /**< True for a measured current, including zero. */
} power_info_t;

/**
 * @brief Cached power sample and its validity metadata.
 */
typedef struct power_service_snapshot
{
    power_info_t info;      /**< Most recent successful power sample. */
    int64_t sampled_at_ms;  /**< Monotonic sample time in milliseconds. */
    bool valid;             /**< Whether info contains a current sample. */
    uint32_t battery_power_mw; /**< Cell power magnitude when valid and current is known. */
} power_service_snapshot_t;

/** @brief One consumed AXP2101 interrupt-status observation. */
typedef struct power_service_irq_event
{
    uint32_t status;        /**< Latched AXP2101 interrupt-status bits. */
    int64_t observed_at_ms; /**< Monotonic observation time in milliseconds. */
} power_service_irq_event_t;

/** @brief Product-owned PMU worker configuration. */
typedef struct power_service_config
{
    uint32_t poll_interval_ms;     /**< Regular telemetry sampling period. */
    uint32_t irq_poll_interval_ms; /**< PMU interrupt polling period. */
    uint32_t task_priority;        /**< FreeRTOS worker priority. */
} power_service_config_t;

/**
 * @brief Board operations used to sample power hardware.
 */
typedef struct power_service_power_ops
{
    bool (*is_available)(void);                 /**< Optional availability probe. */
    esp_err_t (*get_info)(power_info_t *info);  /**< Required sample operation. */
    esp_err_t (*poll_irq)(uint32_t *status);    /**< Optional latched IRQ poll. */
    /** Optional worker-only diagnostic sample and momentary output requests. */
    void (*diagnostics)(bool active, bool motor, bool led, float field_ut[2][3], bool valid[2]);
    bool has_status_led; /**< Whether a software-controlled status LED is fitted. */
} power_service_power_ops_t;

/** @brief Two independent magnetic field samples in microtesla. */
typedef struct power_service_diagnostics
{
    float field_ut[2][3]; /**< Sensor, then X/Y/Z. */
    bool valid[2];        /**< Whether this sensor returned a sample. */
    bool has_status_led;  /**< Hardware supports the LED pulse. */
    int64_t sampled_at_us; /**< Monotonic sample time in microseconds. */
} power_service_diagnostics_t;

/**
 * @brief Start or stop sampling while the diagnostic page is visible.
 * @param active True on resume, false on pause or unmount.
 * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED without diagnostic hardware.
 */
esp_err_t power_service_diagnostics_enable(bool active);

/**
 * @brief Start or stop foreground magnetometer sampling.
 * @param active True to request sampling, false to release the request.
 * @return ESP_OK on success, ESP_ERR_NOT_SUPPORTED without diagnostic hardware.
 */
esp_err_t power_service_magnetometer_enable(bool active);

/**
 * @brief Copy cached diagnostic samples without touching the bus.
 * @param snapshot Receives per-sensor validity and hardware features.
 * @return ESP_OK on supported hardware, or an error if unavailable.
 */
esp_err_t power_service_get_diagnostics(power_service_diagnostics_t *snapshot);

/**
 * @brief Queue one bounded actuator self-test on the power worker.
 * @param led True selects the optional status LED, false selects the motor.
 * @return ESP_OK if queued, or an error if absent or not active.
 */
esp_err_t power_service_test_output(bool led);

EVENT_BUS_DECLARE_ID(POWER_SERVICE_MSG);

/**
 * @brief Event-bus message subtypes published by the power service.
 */
typedef enum
{
    POWER_SERVICE_MSG_SUB_TYPE_SNAPSHOT_UPDATE = 1, /**< Latest UI snapshot. */
    POWER_SERVICE_MSG_SUB_TYPE_AVAILABILITY_CHANGED, /**< Validity edge. */
    POWER_SERVICE_MSG_SUB_TYPE_IRQ, /**< Non-coalesced PMU interrupt edge. */
} power_service_msg_sub_type_t;

/**
 * @brief Register the board power operations before service initialization.
 *
 * @param ops provides the operations to copy into the service.
 *
 * @return ESP_OK on success; ESP_ERR_INVALID_ARG for invalid operations;
 *         ESP_ERR_INVALID_STATE while the service is active.
 *
 * @warning Call from task context before power_service_init().
 */
esp_err_t power_service_register_power_ops(const power_service_power_ops_t *ops);

/**
 * @brief Start the sampling worker and take the first sample immediately.
 *
 * @return ESP_OK on success; ESP_ERR_NO_MEM when worker resources cannot be
 *         allocated; ESP_ERR_INVALID_STATE during another lifecycle change.
 *
 * @warning Call from task context.
 */
esp_err_t power_service_init(const power_service_config_t *config);

/**
 * @brief Stop and join the worker, then clear registered board operations.
 *
 * @return ESP_OK on success; ESP_ERR_INVALID_STATE when called from the worker
 *         or when the lifecycle state is inconsistent.
 *
 * @warning This is a blocking task-context operation. The caller must prevent
 *          concurrent public API calls before deinitialization.
 */
esp_err_t power_service_deinit(void);

/**
 * @brief Pause sampling after the current PMU transaction completes.
 *
 * @note A timeout cancels the pending pause and waits once more for RUNNING,
 *       while still returning ESP_ERR_TIMEOUT. UINT32_MAX waits forever.
 *
 * @param timeout_ms is the maximum wait in milliseconds.
 *
 * @return ESP_OK when paused; ESP_ERR_TIMEOUT on timeout;
 *         ESP_ERR_INVALID_STATE when the service cannot be paused.
 *
 * @warning This is a blocking task-context operation.
 */
esp_err_t power_service_suspend(uint32_t timeout_ms);

/**
 * @brief Resume sampling after a successful or pending pause.
 *
 * @param timeout_ms is the maximum wait in milliseconds; UINT32_MAX waits
 *                   forever.
 *
 * @return ESP_OK when running; ESP_ERR_TIMEOUT on timeout;
 *         ESP_ERR_INVALID_STATE when the service cannot be resumed.
 *
 * @warning This is a blocking task-context operation.
 */
esp_err_t power_service_resume(uint32_t timeout_ms);

/**
 * @brief Copy the cached snapshot without accessing the PMU.
 *
 * @param snapshot receives the cached sample and validity flag.
 *
 * @return ESP_OK while the service is initialized, including when the snapshot
 *         is invalid; otherwise ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE.
 */
esp_err_t power_service_get_snapshot(power_service_snapshot_t *snapshot);

/**
 * @brief Copy the most recent valid power information from the cache.
 *
 * @param info receives the cached power information.
 *
 * @return ESP_OK for a valid sample; otherwise ESP_ERR_INVALID_ARG or
 *         ESP_ERR_INVALID_STATE.
 */
esp_err_t power_service_get_info(power_info_t *info);

#ifdef __cplusplus
}
#endif /* __cplusplus */

#endif /* __POWER_SERVICE_H__ */
