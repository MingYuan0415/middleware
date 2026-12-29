#include "host_freertos.h"
#include "power_service.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define TEST_WAIT_STEP_MS 1U
#define TEST_WAIT_LIMIT_MS 2000U
#define TEST_IRQ_STATUS UINT32_C(0x000a55a5)

static atomic_uint s_sample_calls;
static atomic_uint s_irq_poll_calls;
static atomic_uint s_irq_event_count;
static atomic_uint s_irq_event_attempts;
static atomic_uint s_irq_event_flags;
static atomic_uint s_irq_publish_failures;
static power_service_irq_event_t s_irq_event;
static atomic_uint s_diag_calls;
static atomic_uint s_diag_active_calls;
static atomic_uint s_diag_inactive_calls;
static atomic_uint s_diag_motor_calls;
static atomic_uint s_diag_led_calls;
static atomic_bool s_diag_phase;
static atomic_bool s_diag_saw_inactive;
static atomic_bool s_diag_active_after_inactive;
static atomic_bool s_diag_output_after_inactive;
static atomic_bool s_diag_output_when_inactive;

int64_t esp_timer_get_time(void)
{
    struct timespec now;
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * INT64_C(1000000) +
           (int64_t)now.tv_nsec / INT64_C(1000);
}

static void _sleep_ms(uint32_t milliseconds)
{
    struct timespec delay =
    {
        .tv_sec = (time_t)(milliseconds / 1000U),
        .tv_nsec = (long)(milliseconds % 1000U) * 1000000L,
    };
    (void)nanosleep(&delay, NULL);
}

static bool _wait_for_count(atomic_uint *counter, unsigned expected)
{
    for (uint32_t waited = 0U; waited < TEST_WAIT_LIMIT_MS;
            waited += TEST_WAIT_STEP_MS)
    {
        if (atomic_load_explicit(counter, memory_order_acquire) >= expected)
        {
            return true;
        }
        _sleep_ms(TEST_WAIT_STEP_MS);
    }
    return false;
}

esp_err_t event_bus_publish(event_bus_msg_id_t msg_id, uint32_t sub_type,
                            const void *payload, size_t payload_size,
                            uint32_t flags)
{
    assert(msg_id == POWER_SERVICE_MSG);
    if (sub_type == POWER_SERVICE_MSG_SUB_TYPE_IRQ)
    {
        atomic_fetch_add_explicit(&s_irq_event_attempts, 1U,
                                  memory_order_release);
        unsigned failures = atomic_load_explicit(&s_irq_publish_failures,
            memory_order_acquire);
        if (failures != 0U && atomic_compare_exchange_strong_explicit(
                    &s_irq_publish_failures, &failures, failures - 1U,
                    memory_order_acq_rel, memory_order_acquire))
        {
            return ESP_FAIL;
        }
        assert(payload != NULL);
        assert(payload_size == sizeof(s_irq_event));
        memcpy(&s_irq_event, payload, sizeof(s_irq_event));
        atomic_store_explicit(&s_irq_event_flags, flags, memory_order_relaxed);
        atomic_fetch_add_explicit(&s_irq_event_count, 1U,
                                  memory_order_release);
    }
    return ESP_OK;
}

static bool _power_available(void)
{
    return true;
}

static esp_err_t _power_get_info(power_info_t *info)
{
    assert(info != NULL);
    static const int16_t currents[] = {52, -125};
    const unsigned sample = atomic_load(&s_sample_calls);
    *info = (power_info_t)
    {
        .battery_voltage_mv = 4012U,
        .battery_current_ma = sample < 2U ? currents[sample] : 0,
        .battery_current_valid = true,
        .battery_percent = 73,
        .is_charging = true,
        .is_vbus_connected = true,
    };
    atomic_fetch_add_explicit(&s_sample_calls, 1U, memory_order_release);
    return ESP_OK;
}

static esp_err_t _power_poll_irq(uint32_t *status)
{
    assert(status != NULL);
    const unsigned call = atomic_fetch_add_explicit(
                              &s_irq_poll_calls, 1U, memory_order_acq_rel) + 1U;
    *status = 0U;
    if (call == 2U)
    {
        return ESP_FAIL;
    }
    if (call == 3U)
    {
        *status = TEST_IRQ_STATUS;
    }
    return ESP_OK;
}

static void _reset_diagnostics_observations(bool phase)
{
    atomic_store_explicit(&s_diag_calls, 0U, memory_order_release);
    atomic_store_explicit(&s_diag_active_calls, 0U, memory_order_release);
    atomic_store_explicit(&s_diag_inactive_calls, 0U, memory_order_release);
    atomic_store_explicit(&s_diag_motor_calls, 0U, memory_order_release);
    atomic_store_explicit(&s_diag_led_calls, 0U, memory_order_release);
    atomic_store_explicit(&s_diag_phase, phase, memory_order_release);
    atomic_store_explicit(&s_diag_saw_inactive, false, memory_order_release);
    atomic_store_explicit(&s_diag_active_after_inactive, false,
                          memory_order_release);
    atomic_store_explicit(&s_diag_output_after_inactive, false,
                          memory_order_release);
    atomic_store_explicit(&s_diag_output_when_inactive, false,
                          memory_order_release);
}

static void _power_diagnostics(bool active, bool motor, bool led,
                               float field_ut[2][3], bool valid[2])
{
    assert(field_ut != NULL);
    assert(valid != NULL);
    const bool saw_inactive = atomic_load_explicit(&s_diag_saw_inactive,
        memory_order_acquire);

    if (atomic_load_explicit(&s_diag_phase, memory_order_acquire))
    {
        field_ut[0][0] = -7.5f;
        field_ut[0][1] = 8.25f;
        field_ut[0][2] = 9.0f;
        field_ut[1][0] = 10.5f;
        field_ut[1][1] = 11.25f;
        field_ut[1][2] = -12.75f;
        valid[0] = false;
        valid[1] = true;
    }
    else
    {
        field_ut[0][0] = 1.5f;
        field_ut[0][1] = -2.25f;
        field_ut[0][2] = 3.75f;
        field_ut[1][0] = 4.5f;
        field_ut[1][1] = -5.75f;
        field_ut[1][2] = 6.25f;
        valid[0] = true;
        valid[1] = false;
    }

    if ((motor || led) && !active)
    {
        atomic_store_explicit(&s_diag_output_when_inactive, true,
                              memory_order_release);
    }
    if ((motor || led) && saw_inactive)
    {
        atomic_store_explicit(&s_diag_output_after_inactive, true,
                              memory_order_release);
    }
    if (active && saw_inactive)
    {
        atomic_store_explicit(&s_diag_active_after_inactive, true,
                              memory_order_release);
    }
    if (motor)
    {
        atomic_fetch_add_explicit(&s_diag_motor_calls, 1U,
                                  memory_order_release);
    }
    if (led)
    {
        atomic_fetch_add_explicit(&s_diag_led_calls, 1U,
                                  memory_order_release);
    }
    if (!active)
    {
        atomic_store_explicit(&s_diag_saw_inactive, true,
                              memory_order_release);
        atomic_fetch_add_explicit(&s_diag_inactive_calls, 1U,
                                  memory_order_release);
    }
    else
    {
        atomic_fetch_add_explicit(&s_diag_active_calls, 1U,
                                  memory_order_release);
    }
    atomic_fetch_add_explicit(&s_diag_calls, 1U, memory_order_release);
}

static void _assert_diagnostics_snapshot(
    const power_service_diagnostics_t *snapshot, bool has_status_led, bool phase)
{
    assert(snapshot->has_status_led == has_status_led);
    if (phase)
    {
        assert(snapshot->field_ut[0][0] == -7.5f);
        assert(snapshot->field_ut[0][1] == 8.25f);
        assert(snapshot->field_ut[0][2] == 9.0f);
        assert(snapshot->field_ut[1][0] == 10.5f);
        assert(snapshot->field_ut[1][1] == 11.25f);
        assert(snapshot->field_ut[1][2] == -12.75f);
        assert(!snapshot->valid[0]);
        assert(snapshot->valid[1]);
    }
    else
    {
        assert(snapshot->field_ut[0][0] == 1.5f);
        assert(snapshot->field_ut[0][1] == -2.25f);
        assert(snapshot->field_ut[0][2] == 3.75f);
        assert(snapshot->field_ut[1][0] == 4.5f);
        assert(snapshot->field_ut[1][1] == -5.75f);
        assert(snapshot->field_ut[1][2] == 6.25f);
        assert(snapshot->valid[0]);
        assert(!snapshot->valid[1]);
    }
}

static void _test_unsupported_diagnostics(const power_service_config_t *config)
{
    _reset_diagnostics_observations(false);
    const power_service_power_ops_t ops =
    {
        .is_available = _power_available,
        .get_info = _power_get_info,
        .has_status_led = true,
    };
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    assert(power_service_init(config) == ESP_OK);

    power_service_diagnostics_t snapshot = {0};
    assert(power_service_get_diagnostics(NULL) == ESP_ERR_INVALID_ARG);
    assert(power_service_get_diagnostics(&snapshot) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_magnetometer_enable(true) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_magnetometer_enable(false) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_diagnostics_enable(true) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_diagnostics_enable(false) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_test_output(false) == ESP_ERR_INVALID_STATE);
    assert(power_service_test_output(true) == ESP_ERR_INVALID_STATE);
    assert(power_service_deinit() == ESP_OK);
    assert(host_freertos_wait_for_tasks(1000U));

    assert(power_service_magnetometer_enable(true) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_magnetometer_enable(false) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_diagnostics_enable(true) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_get_diagnostics(&snapshot) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_test_output(false) == ESP_ERR_INVALID_STATE);
    assert(power_service_test_output(true) == ESP_ERR_INVALID_STATE);
}

static void _test_diagnostics_board(const power_service_config_t *config,
                                    bool has_status_led, bool phase)
{
    _reset_diagnostics_observations(phase);
    const power_service_power_ops_t ops =
    {
        .is_available = _power_available,
        .get_info = _power_get_info,
        .diagnostics = _power_diagnostics,
        .has_status_led = has_status_led,
    };
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    assert(power_service_init(config) == ESP_OK);

    power_service_diagnostics_t snapshot = {0};
    assert(power_service_get_diagnostics(NULL) == ESP_ERR_INVALID_ARG);
    assert(power_service_test_output(false) == ESP_ERR_INVALID_STATE);
    assert(power_service_test_output(true) == ESP_ERR_INVALID_STATE);
    assert(power_service_diagnostics_enable(true) == ESP_OK);
    assert(_wait_for_count(&s_diag_calls, 2U));
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    _assert_diagnostics_snapshot(&snapshot, has_status_led, phase);

    const unsigned motors_before = atomic_load_explicit(&s_diag_motor_calls,
        memory_order_acquire);
    assert(power_service_test_output(false) == ESP_OK);
    assert(_wait_for_count(&s_diag_motor_calls, motors_before + 1U));

    const unsigned leds_before = atomic_load_explicit(&s_diag_led_calls,
        memory_order_acquire);
    if (has_status_led)
    {
        assert(power_service_test_output(true) == ESP_OK);
        assert(_wait_for_count(&s_diag_led_calls, leds_before + 1U));
    }
    else
    {
        assert(power_service_test_output(true) == ESP_ERR_NOT_SUPPORTED);
        assert(atomic_load_explicit(&s_diag_led_calls, memory_order_acquire) ==
               leds_before);
    }

    if (!has_status_led)
    {
        const unsigned motors_after = atomic_load_explicit(&s_diag_motor_calls,
            memory_order_acquire);
        const unsigned leds_after = atomic_load_explicit(&s_diag_led_calls,
            memory_order_acquire);
        const unsigned inactive_before = atomic_load_explicit(
                                             &s_diag_inactive_calls,
                                             memory_order_acquire);
        assert(power_service_diagnostics_enable(false) == ESP_OK);
        assert(_wait_for_count(&s_diag_inactive_calls,
                               inactive_before + 1U));
        assert(atomic_load_explicit(&s_diag_motor_calls,
                                    memory_order_acquire) == motors_after);
        assert(atomic_load_explicit(&s_diag_led_calls,
                                    memory_order_acquire) == leds_after);
        assert(power_service_test_output(false) == ESP_ERR_INVALID_STATE);
        assert(power_service_test_output(true) == ESP_ERR_INVALID_STATE);
        assert(!atomic_load_explicit(&s_diag_output_when_inactive,
                                     memory_order_acquire));
        assert(!atomic_load_explicit(&s_diag_output_after_inactive,
                                     memory_order_acquire));
        assert(!atomic_load_explicit(&s_diag_active_after_inactive,
                                     memory_order_acquire));
        assert(power_service_deinit() == ESP_OK);
        assert(host_freertos_wait_for_tasks(1000U));
    }
    else
    {
        const unsigned motors_after = atomic_load_explicit(&s_diag_motor_calls,
            memory_order_acquire);
        const unsigned leds_after = atomic_load_explicit(&s_diag_led_calls,
            memory_order_acquire);
        const unsigned inactive_before = atomic_load_explicit(
                                             &s_diag_inactive_calls,
                                             memory_order_acquire);
        assert(power_service_deinit() == ESP_OK);
        assert(host_freertos_wait_for_tasks(1000U));
        assert(_wait_for_count(&s_diag_inactive_calls,
                               inactive_before + 1U));
        assert(atomic_load_explicit(&s_diag_motor_calls,
                                    memory_order_acquire) == motors_after);
        assert(atomic_load_explicit(&s_diag_led_calls,
                                    memory_order_acquire) == leds_after);
        assert(!atomic_load_explicit(&s_diag_output_when_inactive,
                                     memory_order_acquire));
        assert(!atomic_load_explicit(&s_diag_output_after_inactive,
                                     memory_order_acquire));
        assert(!atomic_load_explicit(&s_diag_active_after_inactive,
                                     memory_order_acquire));
    }

    assert(power_service_magnetometer_enable(true) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_magnetometer_enable(false) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_diagnostics_enable(true) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_diagnostics_enable(false) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_get_diagnostics(&snapshot) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_test_output(false) == ESP_ERR_INVALID_STATE);
    assert(power_service_test_output(true) == ESP_ERR_INVALID_STATE);
}

static void _test_diagnostics_suspend_resume(void)
{
    _reset_diagnostics_observations(false);
    const power_service_config_t config =
    {
        .poll_interval_ms = 1000U,
        .irq_poll_interval_ms = 10U,
        .task_priority = 4U,
    };
    const power_service_power_ops_t ops =
    {
        .is_available = _power_available,
        .get_info = _power_get_info,
        .diagnostics = _power_diagnostics,
        .has_status_led = true,
    };
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    assert(power_service_init(&config) == ESP_OK);

    power_service_diagnostics_t snapshot = {0};
    assert(power_service_diagnostics_enable(true) == ESP_OK);
    assert(_wait_for_count(&s_diag_active_calls, 2U));
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(snapshot.valid[0] || snapshot.valid[1]);

    assert(power_service_test_output(false) == ESP_OK);
    assert(_wait_for_count(&s_diag_motor_calls, 1U));
    assert(power_service_test_output(true) == ESP_OK);
    assert(_wait_for_count(&s_diag_led_calls, 1U));

    const unsigned inactive_before = atomic_load_explicit(
                                         &s_diag_inactive_calls,
                                         memory_order_acquire);
    assert(power_service_suspend(500U) == ESP_OK);
    assert(atomic_load_explicit(&s_diag_inactive_calls,
                                memory_order_acquire) > inactive_before);
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(!snapshot.valid[0] && !snapshot.valid[1]);

    assert(power_service_test_output(false) == ESP_ERR_INVALID_STATE);
    assert(power_service_test_output(true) == ESP_ERR_INVALID_STATE);
    const unsigned diag_calls_paused = atomic_load_explicit(&s_diag_calls,
        memory_order_acquire);
    const unsigned active_paused = atomic_load_explicit(&s_diag_active_calls,
        memory_order_acquire);
    const unsigned motors_paused = atomic_load_explicit(&s_diag_motor_calls,
        memory_order_acquire);
    const unsigned leds_paused = atomic_load_explicit(&s_diag_led_calls,
        memory_order_acquire);
    _sleep_ms(50U);
    assert(atomic_load_explicit(&s_diag_calls, memory_order_acquire) ==
           diag_calls_paused);
    assert(atomic_load_explicit(&s_diag_motor_calls, memory_order_acquire) ==
           motors_paused);
    assert(atomic_load_explicit(&s_diag_led_calls, memory_order_acquire) ==
           leds_paused);

    assert(power_service_resume(500U) == ESP_OK);
    assert(_wait_for_count(&s_diag_active_calls, active_paused + 1U));
    _sleep_ms(30U);
    assert(atomic_load_explicit(&s_diag_motor_calls, memory_order_acquire) ==
           motors_paused);
    assert(atomic_load_explicit(&s_diag_led_calls, memory_order_acquire) ==
           leds_paused);
    assert(!atomic_load_explicit(&s_diag_output_when_inactive,
                                 memory_order_acquire));
    assert(!atomic_load_explicit(&s_diag_output_after_inactive,
                                 memory_order_acquire));

    assert(power_service_suspend(500U) == ESP_OK);
    const unsigned active_before_disable = atomic_load_explicit(
            &s_diag_active_calls,
            memory_order_acquire);
    assert(power_service_diagnostics_enable(false) == ESP_OK);
    const unsigned calls_after_disable = atomic_load_explicit(&s_diag_calls,
        memory_order_acquire);
    assert(power_service_resume(500U) == ESP_OK);
    _sleep_ms(50U);
    assert(atomic_load_explicit(&s_diag_active_calls, memory_order_acquire) ==
           active_before_disable);
    assert(atomic_load_explicit(&s_diag_calls, memory_order_acquire) ==
           calls_after_disable);

    assert(power_service_deinit() == ESP_OK);
    assert(host_freertos_wait_for_tasks(1000U));
}

static void _test_diagnostics_wakes_idle_worker(void)
{
    _reset_diagnostics_observations(false);
    const power_service_config_t config =
    {
        .poll_interval_ms = 60000U,
        .irq_poll_interval_ms = 1000U,
        .task_priority = 4U,
    };
    const power_service_power_ops_t ops =
    {
        .is_available = _power_available,
        .get_info = _power_get_info,
        .diagnostics = _power_diagnostics,
        .has_status_led = false,
    };
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    const unsigned samples = atomic_load(&s_sample_calls);
    assert(power_service_init(&config) == ESP_OK);
    assert(_wait_for_count(&s_sample_calls, samples + 1U));

    const unsigned active_before = atomic_load_explicit(&s_diag_active_calls,
        memory_order_acquire);
    assert(power_service_diagnostics_enable(true) == ESP_OK);
    assert(_wait_for_count(&s_diag_active_calls, active_before + 1U));

    assert(power_service_deinit() == ESP_OK);
    assert(host_freertos_wait_for_tasks(1000U));
}

static void _test_magnetometer_shared_owner(void)
{
    _reset_diagnostics_observations(false);
    const power_service_config_t config =
    {
        .poll_interval_ms = 60000U,
        .irq_poll_interval_ms = 10U,
        .task_priority = 4U,
    };
    const power_service_power_ops_t ops =
    {
        .is_available = _power_available,
        .get_info = _power_get_info,
        .diagnostics = _power_diagnostics,
        .has_status_led = true,
    };
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    assert(power_service_init(&config) == ESP_OK);

    power_service_diagnostics_t snapshot = {0};
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(!snapshot.valid[0] && !snapshot.valid[1]);
    assert(snapshot.sampled_at_us == 0);

    /* Compass alone samples without enabling motor/LED requests. */
    assert(power_service_magnetometer_enable(true) == ESP_OK);
    assert(power_service_magnetometer_enable(true) == ESP_OK);
    assert(_wait_for_count(&s_diag_active_calls, 2U));
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(snapshot.valid[0] || snapshot.valid[1]);
    assert(snapshot.sampled_at_us > 0);
    const int64_t first_sampled_at = snapshot.sampled_at_us;
    const unsigned active_before = atomic_load_explicit(&s_diag_active_calls,
        memory_order_acquire);
    assert(_wait_for_count(&s_diag_active_calls, active_before + 2U));
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(snapshot.sampled_at_us > first_sampled_at);

    assert(power_service_test_output(false) == ESP_ERR_INVALID_STATE);
    assert(power_service_test_output(true) == ESP_ERR_INVALID_STATE);
    assert(atomic_load_explicit(&s_diag_motor_calls, memory_order_acquire) == 0U);
    assert(atomic_load_explicit(&s_diag_led_calls, memory_order_acquire) == 0U);

    /* Diagnostics may test outputs while both clients are present. */
    assert(power_service_diagnostics_enable(true) == ESP_OK);
    assert(power_service_test_output(false) == ESP_OK);
    assert(_wait_for_count(&s_diag_motor_calls, 1U));
    const unsigned motors_at_disable = atomic_load_explicit(
                                           &s_diag_motor_calls, memory_order_acquire);
    const unsigned leds_at_disable = atomic_load_explicit(
                                         &s_diag_led_calls, memory_order_acquire);
    const unsigned inactive_before = atomic_load_explicit(
                                         &s_diag_inactive_calls, memory_order_acquire);
    assert(power_service_diagnostics_enable(false) == ESP_OK);
    assert(power_service_diagnostics_enable(false) == ESP_OK);
    assert(power_service_test_output(false) == ESP_ERR_INVALID_STATE);
    assert(power_service_test_output(true) == ESP_ERR_INVALID_STATE);

    const unsigned mag_active_before = atomic_load_explicit(
                                           &s_diag_active_calls, memory_order_acquire);
    assert(_wait_for_count(&s_diag_active_calls, mag_active_before + 2U));
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(snapshot.valid[0] || snapshot.valid[1]);
    assert(snapshot.sampled_at_us > 0);
    assert(atomic_load_explicit(&s_diag_motor_calls, memory_order_acquire) ==
           motors_at_disable);
    assert(atomic_load_explicit(&s_diag_led_calls, memory_order_acquire) ==
           leds_at_disable);

    assert(atomic_load(&s_diag_inactive_calls) == inactive_before);

    /* Compass disable must not stop diagnostics. */
    assert(power_service_diagnostics_enable(true) == ESP_OK);
    assert(power_service_magnetometer_enable(false) == ESP_OK);
    assert(power_service_test_output(false) == ESP_OK);
    assert(_wait_for_count(&s_diag_motor_calls, motors_at_disable + 1U));

    /* A suspended compass client keeps its request but loses its fix. */
    assert(power_service_magnetometer_enable(true) == ESP_OK);
    assert(power_service_diagnostics_enable(false) == ESP_OK);
    assert(power_service_suspend(500U) == ESP_OK);
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(!snapshot.valid[0] && !snapshot.valid[1]);
    assert(snapshot.sampled_at_us == 0);
    const unsigned paused_calls = atomic_load_explicit(&s_diag_calls,
        memory_order_acquire);
    assert(power_service_resume(500U) == ESP_OK);
    assert(_wait_for_count(&s_diag_calls, paused_calls + 2U));
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(snapshot.sampled_at_us > 0);

    /* Last release stops sampling. */
    const unsigned stops = atomic_load(&s_diag_inactive_calls);
    assert(power_service_magnetometer_enable(false) == ESP_OK);
    assert(power_service_get_diagnostics(&snapshot) == ESP_OK);
    assert(!snapshot.valid[0] && !snapshot.valid[1] && snapshot.sampled_at_us == 0);
    assert(_wait_for_count(&s_diag_inactive_calls, stops + 1U));

    assert(power_service_deinit() == ESP_OK);
    assert(host_freertos_wait_for_tasks(1000U));
    assert(power_service_magnetometer_enable(true) == ESP_ERR_NOT_SUPPORTED);
    assert(power_service_magnetometer_enable(false) == ESP_ERR_NOT_SUPPORTED);
}

static atomic_uint s_pulses;
static atomic_uint s_motor_level;
static atomic_uint s_motor_ms;

static esp_err_t _motor_pulse(uint8_t level, uint16_t ms)
{
    assert((level == 0) == (ms == 0));
    atomic_store(&s_motor_level, level);
    atomic_store(&s_motor_ms, ms);
    if (ms)
    {
        atomic_fetch_add(&s_pulses, 1U);
    }
    return ESP_OK;
}

static void _test_haptics(const power_service_config_t *config)
{
    const power_service_power_ops_t ops =
    {
        .get_info = _power_get_info,
        .motor_pulse = _motor_pulse,
    };
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    assert(power_service_init(config) == ESP_OK);
    assert(power_service_haptic_request(POWER_HAPTIC_TAP, 0) == ESP_ERR_INVALID_ARG);
    unsigned previous = 0;
    for (unsigned strength = 1; strength <= 3; ++strength)
    {
        assert(power_service_haptic_request(POWER_HAPTIC_TAP, strength) == ESP_OK);
        assert(_wait_for_count(&s_pulses, strength));
        assert(atomic_load(&s_motor_level) > previous);
        previous = atomic_load(&s_motor_level);
    }
    const unsigned tap_ms = atomic_load(&s_motor_ms);
    assert(power_service_haptic_request(POWER_HAPTIC_CONFIRM, 3) == ESP_OK);
    assert(_wait_for_count(&s_pulses, 4));
    assert(atomic_load(&s_motor_ms) > tap_ms && power_service_haptic_busy());
    assert(power_service_haptic_request(POWER_HAPTIC_ALERT, 2) == ESP_OK);
    assert(_wait_for_count(&s_pulses, 5));
    assert(power_service_haptic_request(POWER_HAPTIC_STOP, 0) == ESP_OK);
    _sleep_ms(230);
    assert(atomic_load(&s_pulses) == 5 && atomic_load(&s_motor_level) == 0);
    assert(power_service_suspend(500U) == ESP_OK);
    assert(power_service_haptic_request(POWER_HAPTIC_TAP, 2) == ESP_ERR_INVALID_STATE);
    assert(power_service_haptic_request(POWER_HAPTIC_ALERT, 2) == ESP_OK);
    assert(atomic_load(&s_pulses) == 5);
    assert(power_service_resume(500U) == ESP_OK);
    assert(_wait_for_count(&s_pulses, 7));
    assert(power_service_deinit() == ESP_OK);
    assert(atomic_load(&s_motor_level) == 0 && !power_service_haptic_busy());
    assert(host_freertos_wait_for_tasks(1000U));
}

static void _test_sleep_stats(void)
{
    power_service_stats_t stats;
    assert(power_service_get_stats(&stats) == ESP_OK);
    assert(stats.modes[POWER_MODE_ACTIVE].samples == 1U);
    assert(stats.modes[POWER_MODE_ACTIVE].average_ma == 52);
    assert(stats.modes[POWER_MODE_DIM].samples == 1U);
    assert(stats.modes[POWER_MODE_DIM].average_ma == -125);

    power_service_set_display_mode(POWER_MODE_SCREEN_OFF);
    _sleep_ms(30U);
    power_service_record_wake(POWER_WAKE_KEY, 20000);
    power_service_record_wake(POWER_WAKE_TIMER, 5000);
    power_service_record_wake(POWER_WAKE_FAILED, 0);
    assert(power_service_get_stats(&stats) == ESP_OK);
    assert(stats.modes[POWER_MODE_STANDBY].duration_ms == 25U);
    assert(stats.modes[POWER_MODE_STANDBY].samples == 0U);
    assert(stats.modes[POWER_MODE_SCREEN_OFF].duration_ms >= 5U);
    assert(stats.wakes[POWER_WAKE_KEY] == 1U);
    assert(stats.wakes[POWER_WAKE_TIMER] == 1U);
    assert(stats.wakes[POWER_WAKE_FAILED] == 1U);
    assert(stats.wake_count == 2U);
    assert(stats.last_wake == POWER_WAKE_TIMER);
}

int main(void)
{
    const power_service_config_t config =
    {
        .poll_interval_ms = 1000U,
        .irq_poll_interval_ms = 10U,
        .task_priority = 4U,
    };
    const power_service_power_ops_t ops =
    {
        .is_available = _power_available,
        .get_info = _power_get_info,
        .poll_irq = _power_poll_irq,
    };
    atomic_store_explicit(&s_irq_publish_failures, 1U, memory_order_release);
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    assert(power_service_init(NULL) == ESP_ERR_INVALID_ARG);
    assert(power_service_init(&config) == ESP_OK);
    assert(power_service_init(&config) == ESP_OK);
    power_service_config_t different = config;
    different.task_priority++;
    assert(power_service_init(&different) == ESP_ERR_INVALID_STATE);

    assert(_wait_for_count(&s_irq_event_count, 1U));
    assert(atomic_load_explicit(&s_irq_poll_calls, memory_order_acquire) >= 3U);
    assert(atomic_load_explicit(&s_sample_calls, memory_order_acquire) == 1U);
    assert(atomic_load_explicit(&s_irq_event_flags, memory_order_relaxed) == 0U);
    assert(atomic_load_explicit(&s_irq_event_attempts, memory_order_acquire) ==
           2U);
    assert(s_irq_event.status == TEST_IRQ_STATUS);
    assert(s_irq_event.observed_at_ms > 0);
    power_service_snapshot_t sample;
    assert(power_service_get_snapshot(&sample) == ESP_OK && sample.valid);
    assert(sample.info.battery_current_valid && sample.info.battery_current_ma == 52);
    assert(sample.battery_power_mw == 209U);
    power_service_set_display_mode(POWER_MODE_DIM);

    assert(_wait_for_count(&s_sample_calls, 2U));
    assert(atomic_load_explicit(&s_irq_poll_calls, memory_order_acquire) > 3U);

    assert(power_service_suspend(500U) == ESP_OK);
    const unsigned paused_samples = atomic_load_explicit(
                                        &s_sample_calls, memory_order_acquire);
    assert(power_service_get_snapshot(&sample) == ESP_OK && sample.valid);
    assert(sample.info.battery_current_ma == -125 && sample.battery_power_mw == 502U);
    _test_sleep_stats();
    const unsigned paused_polls = atomic_load_explicit(
                                      &s_irq_poll_calls, memory_order_acquire);
    _sleep_ms(30U);
    assert(atomic_load_explicit(&s_sample_calls, memory_order_acquire) ==
           paused_samples);
    assert(atomic_load_explicit(&s_irq_poll_calls, memory_order_acquire) ==
           paused_polls);

    assert(power_service_resume(500U) == ESP_OK);
    assert(_wait_for_count(&s_sample_calls, paused_samples + 1U));
    assert(_wait_for_count(&s_irq_poll_calls, paused_polls + 1U));
    assert(power_service_suspend(500U) == ESP_OK);
    assert(power_service_get_snapshot(&sample) == ESP_OK && sample.valid);
    assert(sample.info.battery_current_valid && sample.info.battery_current_ma == 0);
    assert(sample.battery_power_mw == 0U);
    assert(power_service_resume(500U) == ESP_OK);
    assert(power_service_deinit() == ESP_OK);
    assert(host_freertos_wait_for_tasks(1000U));
    _test_unsupported_diagnostics(&config);
    _test_diagnostics_board(&config, false, false);
    _test_diagnostics_board(&config, true, true);
    _test_diagnostics_suspend_resume();
    _test_diagnostics_wakes_idle_worker();
    _test_magnetometer_shared_owner();
    _test_haptics(&config);
    puts("power service IRQ regression passed");
    return 0;
}
