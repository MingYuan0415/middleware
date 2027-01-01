#define DBG_TAG "power_service"
#include "mt_log.h"

#include "power_service.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#if CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU0 || \
    CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU1
    #include "freertos/idf_additions.h"
#endif
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

EVENT_BUS_DEFINE_ID(POWER_SERVICE_MSG);

#define POWER_SERVICE_CMD_START  BIT0
#define POWER_SERVICE_CMD_PAUSE  BIT1
#define POWER_SERVICE_CMD_RESUME BIT2
#define POWER_SERVICE_CMD_STOP   BIT3
#define POWER_SERVICE_CMD_UPDATE (1U << 4)
#define POWER_SERVICE_EVENT_RUNNING BIT0
#define POWER_SERVICE_EVENT_PAUSED  BIT1
#define POWER_SERVICE_EVENT_STOPPED BIT2
#define POWER_SERVICE_FAILURE_LOG_INTERVAL 12U
#define POWER_SERVICE_IRQ_FAILURE_LOG_INTERVAL 120U
#define POWER_SERVICE_DIAGNOSTIC_SAMPLE_MS 1000U
#define GAUGE_FOREGROUND_MS 5000
#define GAUGE_BACKGROUND_MS 30000
#define GAUGE_DESIGN_MS 3600000
#define HAPTIC_ALERT_REPEAT_MS 175
#define HAPTIC_SETTLE_MS 200
#define HAPTIC_TEST_MS 180

typedef enum
{
    POWER_SERVICE_STATE_STOPPED = 0,
    POWER_SERVICE_STATE_STARTING,
    POWER_SERVICE_STATE_RUNNING,
    POWER_SERVICE_STATE_PAUSE_PENDING,
    POWER_SERVICE_STATE_PAUSED,
    POWER_SERVICE_STATE_RESUME_PENDING,
    POWER_SERVICE_STATE_STOPPING,
} power_service_state_t;

typedef struct
{
    power_haptic_t effect;
    uint8_t strength;
    bool pending;
    int64_t repeat_ms;
    int64_t end_ms;
    int64_t test_end_ms;
} power_haptic_state_t;

static power_haptic_state_t s_haptic;
static power_service_power_ops_t s_power_ops;
static power_service_config_t s_config;
static power_service_diagnostics_t s_diagnostics;
static bool s_diagnostics_active;
static bool s_magnetometer_active;
static bool s_test_motor;
static bool s_test_led;
static uint32_t s_diagnostics_epoch;
static atomic_uint s_worker_notifications;
static bool s_power_ops_registered;
static bool s_initialized;
static TaskHandle_t s_worker;
static EventGroupHandle_t s_worker_events;
static SemaphoreHandle_t s_control_mutex;
static power_service_state_t s_state = POWER_SERVICE_STATE_STOPPED;
static power_service_snapshot_t s_snapshot;
static power_gauge_snapshot_t s_gauge;
static bool s_battery_active;
static bool s_refresh;
static power_service_stats_t s_stats;
static int64_t s_current_sum[POWER_MODE_COUNT];
static struct
{
    uint32_t samples;
    int64_t current_sum;
    bool active;
} s_idle_start;
static int64_t s_mode_since_ms;
static power_mode_t s_mode;
static power_service_irq_event_t s_pending_irq_event;
static bool s_irq_event_pending;
static atomic_bool s_worker_event_tail_complete = true;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_snapshot_lock = portMUX_INITIALIZER_UNLOCKED;

static TickType_t _timeout_to_ticks(uint32_t timeout_ms)
{
    TickType_t result;
    if (timeout_ms == UINT32_MAX)
    {
        result = portMAX_DELAY;
    }
    else
    {
        uint64_t ticks = ((uint64_t)timeout_ms *
                          (uint64_t)configTICK_RATE_HZ + 999ULL) / 1000ULL;
        if (timeout_ms > 0 && ticks == 0)
        {
            ticks = 1;
        }
        if (ticks >= (uint64_t)portMAX_DELAY)
        {
            ticks = (uint64_t)portMAX_DELAY - 1ULL;
        }
        result = (TickType_t)ticks;
    }
    return result;
}

static void _wait_for_worker_event_tail(void)
{
    while (!atomic_load_explicit(&s_worker_event_tail_complete,
                                 memory_order_acquire))
    {
        vTaskDelay(1);
    }
}

static void _publish_snapshot(uint32_t subtype,
                              const power_service_snapshot_t *snapshot,
                              uint32_t flags)
{
    _Static_assert(sizeof(*snapshot) <= EVENT_BUS_MAX_UI_PAYLOAD_SIZE,
                   "power snapshot exceeds the UI payload capacity");
    const esp_err_t result = event_bus_publish(
                                 POWER_SERVICE_MSG, subtype, snapshot, sizeof(*snapshot), flags);
    if (result != ESP_OK)
    {
        LOG_W("snapshot publish failed: 0x%x", result);
    }
}

static esp_err_t _publish_pending_irq(void)
{
    if (!s_irq_event_pending)
    {
        return ESP_OK;
    }

    _Static_assert(sizeof(power_service_irq_event_t) <= EVENT_BUS_MAX_UI_PAYLOAD_SIZE,
                   "power irq event exceeds the UI payload capacity");
    const power_service_irq_event_t event = s_pending_irq_event;
    esp_err_t result = event_bus_publish(
                           POWER_SERVICE_MSG, POWER_SERVICE_MSG_SUB_TYPE_IRQ,
                           &event, sizeof(event), 0U);
    if (result == ESP_OK && s_irq_event_pending &&
            s_pending_irq_event.status == event.status &&
            s_pending_irq_event.observed_at_ms == event.observed_at_ms)
    {
        memset(&s_pending_irq_event, 0, sizeof(s_pending_irq_event));
        s_irq_event_pending = false;
    }
    return result;
}

static bool _hardware_available(void)
{
    bool available = s_power_ops_registered && s_power_ops.get_info != NULL;
    if (available && s_power_ops.is_available != NULL)
    {
        available = s_power_ops.is_available();
    }
    return available;
}

static bool _sample_hardware(power_info_t *info)
{
    bool sample_valid = false;
    if (_hardware_available())
    {
        sample_valid = s_power_ops.get_info(info) == ESP_OK;
    }
    return sample_valid;
}

static esp_err_t _poll_hardware_irq(uint32_t *status)
{
    *status = 0U;
    if (!_hardware_available())
    {
        return ESP_ERR_INVALID_STATE;
    }
    return s_power_ops.poll_irq(status);
}

static void _update_snapshot(bool sample_valid, const power_info_t *info, power_mode_t mode)
{
    power_service_snapshot_t next;
    const int64_t sample_time = sample_valid ? esp_timer_get_time() / 1000LL : 0;

    taskENTER_CRITICAL(&s_snapshot_lock);
    next = s_snapshot;
    if (sample_valid)
    {
        next.info = *info;
        next.sampled_at_ms = sample_time;
        const int32_t current = info->battery_current_ma;
        const uint32_t magnitude = (uint32_t)(current < 0 ? -current : current);
        next.battery_power_mw = info->battery_current_valid ?
                                (info->battery_voltage_mv * magnitude + 500U) / 1000U : 0;
    }
    next.valid = sample_valid;
    const bool availability_changed = next.valid != s_snapshot.valid;
    s_snapshot = next;
    if (!sample_valid || info->battery_percent < 0)
    {
        s_gauge.valid_mask = 0;
        s_gauge.sampled_at_ms = 0;
        s_gauge.profile_mismatch = false;
    }
    taskEXIT_CRITICAL(&s_snapshot_lock);

    if (s_config.observe)
    {
        s_config.observe(&next);
    }
    if (sample_valid && info->battery_current_valid)
    {
        taskENTER_CRITICAL(&s_state_lock);
        if (mode == s_mode)
        {
            ++s_stats.modes[mode].samples;
            s_current_sum[mode] += info->battery_current_ma;
        }
        taskEXIT_CRITICAL(&s_state_lock);
    }
    if (availability_changed)
    {
        _publish_snapshot(POWER_SERVICE_MSG_SUB_TYPE_AVAILABILITY_CHANGED,
                          &next, 0);
    }
    if (sample_valid || availability_changed)
    {
        _publish_snapshot(POWER_SERVICE_MSG_SUB_TYPE_SNAPSHOT_UPDATE, &next,
                          EVENT_BUS_PUBLISH_FLAG_UI_LATEST);
    }
}

static void _set_worker_state(power_service_state_t state)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_state = state;
    taskEXIT_CRITICAL(&s_state_lock);
}

/* Pin the worker across the notification outside the spinlock. */
static TaskHandle_t _pin_worker_locked(void)
{
    if (s_state != POWER_SERVICE_STATE_RUNNING)
    {
        return NULL;
    }
    atomic_fetch_add(&s_worker_notifications, 1U);
    return s_worker;
}

static void _notify_update(TaskHandle_t worker)
{
    if (worker)
    {
        xTaskNotify(worker, POWER_SERVICE_CMD_UPDATE, eSetBits);
        atomic_fetch_sub(&s_worker_notifications, 1U);
    }
}

static void _account_display_time(void)
{
    const int64_t now = esp_timer_get_time() / 1000;
    s_stats.modes[s_mode].duration_ms += now - s_mode_since_ms;
    s_mode_since_ms = now;
}

void power_service_set_display_mode(power_mode_t mode)
{
    TaskHandle_t worker = NULL;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized && (unsigned)mode <= POWER_MODE_SCREEN_OFF && s_mode != mode)
    {
        _account_display_time();
        if (mode == POWER_MODE_SCREEN_OFF || s_mode == POWER_MODE_SCREEN_OFF)
        {
            ++s_diagnostics_epoch;
            s_refresh = true;
        }
        s_mode = mode;
        s_idle_start.active = false;
        worker = _pin_worker_locked();
    }
    taskEXIT_CRITICAL(&s_state_lock);
    _notify_update(worker);
}

static void _move_sleep_from_screen_off_locked(int64_t sleep_us)
{
    _account_display_time();
    /* Move only actual sleep time out of the display-off interval, capped by
     * the elapsed interval and excluding preparation and restoration. */
    uint64_t *off = &s_stats.modes[POWER_MODE_SCREEN_OFF].duration_ms;
    const uint64_t ms = sleep_us > 0 ? (uint64_t)sleep_us / 1000U : 0;
    const uint64_t elapsed = ms < *off ? ms : *off;
    *off -= elapsed;
    s_stats.modes[POWER_MODE_STANDBY].duration_ms += elapsed;
}

void power_service_begin_idle(void)
{
    taskENTER_CRITICAL(&s_state_lock);
    s_idle_start.active = s_initialized && s_mode == POWER_MODE_SCREEN_OFF;
    s_idle_start.samples = s_stats.modes[POWER_MODE_SCREEN_OFF].samples;
    s_idle_start.current_sum = s_current_sum[POWER_MODE_SCREEN_OFF];
    taskEXIT_CRITICAL(&s_state_lock);
}

void power_service_record_idle(int64_t sleep_us)
{
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized)
    {
        _move_sleep_from_screen_off_locked(sleep_us);
        /* The gauge averages over a window. Only attribute its readings to
         * connected standby if the scheduler actually entered light sleep. */
        if (s_idle_start.active && sleep_us > 0)
        {
            power_mode_usage_t *off = &s_stats.modes[POWER_MODE_SCREEN_OFF];
            s_stats.modes[POWER_MODE_STANDBY].samples += off->samples - s_idle_start.samples;
            s_current_sum[POWER_MODE_STANDBY] += s_current_sum[POWER_MODE_SCREEN_OFF] - s_idle_start.current_sum;
            off->samples = s_idle_start.samples;
            s_current_sum[POWER_MODE_SCREEN_OFF] = s_idle_start.current_sum;
        }
        s_idle_start.active = false;
    }
    taskEXIT_CRITICAL(&s_state_lock);
}

void power_service_record_wake(power_wake_reason_t reason, int64_t sleep_us)
{
    if (reason <= POWER_WAKE_NONE || reason >= POWER_WAKE_COUNT)
    {
        return;
    }
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized)
    {
        _move_sleep_from_screen_off_locked(sleep_us);
        ++s_stats.wakes[reason];
        if (reason != POWER_WAKE_FAILED)
        {
            s_stats.last_wake = reason;
            ++s_stats.wake_count;
        }
    }
    taskEXIT_CRITICAL(&s_state_lock);
}

esp_err_t power_service_get_stats(power_service_stats_t *stats)
{
    if (!stats)
    {
        return ESP_ERR_INVALID_ARG;
    }
    int64_t sums[POWER_MODE_COUNT];
    taskENTER_CRITICAL(&s_state_lock);
    if (!s_initialized)
    {
        taskEXIT_CRITICAL(&s_state_lock);
        return ESP_ERR_INVALID_STATE;
    }
    _account_display_time();
    *stats = s_stats;
    memcpy(sums, s_current_sum, sizeof(sums));
    taskEXIT_CRITICAL(&s_state_lock);
    for (unsigned i = 0; i < POWER_MODE_COUNT; ++i)
    {
        const uint32_t count = stats->modes[i].samples;
        if (count)
        {
            const int64_t half = count / 2;
            stats->modes[i].average_ma = (int32_t)((sums[i] + (sums[i] < 0 ? -half : half)) / count);
        }
    }
    return ESP_OK;
}

esp_err_t power_service_haptic_request(power_haptic_t effect, uint8_t strength)
{
    if ((unsigned)effect > POWER_HAPTIC_ALERT ||
            (effect != POWER_HAPTIC_STOP && (strength < 1 || strength > 3)))
    {
        return ESP_ERR_INVALID_ARG;
    }
    TaskHandle_t worker = NULL;
    esp_err_t result = ESP_OK;
    const int64_t now = esp_timer_get_time() / 1000;
    taskENTER_CRITICAL(&s_state_lock);
    if (!s_initialized || !s_power_ops.motor_pulse)
    {
        result = ESP_ERR_NOT_SUPPORTED;
    }
    else if (s_state != POWER_SERVICE_STATE_RUNNING &&
             (effect == POWER_HAPTIC_TAP || effect == POWER_HAPTIC_CONFIRM))
    {
        result = ESP_ERR_INVALID_STATE;
    }
    else if (effect == POWER_HAPTIC_STOP || effect == POWER_HAPTIC_ALERT ||
             (!s_haptic.repeat_ms && now >= s_haptic.test_end_ms &&
              ((!s_haptic.pending && now >= s_haptic.end_ms) || effect > s_haptic.effect ||
               (effect == s_haptic.effect && strength != s_haptic.strength))))
    {
        s_haptic.effect = effect;
        s_haptic.strength = strength;
        s_haptic.pending = true;
        s_haptic.repeat_ms = 0;
        worker = _pin_worker_locked();
    }
    taskEXIT_CRITICAL(&s_state_lock);
    _notify_update(worker);
    return result;
}

bool power_service_haptic_busy(void)
{
    const int64_t now = esp_timer_get_time() / 1000;
    taskENTER_CRITICAL(&s_state_lock);
    const int64_t end = s_haptic.end_ms > s_haptic.test_end_ms ?
                        s_haptic.end_ms : s_haptic.test_end_ms;
    const bool busy = s_haptic.pending || s_haptic.repeat_ms ||
                      (end > 0 && now < end + HAPTIC_SETTLE_MS);
    taskEXIT_CRITICAL(&s_state_lock);
    return busy;
}

static void _worker_haptic(bool stop)
{
    if (!s_power_ops.motor_pulse)
    {
        return;
    }
    static const uint8_t duty[] = {0, 52, 74, 96};
    static const uint16_t duration_ms[] = {0, 28, 55, 85};
    const int64_t now = esp_timer_get_time() / 1000;
    taskENTER_CRITICAL(&s_state_lock);
    if (stop)
    {
        /* A timer can expire while other standby participants are parking. */
        const bool alert = s_state != POWER_SERVICE_STATE_STOPPING &&
                           s_haptic.effect == POWER_HAPTIC_ALERT &&
                           (s_haptic.pending || s_haptic.repeat_ms);
        s_haptic.pending = alert;
        s_haptic.repeat_ms = 0;
        s_haptic.end_ms = 0;
        s_haptic.test_end_ms = 0;
        taskEXIT_CRITICAL(&s_state_lock);
        (void)s_power_ops.motor_pulse(0, 0);
        return;
    }
    const bool repeat = s_haptic.repeat_ms && now >= s_haptic.repeat_ms;
    if (!s_haptic.pending && !repeat)
    {
        taskEXIT_CRITICAL(&s_state_lock);
        return;
    }
    const power_haptic_t effect = s_haptic.effect;
    const uint16_t duration = duration_ms[effect];
    const uint8_t level = duration ? duty[s_haptic.strength] : 0;
    s_haptic.pending = false;
    s_haptic.repeat_ms = effect == POWER_HAPTIC_ALERT && !repeat ? now + HAPTIC_ALERT_REPEAT_MS : 0;
    s_haptic.end_ms = now + duration;
    const bool testing = now < s_haptic.test_end_ms;
    taskEXIT_CRITICAL(&s_state_lock);
    if (!testing && s_power_ops.motor_pulse(level, duration) != ESP_OK)
    {
        LOG_W("motor pulse failed");
    }
}

static void _worker_diagnostics(bool *was_active, bool stop)
{
    if (!s_power_ops.diagnostics)
    {
        return;
    }
    taskENTER_CRITICAL(&s_state_lock);
    const bool diagnostics = s_diagnostics_active;
    const bool active = !stop && s_mode != POWER_MODE_SCREEN_OFF &&
                        (diagnostics || s_magnetometer_active);
    const uint32_t epoch = s_diagnostics_epoch;
    const bool motor = diagnostics && s_test_motor;
    if (active && motor)
    {
        s_haptic.test_end_ms = esp_timer_get_time() / 1000 + HAPTIC_TEST_MS;
    }
    const bool led = diagnostics && s_test_led;
    const int64_t last_sample_us = s_diagnostics.sampled_at_us;
    s_test_motor = false;
    s_test_led = false;
    taskEXIT_CRITICAL(&s_state_lock);
    /* A telemetry deadline or client handoff can wake us just after a field
     * read. Leave that sample intact until the next conversion. Pulse and
     * stop requests always reach the board immediately. */
    const int64_t poll_us = s_config.irq_poll_interval_ms * 1000LL;
    if (active && *was_active && !motor && !led && last_sample_us != 0 &&
            esp_timer_get_time() - last_sample_us < poll_us * 3 / 4)
    {
        return;
    }
    if (active || *was_active)
    {
        power_service_diagnostics_t sample = {0};
        sample.overflow_mask = s_power_ops.diagnostics(active, active && motor, active && led,
            sample.field_ut, sample.valid);
        sample.sampled_at_us = active ? esp_timer_get_time() : 0;
        taskENTER_CRITICAL(&s_state_lock);
        /* A pause clears the cache even if a client changed during I/O. */
        if (!active || epoch == s_diagnostics_epoch)
        {
            s_diagnostics = active ? sample : (power_service_diagnostics_t)
            {
                0
            };
        }
        taskEXIT_CRITICAL(&s_state_lock);
    }
    *was_active = active;
}

static bool _worker_pause(uint32_t commands, bool *diagnostics_active)
{
    bool stop = (commands & POWER_SERVICE_CMD_STOP) != 0;
    if ((commands & POWER_SERVICE_CMD_RESUME) != 0)
    {
        _set_worker_state(POWER_SERVICE_STATE_RUNNING);
        xEventGroupClearBits(s_worker_events, POWER_SERVICE_EVENT_PAUSED);
        xEventGroupSetBits(s_worker_events, POWER_SERVICE_EVENT_RUNNING);
    }
    else if (!stop && (commands & POWER_SERVICE_CMD_PAUSE) != 0)
    {
        _worker_haptic(true);
        _worker_diagnostics(diagnostics_active, true);
        _set_worker_state(POWER_SERVICE_STATE_PAUSED);
        xEventGroupClearBits(s_worker_events, POWER_SERVICE_EVENT_RUNNING);
        xEventGroupSetBits(s_worker_events, POWER_SERVICE_EVENT_PAUSED);

        while (!stop)
        {
            commands = 0;
            xTaskNotifyWait(0, UINT32_MAX, &commands, portMAX_DELAY);
            stop = (commands & POWER_SERVICE_CMD_STOP) != 0;
            if (!stop && (commands & POWER_SERVICE_CMD_RESUME) != 0)
            {
                _set_worker_state(POWER_SERVICE_STATE_RUNNING);
                xEventGroupClearBits(s_worker_events,
                                     POWER_SERVICE_EVENT_PAUSED);
                xEventGroupSetBits(s_worker_events,
                                   POWER_SERVICE_EVENT_RUNNING);
                break;
            }
        }
    }
    return stop;
}

static void _worker_sample(uint32_t *consecutive_failures, power_mode_t mode)
{
    power_info_t info = {0};
    const bool sample_valid = _sample_hardware(&info);
    _update_snapshot(sample_valid, &info, mode);

    if (sample_valid)
    {
        *consecutive_failures = 0U;
    }
    else
    {
        ++(*consecutive_failures);
        if (*consecutive_failures == 1U ||
                *consecutive_failures % POWER_SERVICE_FAILURE_LOG_INTERVAL == 0U)
        {
            LOG_W("PMU sample unavailable (failures=%u)",
                  (unsigned)*consecutive_failures);
        }
    }
}

static void _worker_poll_irq(uint32_t *consecutive_failures)
{
    if (s_power_ops.poll_irq == NULL)
    {
        return;
    }

    esp_err_t result = _publish_pending_irq();
    if (result != ESP_OK)
    {
        goto failed;
    }

    uint32_t status = 0U;
    result = _poll_hardware_irq(&status);
    if (result == ESP_OK)
    {
        if (status != 0U)
        {
            s_pending_irq_event.status = status;
            s_pending_irq_event.observed_at_ms =
                esp_timer_get_time() / 1000LL;
            s_irq_event_pending = true;
            result = _publish_pending_irq();
        }
        if (result == ESP_OK)
        {
            *consecutive_failures = 0U;
            return;
        }
    }

failed:
    ++(*consecutive_failures);
    if (*consecutive_failures == 1U ||
            *consecutive_failures %
            POWER_SERVICE_IRQ_FAILURE_LOG_INTERVAL == 0U)
    {
        LOG_W("PMU IRQ handling failed: 0x%x (failures=%u)", result,
              (unsigned)*consecutive_failures);
    }
}

static uint32_t _worker_wait_ms(int64_t next_sample_at_ms, bool diagnostics_active)
{
    taskENTER_CRITICAL(&s_state_lock);
    if (s_haptic.repeat_ms && s_haptic.repeat_ms < next_sample_at_ms)
    {
        next_sample_at_ms = s_haptic.repeat_ms;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (now_ms >= next_sample_at_ms)
    {
        return 1U;
    }

    const int64_t until_sample_ms = next_sample_at_ms - now_ms;
    /* Without a PMU interrupt source there is nothing to poll; wake at the
     * telemetry period instead of spinning at the IRQ polling period. */
    uint32_t wait_ms = (s_power_ops.poll_irq || diagnostics_active) ?
                       s_config.irq_poll_interval_ms : s_config.poll_interval_ms;
    if (until_sample_ms < (int64_t)wait_ms)
    {
        wait_ms = (uint32_t)until_sample_ms;
    }
    return wait_ms == 0U ? 1U : wait_ms;
}

static esp_err_t _power_sampling_request(bool *request, bool active)
{
    TaskHandle_t worker = NULL;
    esp_err_t result = ESP_ERR_NOT_SUPPORTED;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized && s_power_ops.diagnostics != NULL)
    {
        result = ESP_OK;
        if (*request != active)
        {
            *request = active;
            ++s_diagnostics_epoch;
            if (!s_diagnostics_active)
            {
                s_test_led = false;
                s_test_motor = false;
            }
            if (!s_diagnostics_active && !s_magnetometer_active)
            {
                s_diagnostics = (power_service_diagnostics_t)
                {
                    0
                };
            }
            worker = _pin_worker_locked();
        }
    }
    taskEXIT_CRITICAL(&s_state_lock);
    _notify_update(worker);
    return result;
}

esp_err_t power_service_diagnostics_enable(bool active)
{
    return _power_sampling_request(&s_diagnostics_active, active);
}

esp_err_t power_service_magnetometer_enable(bool active)
{
    return _power_sampling_request(&s_magnetometer_active, active);
}

void power_service_refresh(void)
{
    TaskHandle_t worker = NULL;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized)
    {
        s_refresh = true;
        worker = _pin_worker_locked();
    }
    taskEXIT_CRITICAL(&s_state_lock);
    _notify_update(worker);
}

void power_service_battery_enable(bool active)
{
    TaskHandle_t worker = NULL;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized && active != s_battery_active)
    {
        s_battery_active = active;
        s_refresh |= active;
        worker = _pin_worker_locked();
    }
    taskEXIT_CRITICAL(&s_state_lock);
    _notify_update(worker);
}

esp_err_t power_service_get_gauge(power_gauge_snapshot_t *snapshot)
{
    if (!snapshot)
    {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_state_lock);
    const bool ready = s_initialized;
    taskEXIT_CRITICAL(&s_state_lock);
    if (!ready)
    {
        return ESP_ERR_INVALID_STATE;
    }
    taskENTER_CRITICAL(&s_snapshot_lock);
    *snapshot = s_gauge;
    taskEXIT_CRITICAL(&s_snapshot_lock);
    if (esp_timer_get_time() / 1000 - snapshot->sampled_at_ms > 2 * GAUGE_BACKGROUND_MS)
    {
        snapshot->valid_mask = 0;
    }
    return ESP_OK;
}

esp_err_t power_service_get_diagnostics(power_service_diagnostics_t *snapshot)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = ESP_ERR_NOT_SUPPORTED;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized && s_power_ops.diagnostics != NULL)
    {
        *snapshot = s_diagnostics;
        snapshot->has_status_led = s_power_ops.has_status_led;
        result = ESP_OK;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    return result;
}

esp_err_t power_service_test_output(bool led)
{
    TaskHandle_t worker = NULL;
    esp_err_t result = ESP_ERR_INVALID_STATE;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized && s_state == POWER_SERVICE_STATE_RUNNING &&
            s_diagnostics_active && s_power_ops.diagnostics != NULL)
    {
        if (led && !s_power_ops.has_status_led)
        {
            result = ESP_ERR_NOT_SUPPORTED;
        }
        else
        {
            s_test_led |= led;
            s_test_motor |= !led;
            worker = _pin_worker_locked();
            result = ESP_OK;
        }
    }
    taskEXIT_CRITICAL(&s_state_lock);
    _notify_update(worker);
    return result;
}

typedef struct gauge_scan
{
    power_gauge_snapshot_t sample;
    unsigned index;
    int64_t design_ms;
} gauge_scan_t;

/* Yield to actuator, pause and diagnostics requests between words. Publish a
 * complete pass so an ETA cannot race a partially replaced capacity pair. */
static int64_t _worker_gauge(gauge_scan_t *scan, bool refresh, bool foreground, int64_t next_ms)
{
    if (!s_power_ops.read_gauge)
    {
        return next_ms;
    }
    const int64_t now = esp_timer_get_time() / 1000;
    const int64_t period = foreground ? GAUGE_FOREGROUND_MS : GAUGE_BACKGROUND_MS;
    taskENTER_CRITICAL(&s_snapshot_lock);
    const bool present = s_snapshot.valid && s_snapshot.info.battery_percent >= 0;
    taskEXIT_CRITICAL(&s_snapshot_lock);
    if (!present)
    {
        *scan = (gauge_scan_t)
        {
            0
        };
        return next_ms;
    }
    if (refresh)
    {
        scan->index = 0;
    }
    if (!scan->index && !refresh && scan->sample.sampled_at_ms &&
            now - scan->sample.sampled_at_ms < period)
    {
        const int64_t due = scan->sample.sampled_at_ms + period;
        return due < next_ms ? due : next_ms;
    }

    const power_gauge_metric_t metric = (power_gauge_metric_t)scan->index;
    /* A gauge may lose its RAM profile independently of the host. Check an
     * expected capacity on every pass, together with the dependent values. */
    if (metric != POWER_GAUGE_DESIGN_MAH || s_power_ops.gauge_design_mah || !scan->design_ms ||
            now - scan->design_ms >= GAUGE_DESIGN_MS)
    {
        const uint32_t bit = 1U << scan->index;
        int32_t value;
        scan->sample.valid_mask &= ~bit;
        if (s_power_ops.read_gauge(metric, &value) == ESP_OK)
        {
            scan->sample.values[metric] = value;
            scan->sample.valid_mask |= bit;
            if (metric == POWER_GAUGE_DESIGN_MAH)
            {
                scan->design_ms = now;
            }
        }
    }
    if (++scan->index < POWER_GAUGE_COUNT)
    {
        return now;
    }
    scan->index = 0;
    scan->sample.sampled_at_ms = now;
    scan->sample.supported = true;
    const bool has_design = power_gauge_valid(&scan->sample, POWER_GAUGE_DESIGN_MAH);
    const uint16_t expected = s_power_ops.gauge_design_mah;
    scan->sample.profile_mismatch = expected &&
                                    (!has_design || scan->sample.values[POWER_GAUGE_DESIGN_MAH] != expected);
    if (scan->sample.profile_mismatch)
    {
        /* Keep raw words for diagnostics. Capacity-dependent estimates are
         * not usable until this board's design capacity has been checked. */
        scan->sample.valid_mask &= ~((1U << POWER_GAUGE_REMAINING_MAH) |
                                     (1U << POWER_GAUGE_FULL_MAH) |
                                     (1U << POWER_GAUGE_CYCLES) |
                                     (1U << POWER_GAUGE_HEALTH_PERCENT) |
                                     (1U << POWER_GAUGE_EMPTY_MIN) |
                                     (1U << POWER_GAUGE_FULL_MIN));
    }
    taskENTER_CRITICAL(&s_snapshot_lock);
    s_gauge = scan->sample;
    taskEXIT_CRITICAL(&s_snapshot_lock);
    return now + period < next_ms ? now + period : next_ms;
}

static void _power_worker(void *context)
{
    (void)context;
    uint32_t commands = 0;
    xTaskNotifyWait(0, UINT32_MAX, &commands, portMAX_DELAY);
    bool diagnostics_active = false;
    bool stop = (commands & POWER_SERVICE_CMD_STOP) != 0;
    if (!stop)
    {
        stop = _worker_pause(commands, &diagnostics_active);
    }
    if (!stop)
    {
        uint32_t consecutive_failures = 0U;
        uint32_t consecutive_irq_failures = 0U;
        int64_t last_sample_ms = 0;
        power_mode_t sampled_mode = POWER_MODE_COUNT;
        gauge_scan_t scan = {0};
        for (;;)
        {
            _worker_haptic(false);
            taskENTER_CRITICAL(&s_state_lock);
            const power_mode_t mode = s_mode;
            const bool foreground = s_battery_active && mode != POWER_MODE_SCREEN_OFF;
            const bool refresh = s_refresh || (commands & (POWER_SERVICE_CMD_PAUSE | POWER_SERVICE_CMD_RESUME));
            s_refresh = false;
            const uint32_t period_ms = foreground || (s_diagnostics_active && mode != POWER_MODE_SCREEN_OFF) ?
                                       POWER_SERVICE_DIAGNOSTIC_SAMPLE_MS : s_config.poll_interval_ms;
            taskEXIT_CRITICAL(&s_state_lock);
            const int64_t now_ms = esp_timer_get_time() / 1000LL;
            if (refresh || sampled_mode != mode || now_ms - last_sample_ms >= period_ms)
            {
                _worker_sample(&consecutive_failures, mode);
                sampled_mode = mode;
                last_sample_ms = esp_timer_get_time() / 1000LL;
            }
            _worker_poll_irq(&consecutive_irq_failures);
            _worker_diagnostics(&diagnostics_active, false);

            const int64_t next_sample_at_ms = _worker_gauge(&scan, refresh, foreground,
                last_sample_ms + period_ms);
            commands = 0;
            xTaskNotifyWait(0, UINT32_MAX, &commands,
                            _timeout_to_ticks(_worker_wait_ms(next_sample_at_ms, diagnostics_active)));
            if ((commands & POWER_SERVICE_CMD_STOP) != 0 ||
                    _worker_pause(commands, &diagnostics_active))
            {
                break;
            }
        }
    }

    _worker_haptic(true);
    _worker_diagnostics(&diagnostics_active, true);
    taskENTER_CRITICAL(&s_state_lock);
    s_state = POWER_SERVICE_STATE_STOPPED;
    s_worker = NULL;
    taskEXIT_CRITICAL(&s_state_lock);
    xEventGroupSetBits(s_worker_events, POWER_SERVICE_EVENT_STOPPED);
    atomic_store_explicit(&s_worker_event_tail_complete, true,
                          memory_order_release);
    vTaskDelete(NULL);
}

esp_err_t power_service_register_power_ops(const power_service_power_ops_t *ops)
{
    if (ops == NULL || ops->get_info == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = ESP_OK;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_state != POWER_SERVICE_STATE_STOPPED || s_initialized)
    {
        result = ESP_ERR_INVALID_STATE;
    }
    else
    {
        s_diagnostics = (power_service_diagnostics_t)
        {
            0
        };
        s_diagnostics_active = false;
        s_magnetometer_active = false;
        s_battery_active = false;
        s_refresh = false;
        s_test_led = false;
        s_test_motor = false;
        s_haptic = (power_haptic_state_t)
        {
            0
        };
        s_power_ops = *ops;
        s_power_ops_registered = true;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    return result;
}

esp_err_t power_service_init(const power_service_config_t *config)
{
    if (config == NULL || config->poll_interval_ms < 1000U ||
            config->poll_interval_ms > 60000U ||
            config->irq_poll_interval_ms < 10U ||
            config->irq_poll_interval_ms > 1000U ||
            config->task_priority == 0U ||
            config->task_priority >= configMAX_PRIORITIES)
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = ESP_OK;
    bool initialize = false;
    taskENTER_CRITICAL(&s_state_lock);
    if (s_initialized)
    {
        initialize = false;
        if (s_config.poll_interval_ms != config->poll_interval_ms ||
                s_config.irq_poll_interval_ms !=
                config->irq_poll_interval_ms ||
                s_config.task_priority != config->task_priority)
        {
            result = ESP_ERR_INVALID_STATE;
        }
    }
    else if (s_state != POWER_SERVICE_STATE_STOPPED)
    {
        result = ESP_ERR_INVALID_STATE;
    }
    else
    {
        s_state = POWER_SERVICE_STATE_STARTING;
        s_config = *config;
        initialize = true;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    if (!initialize)
    {
        return result;
    }

    s_worker_events = xEventGroupCreate();
    if (s_worker_events == NULL)
    {
        result = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    s_control_mutex = xSemaphoreCreateMutex();
    if (s_control_mutex == NULL)
    {
        result = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    taskENTER_CRITICAL(&s_snapshot_lock);
    memset(&s_snapshot, 0, sizeof(s_snapshot));
    s_gauge = (power_gauge_snapshot_t)
    {
        .supported = s_power_ops.read_gauge != NULL
    };
    taskEXIT_CRITICAL(&s_snapshot_lock);
    memset(&s_pending_irq_event, 0, sizeof(s_pending_irq_event));
    s_irq_event_pending = false;
    s_stats = (power_service_stats_t)
    {
        0
    };
    memset(s_current_sum, 0, sizeof(s_current_sum));
    s_idle_start.active = false;
    s_mode = POWER_MODE_ACTIVE;
    s_mode_since_ms = esp_timer_get_time() / 1000;

    atomic_store_explicit(&s_worker_event_tail_complete, false,
                          memory_order_release);
    if (xTaskCreatePinnedToCore(
                _power_worker, "power_worker",
                CONFIG_POWER_SERVICE_TASK_STACK, NULL,
                s_config.task_priority, &s_worker,
                CONFIG_MAIN_PROJECT_TASK_CORE_ID) != pdPASS)
    {
        result = ESP_ERR_NO_MEM;
        goto cleanup;
    }
#if CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU0 || \
    CONFIG_MAIN_PROJECT_TASK_AFFINITY_CPU1
    LOG_I("task affinity name=power_worker core=%d",
          (int)xTaskGetCoreID(s_worker));
#endif

    taskENTER_CRITICAL(&s_state_lock);
    s_initialized = true;
    s_state = POWER_SERVICE_STATE_RUNNING;
    taskEXIT_CRITICAL(&s_state_lock);
    xEventGroupSetBits(s_worker_events, POWER_SERVICE_EVENT_RUNNING);
    xTaskNotify(s_worker, POWER_SERVICE_CMD_START, eSetBits);
    LOG_I("worker started (sample=%ums, irq=%ums)",
          (unsigned)s_config.poll_interval_ms,
          (unsigned)s_config.irq_poll_interval_ms);
    return ESP_OK;

cleanup:
    atomic_store_explicit(&s_worker_event_tail_complete, true,
                          memory_order_release);
    if (s_control_mutex != NULL)
    {
        vSemaphoreDelete(s_control_mutex);
        s_control_mutex = NULL;
    }
    if (s_worker_events != NULL)
    {
        vEventGroupDelete(s_worker_events);
        s_worker_events = NULL;
    }
    _set_worker_state(POWER_SERVICE_STATE_STOPPED);
    return result;
}

esp_err_t power_service_deinit(void)
{
    esp_err_t result = ESP_OK;
    const SemaphoreHandle_t control = s_control_mutex;
    TaskHandle_t worker = NULL;
    EventGroupHandle_t events = NULL;
    bool control_owned = false;
    bool stop_worker = false;

    if (control != NULL)
    {
        xSemaphoreTake(control, portMAX_DELAY);
        control_owned = true;
    }
    taskENTER_CRITICAL(&s_state_lock);
    if (!s_initialized && s_state == POWER_SERVICE_STATE_STOPPED)
    {
        memset(&s_power_ops, 0, sizeof(s_power_ops));
        s_power_ops_registered = false;
    }
    else if (xTaskGetCurrentTaskHandle() == s_worker || s_worker == NULL ||
             s_worker_events == NULL)
    {
        result = ESP_ERR_INVALID_STATE;
    }
    else
    {
        s_initialized = false;
        s_state = POWER_SERVICE_STATE_STOPPING;
        worker = s_worker;
        events = s_worker_events;
        stop_worker = true;
    }
    taskEXIT_CRITICAL(&s_state_lock);

    if (stop_worker)
    {
        while (atomic_load(&s_worker_notifications) != 0U)
        {
            vTaskDelay(1);
        }
        xTaskNotify(worker, POWER_SERVICE_CMD_STOP, eSetBits);
        xEventGroupWaitBits(events, POWER_SERVICE_EVENT_STOPPED,
                            pdFALSE, pdTRUE, portMAX_DELAY);
        _wait_for_worker_event_tail();
        vEventGroupDelete(events);
        s_worker_events = NULL;

        taskENTER_CRITICAL(&s_state_lock);
        memset(&s_power_ops, 0, sizeof(s_power_ops));
        s_power_ops_registered = false;
        taskEXIT_CRITICAL(&s_state_lock);
    }

    if (control_owned)
    {
        xSemaphoreGive(control);
    }
    if (stop_worker)
    {
        vSemaphoreDelete(control);
        s_control_mutex = NULL;
    }
    return result;
}

static esp_err_t _reserve_pause(TaskHandle_t current_task,
                                TaskHandle_t *worker,
                                EventGroupHandle_t *events,
                                bool *send_pause)
{
    esp_err_t result = ESP_ERR_INVALID_STATE;
    bool wait_for_pause = false;

    taskENTER_CRITICAL(&s_state_lock);
    if (!s_initialized || s_worker == NULL || s_worker_events == NULL ||
            current_task == s_worker)
    {
        result = ESP_ERR_INVALID_STATE;
    }
    else if (s_state == POWER_SERVICE_STATE_PAUSED)
    {
        result = ESP_OK;
    }
    else if (s_state == POWER_SERVICE_STATE_RUNNING)
    {
        s_state = POWER_SERVICE_STATE_PAUSE_PENDING;
        *send_pause = true;
        wait_for_pause = true;
    }
    else if (s_state == POWER_SERVICE_STATE_PAUSE_PENDING)
    {
        wait_for_pause = true;
    }
    if (wait_for_pause)
    {
        *worker = s_worker;
        *events = s_worker_events;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    return result;
}

static void _cancel_timed_out_pause(TaskHandle_t worker,
                                    EventGroupHandle_t events,
                                    uint32_t timeout_ms)
{
    taskENTER_CRITICAL(&s_state_lock);
    if (s_state == POWER_SERVICE_STATE_PAUSE_PENDING ||
            s_state == POWER_SERVICE_STATE_PAUSED)
    {
        s_state = POWER_SERVICE_STATE_RESUME_PENDING;
    }
    taskEXIT_CRITICAL(&s_state_lock);

    xEventGroupClearBits(events, POWER_SERVICE_EVENT_PAUSED |
                         POWER_SERVICE_EVENT_RUNNING);
    xTaskNotify(worker, POWER_SERVICE_CMD_RESUME, eSetBits);
    const EventBits_t bits = xEventGroupWaitBits(
                                 events, POWER_SERVICE_EVENT_RUNNING, pdFALSE, pdTRUE,
                                 _timeout_to_ticks(timeout_ms));
    if ((bits & POWER_SERVICE_EVENT_RUNNING) == 0)
    {
        LOG_E("pause timeout cancellation was not acknowledged");
    }
}

esp_err_t power_service_suspend(uint32_t timeout_ms)
{
    esp_err_t result = ESP_ERR_INVALID_STATE;
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const SemaphoreHandle_t control = s_control_mutex;
    bool send_pause = false;
    bool control_owned = false;
    TaskHandle_t worker = NULL;
    EventGroupHandle_t events = NULL;

    if (control == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(control, portMAX_DELAY);
    control_owned = true;

    result = _reserve_pause(current_task, &worker, &events, &send_pause);
    if (worker == NULL)
    {
        goto exit;
    }

    if (send_pause)
    {
        xEventGroupClearBits(events, POWER_SERVICE_EVENT_PAUSED);
        xTaskNotify(worker, POWER_SERVICE_CMD_PAUSE, eSetBits);
    }

    const EventBits_t bits = xEventGroupWaitBits(
                                 events, POWER_SERVICE_EVENT_PAUSED, pdFALSE, pdTRUE,
                                 _timeout_to_ticks(timeout_ms));
    result = (bits & POWER_SERVICE_EVENT_PAUSED) != 0 ?
             ESP_OK : ESP_ERR_TIMEOUT;
    if (result == ESP_ERR_TIMEOUT)
    {
        _cancel_timed_out_pause(worker, events, timeout_ms);
    }

exit:
    if (control_owned)
    {
        xSemaphoreGive(control);
    }
    return result;
}

esp_err_t power_service_resume(uint32_t timeout_ms)
{
    esp_err_t result = ESP_ERR_INVALID_STATE;
    const TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    const SemaphoreHandle_t control = s_control_mutex;
    bool wait_for_running = false;
    bool control_owned = false;
    TaskHandle_t worker = NULL;
    EventGroupHandle_t events = NULL;

    if (control == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(control, portMAX_DELAY);
    control_owned = true;

    taskENTER_CRITICAL(&s_state_lock);
    if (!s_initialized || s_worker == NULL || s_worker_events == NULL ||
            current_task == s_worker)
    {
        result = ESP_ERR_INVALID_STATE;
    }
    else if (s_state == POWER_SERVICE_STATE_RUNNING)
    {
        result = ESP_OK;
    }
    else if (s_state == POWER_SERVICE_STATE_PAUSED ||
             s_state == POWER_SERVICE_STATE_PAUSE_PENDING ||
             s_state == POWER_SERVICE_STATE_RESUME_PENDING)
    {
        s_state = POWER_SERVICE_STATE_RESUME_PENDING;
        worker = s_worker;
        events = s_worker_events;
        wait_for_running = true;
    }
    else
    {
        result = ESP_ERR_INVALID_STATE;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    if (!wait_for_running)
    {
        goto exit;
    }

    xEventGroupClearBits(events, POWER_SERVICE_EVENT_RUNNING);
    xTaskNotify(worker, POWER_SERVICE_CMD_RESUME, eSetBits);

    const EventBits_t bits = xEventGroupWaitBits(
                                 events, POWER_SERVICE_EVENT_RUNNING, pdFALSE, pdTRUE,
                                 _timeout_to_ticks(timeout_ms));
    result = (bits & POWER_SERVICE_EVENT_RUNNING) != 0 ?
             ESP_OK : ESP_ERR_TIMEOUT;

exit:
    if (control_owned)
    {
        xSemaphoreGive(control);
    }
    return result;
}

esp_err_t power_service_get_snapshot(power_service_snapshot_t *snapshot)
{
    if (snapshot == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    taskENTER_CRITICAL(&s_state_lock);
    const bool ready = s_initialized;
    taskEXIT_CRITICAL(&s_state_lock);
    if (!ready)
    {
        return ESP_ERR_INVALID_STATE;
    }

    taskENTER_CRITICAL(&s_snapshot_lock);
    *snapshot = s_snapshot;
    taskEXIT_CRITICAL(&s_snapshot_lock);
    return ESP_OK;
}

esp_err_t power_service_get_info(power_info_t *info)
{
    power_service_snapshot_t snapshot;
    if (info == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = power_service_get_snapshot(&snapshot);
    if (result != ESP_OK)
    {
        return result;
    }
    if (!snapshot.valid)
    {
        return ESP_ERR_INVALID_STATE;
    }
    *info = snapshot.info;
    return ESP_OK;
}
