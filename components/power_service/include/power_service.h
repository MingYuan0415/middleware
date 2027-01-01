#ifndef __POWER_SERVICE_H__
#define __POWER_SERVICE_H__

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "event_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Charger phase when reported by a PMU. */
typedef enum
{
    POWER_CHARGE_UNKNOWN,
    POWER_CHARGE_TRICKLE,
    POWER_CHARGE_PRECHARGE,
    POWER_CHARGE_CONSTANT_CURRENT,
    POWER_CHARGE_CONSTANT_VOLTAGE,
    POWER_CHARGE_COMPLETE,
    POWER_CHARGE_STOPPED,
} power_charge_phase_t;

/** @brief Optional fuel gauge words, normalized by the hardware adapter. */
typedef enum
{
    POWER_GAUGE_REMAINING_MAH,
    POWER_GAUGE_FULL_MAH,
    POWER_GAUGE_AVERAGE_MA,
    POWER_GAUGE_EMPTY_MIN,
    POWER_GAUGE_FULL_MIN,
    POWER_GAUGE_AVERAGE_MW,
    POWER_GAUGE_INTERNAL_DECIC,
    POWER_GAUGE_CYCLES,
    POWER_GAUGE_HEALTH_PERCENT,
    POWER_GAUGE_DESIGN_MAH,
    POWER_GAUGE_COUNT,
} power_gauge_metric_t;

/** @brief Independent validity bits distinguish a missing measurement from zero. */
typedef struct power_gauge_snapshot
{
    bool supported;
    bool profile_mismatch; /**< A required design capacity is missing or differs from the board's value. */
    uint32_t valid_mask;
    int32_t values[POWER_GAUGE_COUNT];
    int64_t sampled_at_ms;
} power_gauge_snapshot_t;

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
    bool battery_full;           /**< Hardware-confirmed full state. */
    bool pmu_present;            /**< PMU supports charger and supply diagnostics. */
    bool pmu_temperature_valid;  /**< The PMU die temperature is in range. */
    int16_t pmu_temperature_decic; /**< PMU die temperature in tenths of a degree C. */
    uint16_t system_voltage_mv;  /**< System rail voltage in millivolts. */
    uint16_t vbus_voltage_mv;    /**< VBUS voltage in millivolts when connected. */
    power_charge_phase_t charge_phase;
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

/**
 * @brief Test one reading in a completed gauge cache.
 * @param gauge Cached gauge snapshot.
 * @param metric Requested reading.
 * @return True when the requested word is available.
 */
static inline bool power_gauge_valid(const power_gauge_snapshot_t *gauge, power_gauge_metric_t metric)
{
    return gauge && gauge->supported && (unsigned)metric < POWER_GAUGE_COUNT &&
           (gauge->valid_mask & (1U << (unsigned)metric)) != 0;
}

/**
 * @brief Query gauge time to charge or discharge.
 * @param sample Basic sample defining the current direction.
 * @param gauge Cached extended readings.
 * @return Estimated minutes, or zero if unavailable.
 */
static inline uint16_t power_service_estimate_minutes(const power_service_snapshot_t *sample,
        const power_gauge_snapshot_t *gauge)
{
    if (!sample || !sample->valid || sample->info.battery_percent < 0 ||
            sample->info.battery_full || sample->info.is_charging == sample->info.is_discharging)
    {
        return 0;
    }
    const power_gauge_metric_t metric = sample->info.is_charging ?
                                        POWER_GAUGE_FULL_MIN : POWER_GAUGE_EMPTY_MIN;
    if (!power_gauge_valid(gauge, metric))
    {
        return 0;
    }
    const int32_t minutes = gauge->values[metric];
    return minutes > 0 && minutes < UINT16_MAX ? (uint16_t)minutes : 0;
}

/** @brief Device states used for elapsed time and cell current accounting. */
typedef enum
{
    POWER_MODE_ACTIVE,
    POWER_MODE_DIM,
    POWER_MODE_SCREEN_OFF,
    POWER_MODE_STANDBY,
    POWER_MODE_COUNT,
} power_mode_t;

/** @brief Physical source of a light-sleep wake or an unsuccessful transaction. */
typedef enum
{
    POWER_WAKE_NONE,
    POWER_WAKE_KEY,
    POWER_WAKE_WRIST,
    POWER_WAKE_TIMER,
    POWER_WAKE_OTHER,
    POWER_WAKE_FAILED,
    POWER_WAKE_COUNT,
} power_wake_reason_t;

/** @brief Current averages include only actual gauge measurements in this state. */
typedef struct power_mode_usage
{
    uint64_t duration_ms;
    uint32_t samples;
    int32_t average_ma;
} power_mode_usage_t;

/** @brief In-memory statistics for the current service lifetime. */
typedef struct power_service_stats
{
    power_mode_usage_t modes[POWER_MODE_COUNT];
    power_wake_reason_t last_wake;
    uint32_t wakes[POWER_WAKE_COUNT];
    uint32_t wake_count;
} power_service_stats_t;

/** @brief Track a display transition and suspend foreground sensor work while off. */
void power_service_set_display_mode(power_mode_t mode);

/** @brief Attribute measured sleep time to standby and record the wake source. */
void power_service_record_wake(power_wake_reason_t reason, int64_t sleep_us);

/** @brief Mark the first sample of a connected standby window while the screen is off. */
void power_service_begin_idle(void);

/** @brief Attribute successful sleep time and window current samples without a manual wake. */
void power_service_record_idle(int64_t sleep_us);

/** @brief Copy the current statistics, including the ongoing display interval. */
esp_err_t power_service_get_stats(power_service_stats_t *stats);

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
    /** Optional synchronous cache observer on the power worker, without service locks. */
    void (*observe)(const power_service_snapshot_t *snapshot);
} power_service_config_t;

/**
 * @brief Board operations used to sample power hardware.
 */
typedef struct power_service_power_ops
{
    bool (*is_available)(void);                 /**< Optional availability probe. */
    esp_err_t (*get_info)(power_info_t *info);  /**< Required sample operation. */
    esp_err_t (*poll_irq)(uint32_t *status);    /**< Optional latched IRQ poll. */
    /** Worker-only sampling and output requests. Return bit i for raw magnetic
     * overflow on sensor i and leave its valid flag clear. */
    uint8_t (*diagnostics)(bool active, bool motor, bool led, float field_ut[2][3], bool valid[2]);
    bool has_status_led; /**< Whether a software-controlled status LED is fitted. */
    /** Optional bounded pulse. Passing two zeroes cancels the current pulse. */
    esp_err_t (*motor_pulse)(uint8_t duty_percent, uint16_t duration_ms);
    /** Read one optional gauge word. Only the power worker calls this. */
    esp_err_t (*read_gauge)(power_gauge_metric_t metric, int32_t *value);
    uint16_t gauge_design_mah; /**< Expected design capacity in mAh, or zero to skip the check. */
} power_service_power_ops_t;

/** @brief Request a fresh basic and gauge sample without doing I/O in the caller. */
void power_service_refresh(void);

/**
 * @brief Select 1 s basic and 5 s extended sampling while a battery page is visible.
 * @param active True on resume, false on pause.
 */
void power_service_battery_enable(bool active);

/**
 * @brief Copy the extended cache without performing any bus transactions.
 * @param snapshot Output cache with supported false for hardware without a fuel gauge.
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG for NULL or ESP_ERR_INVALID_STATE before startup.
 */
esp_err_t power_service_get_gauge(power_gauge_snapshot_t *snapshot);

/** @brief Motor effects scheduled by the power worker. */
typedef enum
{
    POWER_HAPTIC_STOP,
    POWER_HAPTIC_TAP,
    POWER_HAPTIC_CONFIRM,
    POWER_HAPTIC_ALERT,
} power_haptic_t;

/**
 * @brief Queue feedback without waiting for hardware. Alerts survive standby.
 * @param effect A single tap, confirmation, double alert or cancellation.
 * @param strength Intensity from 1 to 3, ignored for cancellation.
 * @return ESP_OK on acceptance, or an error for unsupported hardware, invalid
 *         parameters or paused interaction feedback.
 */
esp_err_t power_service_haptic_request(power_haptic_t effect, uint8_t strength);

/** @brief True during motor output and its short vibration settling interval. */
bool power_service_haptic_busy(void);

/** @brief Two independent magnetic field samples in microtesla. */
typedef struct power_service_diagnostics
{
    float field_ut[2][3]; /**< Sensor, then X/Y/Z. */
    bool valid[2];        /**< Whether this sensor returned a sample. */
    uint8_t overflow_mask; /**< Bit i marks raw overflow, distinct from a missing sensor. */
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
