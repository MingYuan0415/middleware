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
static atomic_uint s_gauge_reads;
static atomic_uint s_gauge_observes;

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
    static const int16_t currents[] = {52, -125, 0, -37};
    const unsigned sample = atomic_load(&s_sample_calls);
    *info = (power_info_t)
    {
        .battery_voltage_mv = 4012U,
        .battery_current_ma = sample < sizeof(currents) / sizeof(currents[0]) ? currents[sample] : 0,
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

static uint8_t _power_diagnostics(bool active, bool motor, bool led,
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
    return valid[0] ? 2U : 1U;
}

static void _assert_diagnostics_snapshot(
    const power_service_diagnostics_t *snapshot, bool has_status_led, bool phase)
{
    assert(snapshot->has_status_led == has_status_led);
    assert(snapshot->overflow_mask == (phase ? 1U : 2U));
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
    power_gauge_snapshot_t gauge = {0};
    assert(power_service_get_gauge(NULL) == ESP_ERR_INVALID_ARG);
    assert(power_service_get_gauge(&gauge) == ESP_OK);
    assert(!gauge.supported && gauge.valid_mask == 0U);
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
    assert(snapshot.overflow_mask == 0U);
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

    power_service_record_idle(4000);
    power_service_record_idle(-5000);
    assert(power_service_get_stats(&stats) == ESP_OK);
    assert(stats.modes[POWER_MODE_STANDBY].duration_ms == 29U);
    assert(stats.modes[POWER_MODE_STANDBY].samples == 0U);
    assert(stats.wakes[POWER_WAKE_KEY] == 1U);
    assert(stats.wakes[POWER_WAKE_TIMER] == 1U);
    assert(stats.wakes[POWER_WAKE_FAILED] == 1U);
    assert(stats.wake_count == 2U);
    assert(stats.last_wake == POWER_WAKE_TIMER);
}

static esp_err_t _power_read_gauge(power_gauge_metric_t metric, int32_t *value)
{
    static const int32_t values[POWER_GAUGE_COUNT] =
    {
        1234, 2500, -85, 0, 180, -420, 271, 512, 94, 3000,
    };
    assert(value != NULL);
    assert(metric >= 0 && metric < POWER_GAUGE_COUNT);
    atomic_fetch_add_explicit(&s_gauge_reads, 1U, memory_order_release);
    if (metric == POWER_GAUGE_FULL_MIN)
    {
        return ESP_FAIL;
    }
    *value = values[metric];
    return ESP_OK;
}

static void _power_observe(const power_service_snapshot_t *snapshot)
{
    assert(snapshot != NULL && snapshot->valid);
    atomic_fetch_add_explicit(&s_gauge_observes, 1U, memory_order_release);
}

static uint32_t _expected_gauge_mask(void)
{
    return ((UINT32_C(1) << POWER_GAUGE_COUNT) - 1U) &
           ~(UINT32_C(1) << POWER_GAUGE_FULL_MIN);
}

static bool _gauge_matches(const power_gauge_snapshot_t *gauge)
{
    static const int32_t values[POWER_GAUGE_COUNT] =
    {
        1234, 2500, -85, 0, 180, -420, 271, 512, 94, 3000,
    };
    if (!gauge->supported || gauge->valid_mask != _expected_gauge_mask())
    {
        return false;
    }
    for (unsigned metric = 0U; metric < POWER_GAUGE_COUNT; ++metric)
    {
        if (metric != POWER_GAUGE_FULL_MIN && gauge->values[metric] != values[metric])
        {
            return false;
        }
    }
    return gauge->values[POWER_GAUGE_EMPTY_MIN] == 0 &&
           gauge->values[POWER_GAUGE_AVERAGE_MA] < 0;
}

static int64_t _wait_for_gauge_sweep(int64_t previous)
{
    power_gauge_snapshot_t gauge = {0};
    for (uint32_t waited = 0U; waited < TEST_WAIT_LIMIT_MS;
            waited += TEST_WAIT_STEP_MS)
    {
        assert(power_service_get_gauge(&gauge) == ESP_OK);
        if (gauge.sampled_at_ms > previous &&
                _gauge_matches(&gauge))
        {
            return gauge.sampled_at_ms;
        }
        _sleep_ms(TEST_WAIT_STEP_MS);
    }
    assert(false);
    return -1;
}

static void test_gauge_cache_and_refresh(void)
{
    atomic_store_explicit(&s_gauge_reads, 0U, memory_order_release);
    atomic_store_explicit(&s_gauge_observes, 0U, memory_order_release);
    _reset_diagnostics_observations(false);
    const power_service_config_t config =
    {
        .poll_interval_ms = 60000U,
        .irq_poll_interval_ms = 1000U,
        .task_priority = 4U,
        .observe = _power_observe,
    };
    const power_service_power_ops_t ops =
    {
        .is_available = _power_available,
        .get_info = _power_get_info,
        .diagnostics = _power_diagnostics,
        .read_gauge = _power_read_gauge,
    };
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    assert(power_service_init(&config) == ESP_OK);
    assert(power_service_get_gauge(NULL) == ESP_ERR_INVALID_ARG);

    int64_t stamp = _wait_for_gauge_sweep(0);
    power_gauge_snapshot_t gauge = {0};
    assert(power_service_get_gauge(&gauge) == ESP_OK);
    assert(_gauge_matches(&gauge));
    assert(!gauge.profile_mismatch);

    /* Cache reads never touch board callbacks. */
    const unsigned reads_before_get = atomic_load_explicit(&s_gauge_reads,
        memory_order_acquire);
    const unsigned samples_before_get = atomic_load_explicit(&s_sample_calls,
        memory_order_acquire);
    for (unsigned i = 0U; i < 4U; ++i)
    {
        assert(power_service_get_gauge(&gauge) == ESP_OK && gauge.supported);
    }
    assert(atomic_load_explicit(&s_gauge_reads, memory_order_acquire) ==
           reads_before_get);
    assert(atomic_load_explicit(&s_sample_calls, memory_order_acquire) ==
           samples_before_get);

    /* The design capacity is stable across these short refreshes. */
    const unsigned sweep_words = POWER_GAUGE_COUNT - 1;
    const unsigned refresh_reads = atomic_load_explicit(&s_gauge_reads,
        memory_order_acquire);
    const unsigned refresh_samples = atomic_load_explicit(&s_sample_calls,
        memory_order_acquire);
    const unsigned refresh_observes = atomic_load_explicit(&s_gauge_observes,
        memory_order_acquire);
    power_service_refresh();
    assert(_wait_for_count(&s_gauge_reads,
                           refresh_reads + sweep_words));
    assert(_wait_for_count(&s_sample_calls, refresh_samples + 1U));
    assert(_wait_for_count(&s_gauge_observes, refresh_observes + 1U));
    stamp = _wait_for_gauge_sweep(stamp);

    const unsigned battery_reads = atomic_load_explicit(&s_gauge_reads,
        memory_order_acquire);
    const unsigned battery_samples = atomic_load_explicit(&s_sample_calls,
        memory_order_acquire);
    power_service_battery_enable(true);
    assert(_wait_for_count(&s_gauge_reads,
                           battery_reads + sweep_words));
    assert(_wait_for_count(&s_sample_calls, battery_samples + 1U));
    stamp = _wait_for_gauge_sweep(stamp);
    assert(atomic_load_explicit(&s_diag_active_calls, memory_order_acquire) == 0U);
    assert(atomic_load_explicit(&s_diag_calls, memory_order_acquire) == 0U);
    power_service_battery_enable(false);

    assert(power_service_suspend(500U) == ESP_OK);
    const unsigned paused_reads = atomic_load_explicit(&s_gauge_reads,
        memory_order_acquire);
    const unsigned paused_samples = atomic_load_explicit(&s_sample_calls,
        memory_order_acquire);
    _sleep_ms(30U);
    assert(power_service_get_gauge(&gauge) == ESP_OK && gauge.supported);
    assert(atomic_load_explicit(&s_gauge_reads, memory_order_acquire) ==
           paused_reads);
    assert(atomic_load_explicit(&s_sample_calls, memory_order_acquire) ==
           paused_samples);

    assert(power_service_resume(500U) == ESP_OK);
    assert(_wait_for_count(&s_gauge_reads,
                           paused_reads + sweep_words));
    assert(_wait_for_count(&s_sample_calls, paused_samples + 1U));
    stamp = _wait_for_gauge_sweep(stamp);

    assert(atomic_load(&s_gauge_reads) == POWER_GAUGE_COUNT + 3 * sweep_words);
    assert(power_service_deinit() == ESP_OK);
    assert(host_freertos_wait_for_tasks(1000U));
    assert(power_service_get_gauge(&gauge) == ESP_ERR_INVALID_STATE);
    assert(power_service_get_gauge(NULL) == ESP_ERR_INVALID_ARG);
}

static atomic_int s_profile_design_mah;

static esp_err_t _power_read_profile_gauge(power_gauge_metric_t metric, int32_t *value)
{
    static const int32_t values[POWER_GAUGE_COUNT] =
    {
        50, 61, -123, 75, 90, -492, 245, 37, 94, 0,
    };
    assert(value != NULL && (unsigned)metric < POWER_GAUGE_COUNT);
    if (metric == POWER_GAUGE_DESIGN_MAH)
    {
        *value = atomic_load(&s_profile_design_mah);
        return *value < 0 ? ESP_FAIL : ESP_OK;
    }
    *value = values[metric];
    return ESP_OK;
}

static void test_gauge_profile_mismatch(void)
{
    /* A gauge reset and a failed read must both revoke an earlier match. */
    static const int32_t designs[] = {3000, 65, 80, 65, -1, 65};
    const uint32_t live_mask =
        (UINT32_C(1) << POWER_GAUGE_AVERAGE_MA) |
        (UINT32_C(1) << POWER_GAUGE_AVERAGE_MW) |
        (UINT32_C(1) << POWER_GAUGE_INTERNAL_DECIC);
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
        .read_gauge = _power_read_profile_gauge,
        .gauge_design_mah = 65U,
    };
    assert(power_service_register_power_ops(&ops) == ESP_OK);
    atomic_store(&s_profile_design_mah, designs[0]);
    assert(power_service_init(&config) == ESP_OK);

    for (size_t i = 0U; i < sizeof(designs) / sizeof(designs[0]); ++i)
    {
        if (i)
        {
            atomic_store(&s_profile_design_mah, designs[i]);
            power_service_refresh();
        }
        const bool mismatch = designs[i] != 65;
        const uint32_t expected_mask = mismatch ?
                                       live_mask | (designs[i] < 0 ? 0U : UINT32_C(1) << POWER_GAUGE_DESIGN_MAH) :
                                       (UINT32_C(1) << POWER_GAUGE_COUNT) - 1U;
        power_gauge_snapshot_t gauge = {0};
        for (uint32_t waited = 0U; waited < TEST_WAIT_LIMIT_MS;
                waited += TEST_WAIT_STEP_MS)
        {
            assert(power_service_get_gauge(&gauge) == ESP_OK);
            if (gauge.supported && gauge.sampled_at_ms > 0 && gauge.valid_mask == expected_mask)
            {
                break;
            }
            _sleep_ms(TEST_WAIT_STEP_MS);
        }
        assert(gauge.supported && gauge.sampled_at_ms > 0);
        assert(gauge.profile_mismatch == mismatch);
        assert(gauge.valid_mask == expected_mask);
        assert(gauge.values[POWER_GAUGE_AVERAGE_MA] == -123);
        assert(gauge.values[POWER_GAUGE_AVERAGE_MW] == -492);
        assert(gauge.values[POWER_GAUGE_INTERNAL_DECIC] == 245);
        if (designs[i] >= 0)
        {
            assert(gauge.values[POWER_GAUGE_DESIGN_MAH] == designs[i]);
        }
        power_service_snapshot_t sample = {0};
        assert(power_service_get_snapshot(&sample) == ESP_OK && sample.valid);
        assert(power_service_estimate_minutes(&sample, &gauge) == (mismatch ? 0U : 90U));
        if (!mismatch)
        {
            assert(gauge.values[POWER_GAUGE_FULL_MAH] == 61);
            assert(gauge.values[POWER_GAUGE_REMAINING_MAH] == 50);
            assert(gauge.values[POWER_GAUGE_CYCLES] == 37);
            assert(gauge.values[POWER_GAUGE_HEALTH_PERCENT] == 94);
        }
    }
    assert(power_service_deinit() == ESP_OK);
    assert(host_freertos_wait_for_tasks(1000U));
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

    power_service_begin_idle();
    assert(power_service_resume(500U) == ESP_OK);
    assert(_wait_for_count(&s_sample_calls, paused_samples + 1U));
    assert(_wait_for_count(&s_irq_poll_calls, paused_polls + 1U));
    assert(power_service_suspend(500U) == ESP_OK);
    assert(power_service_get_snapshot(&sample) == ESP_OK && sample.valid);
    assert(sample.info.battery_current_valid && sample.info.battery_current_ma == 0);
    assert(sample.battery_power_mw == 0U);
    power_service_record_idle(0);
    power_service_begin_idle();
    assert(power_service_resume(500U) == ESP_OK);
    assert(_wait_for_count(&s_sample_calls, paused_samples + 2U));
    assert(power_service_suspend(500U) == ESP_OK);
    power_service_record_idle(3000);
    power_service_stats_t stats;
    assert(power_service_get_stats(&stats) == ESP_OK);
    assert(stats.modes[POWER_MODE_STANDBY].samples == 1U);
    assert(stats.modes[POWER_MODE_STANDBY].average_ma == -37);
    assert(stats.modes[POWER_MODE_SCREEN_OFF].samples == 1U);
    assert(stats.modes[POWER_MODE_SCREEN_OFF].average_ma == 0);
    assert(stats.wake_count == 2U);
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
    test_gauge_cache_and_refresh();
    test_gauge_profile_mismatch();
    puts("power service IRQ regression passed");
    return 0;
}
