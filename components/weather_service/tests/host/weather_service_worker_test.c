#include "weather_service.h"
#include "weather_service_host.h"
#include "weather_service_test_hooks.h"
#include "network_service.h"

#include "esp_heap_caps.h"
#include "host_freertos.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static const weather_service_config_t s_config =
{
    .server_base_url = "https://weather.example.com",
    .device_token = "test-token",
    .cache_directory = "/tmp",
    .task_priority = 4U,
    .current_refresh_seconds = 1200U,
    .alerts_refresh_seconds = 600U,
    .hourly_refresh_seconds = 3600U,
    .daily_refresh_seconds = 14400U,
    .manual_refresh_min_seconds = 60U,
};

static bool _wait_for_state(weather_service_state_t expected,
                            unsigned timeout_ms)
{
    const struct timespec delay =
    {
        .tv_sec = 0,
        .tv_nsec = 1000000L,
    };
    struct timespec deadline;
    (void)clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (time_t)(timeout_ms / 1000U);
    deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L)
    {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    for (;;)
    {
        struct timespec now;
        (void)clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
                (now.tv_sec == deadline.tv_sec &&
                 now.tv_nsec >= deadline.tv_nsec))
        {
            return false;
        }
        (void)nanosleep(&delay, NULL);
        weather_service_status_snapshot_t status;
        if (weather_service_get_status(&status) == ESP_OK &&
                status.state == expected)
        {
            return true;
        }
    }
}

static bool _wait_for_requests(weather_service_kind_t kind,
                               unsigned expected, unsigned timeout_ms)
{
    const struct timespec delay =
    {
        .tv_sec = 0,
        .tv_nsec = 1000000L,
    };
    struct timespec deadline;
    (void)clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (time_t)(timeout_ms / 1000U);
    deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L)
    {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    for (;;)
    {
        struct timespec now;
        (void)clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
                (now.tv_sec == deadline.tv_sec &&
                 now.tv_nsec >= deadline.tv_nsec))
        {
            return false;
        }
        (void)nanosleep(&delay, NULL);
        if (weather_host_weather_requests(kind) >= expected)
        {
            return true;
        }
    }
}

static bool _wait_for_location_requests(unsigned expected,
                                        unsigned timeout_ms)
{
    const struct timespec delay =
    {
        .tv_sec = 0,
        .tv_nsec = 1000000L,
    };
    struct timespec deadline;
    (void)clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (time_t)(timeout_ms / 1000U);
    deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L)
    {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    for (;;)
    {
        struct timespec now;
        (void)clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
                (now.tv_sec == deadline.tv_sec &&
                 now.tv_nsec >= deadline.tv_nsec))
        {
            return false;
        }
        (void)nanosleep(&delay, NULL);
        if (weather_host_location_requests() >= expected)
        {
            return true;
        }
    }
}

static bool _wait_for_retry(weather_service_state_t state,
                            uint32_t retry_after, unsigned timeout_ms)
{
    const struct timespec delay =
    {
        .tv_sec = 0,
        .tv_nsec = 1000000L,
    };
    struct timespec deadline;
    (void)clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += (time_t)(timeout_ms / 1000U);
    deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L)
    {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000L;
    }
    for (;;)
    {
        struct timespec now;
        (void)clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
                (now.tv_sec == deadline.tv_sec &&
                 now.tv_nsec >= deadline.tv_nsec))
        {
            return false;
        }
        (void)nanosleep(&delay, NULL);
        weather_service_status_snapshot_t status;
        if (weather_service_get_status(&status) == ESP_OK &&
                status.state == state &&
                status.retry_after_seconds == retry_after)
        {
            return true;
        }
    }
}

static void _start(void)
{
    weather_host_reset();
    assert(weather_service_init(&s_config) == ESP_OK);
    assert(host_caps_task_count() == 1U);
    assert(host_last_task_stack_caps() ==
           (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

static void _wait_for_task_exit(void)
{
    const struct timespec delay =
    {
        .tv_sec = 0,
        .tv_nsec = 1000000L,
    };
    for (unsigned elapsed = 0U; elapsed < 1000U; ++elapsed)
    {
        if (host_caps_task_count() == 0U)
        {
            break;
        }
        (void)nanosleep(&delay, NULL);
    }
    assert(host_caps_task_count() == 0U);
    assert(host_caps_task_wrong_delete_count() == 0U);
}

static void _stop(void)
{
    assert(weather_service_deinit(1000U) == ESP_OK);
    _wait_for_task_exit();
}

static void _wait_for_worker_cycle(void)
{
    const struct timespec delay =
    {
        .tv_sec = 0,
        .tv_nsec = 1000000L,
    };
    struct timespec deadline;
    (void)clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += 8;
    weather_service_status_snapshot_t status;
    bool settled = false;
    for (;;)
    {
        assert(weather_service_get_status(&status) == ESP_OK);
        if (status.state == WEATHER_SERVICE_STATE_LOCATING ||
                status.state == WEATHER_SERVICE_STATE_ERROR)
        {
            settled = true;
            break;
        }
        struct timespec now;
        (void)clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec >= deadline.tv_sec)
        {
            break;
        }
        (void)nanosleep(&delay, NULL);
    }
    assert(settled);
}

static unsigned _wait_for_sleep(uint32_t expected_ms, unsigned after)
{
    const struct timespec delay = {.tv_nsec = 1000000L};
    weather_service_test_cycle_state_t cycle;
    for (unsigned attempt = 0U; attempt < 4000U; ++attempt)
    {
        assert(weather_service_test_get_cycle_state(&cycle));
        if (cycle.worker_wait_count > after && cycle.worker_wait_ms == expected_ms)
        {
            return cycle.worker_wait_count;
        }
        (void)nanosleep(&delay, NULL);
    }
    assert(false);
    return 0U;
}

static void _advance_and_wake(int64_t milliseconds)
{
    weather_host_advance_milliseconds(milliseconds);
    assert(weather_service_notify_time_changed() == ESP_OK);
}

static void _connect_with_manual_refresh(uint32_t route_generation)
{
    assert(weather_service_set_network_ready(true, route_generation) == ESP_OK);
    _wait_for_worker_cycle();
    assert(weather_service_request_refresh() == ESP_OK);
}

static void _test_session_location_and_manual_refresh(void)
{
    _start();
    assert(weather_service_set_network_ready(true, UINT32_C(0x01020304)) ==
           ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    assert(weather_host_location_requests() == 0U);
    _advance_and_wake(2399);
    const struct timespec short_settle = {.tv_nsec = 10000000L};
    (void)nanosleep(&short_settle, NULL);
    assert(weather_host_location_requests() == 0U);
    _advance_and_wake(1);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_location_requests() == 1U);
    assert(weather_host_location_path_seen());
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
        assert(weather_host_weather_path_seen(kind));
    }
    assert(weather_host_token_seen());
    assert(!weather_host_unexpected_request());
    assert(weather_host_cache_writes() == 1U);
    assert(weather_host_psram_allocations() >= 2U);

    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(snapshot != NULL);
    assert(strcmp(snapshot->location.provider, "maxmind") == 0);
    assert(strcmp(snapshot->location.city, "Shenzhen") == 0);
    assert(strcmp(snapshot->location.location_key, "9f4a2b3c8d1e5f06") == 0);
    assert(snapshot->current.temperature_tenths_c == 312);
    weather_service_snapshot_release(snapshot);

    assert(weather_service_set_network_ready(true, UINT32_C(0x01020304)) ==
           ESP_OK);
    const struct timespec settle = {.tv_nsec = 10000000L};
    (void)nanosleep(&settle, NULL);
    assert(weather_host_location_requests() == 1U);

    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_LOCATING, 4000U));
    assert(weather_host_location_requests() == 1U);

    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_DAILY, 2U, 4000U));
    assert(weather_host_location_requests() == 2U);
    assert(weather_service_request_refresh() == ESP_ERR_TIMEOUT);

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    assert(weather_service_set_network_ready(true, UINT32_C(0x090a0b0c)) ==
           ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    assert(weather_host_location_requests() == 2U);
    weather_host_set_now(1122);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_location_requests(3U, 4000U));
    _stop();
}

static void _test_location_backoff_and_success_reset(void)
{
    _start();
    weather_host_fail_location_transport(8U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_location_requests(2U, 4000U));
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 4U, 4000U));

    static const int64_t retry_times[] = {1004, 1016, 1064};
    static const uint32_t retry_delays[] = {12U, 48U, 240U};
    for (size_t index = 0U;
            index < sizeof(retry_times) / sizeof(retry_times[0]); ++index)
    {
        weather_host_set_now(retry_times[index]);
        assert(weather_service_notify_time_changed() == ESP_OK);
        assert(_wait_for_location_requests((unsigned)(4U + index * 2U), 4000U));
        assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR,
                               retry_delays[index], 4000U));
    }

    weather_host_set_now(1304);
    assert(weather_service_notify_time_changed() == ESP_OK);
    assert(_wait_for_location_requests(9U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    weather_service_status_snapshot_t status;
    assert(weather_service_get_status(&status) == ESP_OK);
    assert(status.retry_after_seconds == 0U);
    _stop();
}

static void _test_location_manual_retry_and_old_fallback(void)
{
    _start();
    weather_host_fail_location_transport(4U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_location_requests(2U, 4000U));
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 4U, 4000U));
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_location_requests(4U, 4000U));
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 12U, 4000U));
    assert(weather_service_request_refresh() == ESP_ERR_TIMEOUT);
    _stop();

    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    weather_host_fail_location_transport(2U);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_location_requests(3U, 8000U));
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_DEGRADED, 4U, 4000U));
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.provider, "maxmind") == 0);
    assert(snapshot->location.reused);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_location_5xx_immediate_retry(void)
{
    _start();
    weather_host_set_location_status(503);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_location_requests(2U, 4000U));
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 4U, 4000U));
    _stop();
}

static void _test_location_auth_failure(void)
{
    static const int auth_statuses[] = {401, 403};
    for (size_t index = 0U;
            index < sizeof(auth_statuses) / sizeof(auth_statuses[0]); ++index)
    {
        _start();
        weather_host_set_location_status(auth_statuses[index]);
        _connect_with_manual_refresh(UINT32_C(0x01020304));
        assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
        weather_service_status_snapshot_t status;
        assert(weather_service_get_status(&status) == ESP_OK);
        assert(status.failure == WEATHER_SERVICE_FAILURE_AUTHENTICATION);
        assert(weather_host_location_requests() == 1U);
        const struct timespec freeze = {.tv_sec = 1, .tv_nsec = 200000000L};
        (void)nanosleep(&freeze, NULL);
        assert(weather_host_location_requests() == 1U);
        assert(weather_service_get_status(&status) == ESP_OK);
        assert(status.state == WEATHER_SERVICE_STATE_AUTH_ERROR);
        weather_host_set_now(1061);
        assert(weather_service_request_refresh() == ESP_OK);
        assert(_wait_for_location_requests(2U, 4000U));
        assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
        _stop();
    }

    _start();
    weather_host_set_location_status(401);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
    weather_host_set_location_status(200);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    _advance_and_wake(2400);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_location_requests() == 2U);
    _stop();
}

static void _test_location_maximum_stabilization_and_manual_bypass(void)
{
    _start();
    weather_host_set_random(1200U);
    weather_host_set_wall_seconds(4321);
    assert(weather_service_set_network_ready(true, UINT32_C(0x01020304)) ==
           ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 4U, 4000U));
    assert(weather_host_location_requests() == 0U);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_location_requests(1U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(snapshot->current.meta.fetched_at.epoch_seconds == 4321);
    weather_service_snapshot_release(snapshot);
    assert(weather_service_request_refresh() == ESP_ERR_TIMEOUT);
    _stop();
}

static void _test_retry_and_new_location_isolation(void)
{
    _start();
    weather_host_fail_location_transport(1U);
    weather_host_fail_weather_transport(WEATHER_SERVICE_KIND_CURRENT, 1U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_location_requests() == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 2U);

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_location("geo2", "Shenzhen");
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 503, 0U);
    unsigned alerts_before = weather_host_weather_requests(
                                 WEATHER_SERVICE_KIND_ALERTS);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_CURRENT, 4U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_DEGRADED, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) >= 4U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) ==
           alerts_before);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.provider, "maxmind") == 0);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_rate_limit(void)
{
    _start();
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 429, 75U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_RATE_LIMITED, 4000U));
    weather_service_status_snapshot_t status;
    assert(weather_service_get_status(&status) == ESP_OK);
    assert(status.failure == WEATHER_SERVICE_FAILURE_RATE_LIMITED);
    assert(status.retry_after_seconds == 75U);
    _wait_for_sleep(75000U, 0U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_ERR_TIMEOUT);

    /* The countdown remains observable, but a decrement is not a new UI
     * state: otherwise every weather page rebuilds once per second. */
    const struct timespec settle = {.tv_nsec = 10000000L};
    (void)nanosleep(&settle, NULL);
    assert(weather_service_get_status(&status) == ESP_OK);
    const uint32_t retry_before = status.retry_after_seconds;
    const unsigned events_before = weather_host_event_count();
    weather_host_advance_milliseconds(1000);
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    assert(weather_service_get_status(&status) == ESP_OK);
    assert(status.state == WEATHER_SERVICE_STATE_RATE_LIMITED);
    assert(retry_before == 14U && status.retry_after_seconds == 13U);
    assert(weather_host_event_count() == events_before);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);
    _stop();
}

static void _test_weather_response_failures(void)
{
    static const int auth_statuses[] = {401, 403};
    for (size_t index = 0U;
            index < sizeof(auth_statuses) / sizeof(auth_statuses[0]); ++index)
    {
        _start();
        weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT,
                                        auth_statuses[index], 0U);
        _connect_with_manual_refresh(UINT32_C(0x01020304));
        assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
        assert(weather_host_weather_requests(
                   WEATHER_SERVICE_KIND_CURRENT) == 1U);
        _stop();
    }

    _start();
    weather_host_fail_weather_parse(WEATHER_SERVICE_KIND_CURRENT, 1U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_DEGRADED, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    _stop();

    _start();
    weather_host_fail_weather_parse_no_mem(WEATHER_SERVICE_KIND_ALERTS, 1U);
    assert(weather_service_set_network_ready(true, UINT32_C(0x01020304)) ==
           ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 4U, 4000U));
    weather_service_status_snapshot_t status;
    assert(weather_service_get_status(&status) == ESP_OK);
    assert(status.failure == WEATHER_SERVICE_FAILURE_INTERNAL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 1U);
    weather_host_set_now(1003);
    const struct timespec settle = {.tv_nsec = 10000000L};
    (void)nanosleep(&settle, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 1U);
    weather_host_set_now(1004);
    assert(weather_service_notify_time_changed() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_ALERTS, 2U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    _stop();
}

static void _test_snapshot_allocation_failures(void)
{
    static const unsigned publish_offsets[] = {3U, 5U, 7U, 9U};
    for (size_t index = 0U;
            index < sizeof(publish_offsets) / sizeof(publish_offsets[0]);
            ++index)
    {
        _start();
        assert(weather_service_set_network_ready(true,
                UINT32_C(0x01020304)) ==
               ESP_OK);
        _wait_for_worker_cycle();
        weather_host_fail_psram_after(publish_offsets[index]);
        assert(weather_service_request_refresh() == ESP_OK);
        assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 4U, 4000U));
        weather_service_status_snapshot_t status;
        assert(weather_service_get_status(&status) == ESP_OK);
        assert(status.failure == WEATHER_SERVICE_FAILURE_INTERNAL);
        assert(status.generation == index);
        assert(weather_host_weather_requests((weather_service_kind_t)index) ==
               1U);
        const struct timespec settle = {.tv_nsec = 10000000L};
        (void)nanosleep(&settle, NULL);
        assert(weather_host_weather_requests((weather_service_kind_t)index) ==
               1U);
        _stop();
    }

    _start();
    assert(weather_service_set_network_ready(true, UINT32_C(0x01020304)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    weather_host_fail_psram_after(0U);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 4U, 4000U));
    assert(weather_host_location_requests() == 0U);
    _stop();

    _start();
    assert(weather_service_set_network_ready(true, UINT32_C(0x01020304)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    weather_host_fail_psram_after(1U);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 4U, 4000U));
    assert(weather_host_location_requests() == 1U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 0U);
    _stop();
}

static void _test_expiry_allocation_failure_backs_off(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    const unsigned allocations_before = weather_host_psram_allocations();
    weather_host_set_now(1000 + 6 * 60 * 60 + 1);
    weather_host_exhaust_psram(true);
    assert(weather_service_notify_time_changed() == ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_ERROR, 4U, 4000U));
    const unsigned allocations_after_failure =
        weather_host_psram_allocations();
    const struct timespec settle = {.tv_nsec = 20000000L};
    (void)nanosleep(&settle, NULL);
    assert(weather_host_psram_allocations() == allocations_after_failure);
    assert(allocations_after_failure >= allocations_before);
    weather_host_exhaust_psram(false);
    _stop();
}

static void _test_monotonic_scheduling_and_expiration(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    unsigned current_requests = weather_host_weather_requests(
                                    WEATHER_SERVICE_KIND_CURRENT);
    weather_host_set_wall_seconds(INT64_C(2000000000));
    const struct timespec settle = {.tv_nsec = 10000000L};
    (void)nanosleep(&settle, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) ==
           current_requests);
    assert(weather_service_request_refresh() == ESP_ERR_TIMEOUT);
    weather_host_set_wall_seconds(1);
    weather_host_advance_milliseconds(60000);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_CURRENT,
                              current_requests + 1U, 4000U));
    _stop();

    weather_host_reset();
    weather_service_snapshot_t cached = {0};
    cached.available_mask = WEATHER_SERVICE_DATA_LOCATION |
                            WEATHER_SERVICE_DATA_CURRENT |
                            WEATHER_SERVICE_DATA_ALERTS |
                            WEATHER_SERVICE_DATA_HOURLY |
                            WEATHER_SERVICE_DATA_DAILY;
    cached.location.available = true;
    memcpy(cached.location.city, "Shenzhen", sizeof("Shenzhen"));
    memcpy(cached.location.region, "Guangdong", sizeof("Guangdong"));
    memcpy(cached.location.country, "CN", sizeof("CN"));
    memcpy(cached.location.timezone, "Asia/Shanghai",
           sizeof("Asia/Shanghai"));
    cached.location.acquired_at = 1000;
    memcpy(cached.location.provider, "maxmind", sizeof("maxmind"));
    weather_service_dataset_meta_t *metadata[] =
    {
        &cached.current.meta,
        &cached.alerts.meta,
        &cached.hourly.meta,
        &cached.daily.meta,
    };
    for (size_t index = 0U; index < sizeof(metadata) / sizeof(metadata[0]);
            ++index)
    {
        metadata[index]->available = true;
        metadata[index]->fetched_at.epoch_seconds = 1000;
    }
    weather_host_set_cache_load(ESP_OK, &cached);
    assert(weather_service_init(&s_config) == ESP_OK);
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        weather_host_set_weather_status(kind, 503, 0U);
    }
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_DEGRADED, 4000U));
    weather_host_set_wall_seconds(1000 + 49 * 60 * 60);
    weather_host_advance_milliseconds(60000);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_CURRENT, 4U, 4000U));
    const struct timespec pending_settle = {.tv_nsec = 10000000L};
    (void)nanosleep(&pending_settle, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 0U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 0U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 0U);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(snapshot->current.meta.expired);
    assert(snapshot->alerts.meta.expired);
    assert(snapshot->hourly.meta.expired);
    assert(snapshot->daily.meta.expired);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_offline_expiration(void)
{
    weather_service_snapshot_t cached = {0};
    cached.available_mask = WEATHER_SERVICE_DATA_LOCATION |
                            WEATHER_SERVICE_DATA_CURRENT;
    cached.location.available = true;
    cached.location.acquired_at = 1000;
    memcpy(cached.location.city, "Shenzhen", sizeof("Shenzhen"));
    memcpy(cached.location.provider, "maxmind", sizeof("maxmind"));
    cached.current.meta.available = true;
    cached.current.meta.fetched_at.epoch_seconds = 1000;
    weather_host_reset();
    weather_host_set_wall_seconds(1000);
    weather_host_set_monotonic_milliseconds(1000);
    weather_host_set_cache_load(ESP_OK, &cached);
    assert(weather_service_init(&s_config) == ESP_OK);
    const unsigned waits = _wait_for_sleep(21601000U, 0U);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(!snapshot->current.meta.expired);
    weather_service_snapshot_release(snapshot);

    weather_host_set_now(1000 + 6 * 60 * 60 + 1);
    assert(weather_service_notify_time_changed() == ESP_OK);
    _wait_for_sleep(WEATHER_SERVICE_WAIT_FOREVER, waits);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_WAITING_NETWORK, 4000U));
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(snapshot->current.meta.expired);
    weather_service_snapshot_release(snapshot);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 0U);
    _stop();
}

static void _test_weather_location_drift(void)
{
    _start();
    weather_host_set_weather_location("maxmind", "Shenzhen");
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) ==
               (kind == WEATHER_SERVICE_KIND_CURRENT ? 2U : 1U));
    }
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.provider, "maxmind") == 0);
    assert(strcmp(snapshot->location.city, "Shenzhen") == 0);
    assert(strcmp(snapshot->location.location_key, "1a2b3c4d5e6f7080") == 0);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_key_only_identity_change(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_location("maxmind", "Shenzhen");
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_DAILY, 2U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) >= 2U);
    }
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.provider, "maxmind") == 0);
    assert(strcmp(snapshot->location.city, "Shenzhen") == 0);
    assert(strcmp(snapshot->location.location_key, "1a2b3c4d5e6f7080") == 0);
    weather_service_snapshot_release(snapshot);
    _stop();

    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    unsigned alerts_before = weather_host_weather_requests(
                                 WEATHER_SERVICE_KIND_ALERTS);
    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_location("maxmind", "Shenzhen");
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 503, 0U);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_CURRENT, 3U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_DEGRADED, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) >= 3U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) ==
           alerts_before);
    const weather_service_snapshot_t *old_snapshot = NULL;
    assert(weather_service_snapshot_acquire(&old_snapshot) == ESP_OK);
    assert(strcmp(old_snapshot->location.location_key,
                  "9f4a2b3c8d1e5f06") == 0);
    weather_service_snapshot_release(old_snapshot);
    _stop();
}

static void _test_non_current_drift_aborts_cycle(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_weather_location("maxmind", "Shenzhen");
    weather_host_set_weather_location_skip(1U);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 8000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 3U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 3U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 2U);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.provider, "maxmind") == 0);
    assert(strcmp(snapshot->location.city, "Shenzhen") == 0);
    assert(strcmp(snapshot->location.location_key, "1a2b3c4d5e6f7080") == 0);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_stale_cycle_commits_nothing(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    const unsigned cache_writes_before = weather_host_cache_writes();
    const weather_service_snapshot_t *before = NULL;
    assert(weather_service_snapshot_acquire(&before) == ESP_OK);
    const uint64_t generation_before = before->generation;
    const weather_service_time_t fetched_before =
        before->current.meta.fetched_at;
    weather_service_snapshot_release(before);
    weather_service_test_cycle_state_t cycle_before;
    assert(weather_service_test_get_cycle_state(&cycle_before));

    weather_host_block_next_parse();
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(weather_host_wait_parse_entered(4000U));
    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_release_parse();
    assert(_wait_for_state(WEATHER_SERVICE_STATE_WAITING_NETWORK, 4000U));
    assert(weather_host_cache_writes() == cache_writes_before);
    const weather_service_snapshot_t *after = NULL;
    assert(weather_service_snapshot_acquire(&after) == ESP_OK);
    assert(after->generation == generation_before);
    assert(after->current.meta.fetched_at.epoch_seconds ==
           fetched_before.epoch_seconds);
    weather_service_snapshot_release(after);
    weather_service_test_cycle_state_t cycle_after;
    assert(weather_service_test_get_cycle_state(&cycle_after));
    assert(cycle_after.lifecycle_epoch == cycle_before.lifecycle_epoch);
    assert(cycle_after.pending_scope_session ==
           cycle_before.pending_scope_session);
    assert(cycle_after.pending_scope_attempted ==
           cycle_before.pending_scope_attempted);
    assert(cycle_after.drift_attempt == cycle_before.drift_attempt);
    assert(cycle_after.retry_due_ms == cycle_before.retry_due_ms);
    assert(cycle_after.cache_dirty == cycle_before.cache_dirty);
    assert(cycle_after.last_cache_write_ms ==
           cycle_before.last_cache_write_ms);

    assert(weather_service_set_network_ready(true,
            UINT32_C(0x05060708)) == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_location_requests() >= 2U);
    assert(weather_host_cache_writes() > cache_writes_before);
    _stop();
}

static void _test_pending_scope_blocks_until_current(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 503, 0U);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_CURRENT, 3U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_DEGRADED, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 1U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 1U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 1U);

    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 200, 0U);
    _advance_and_wake(6000);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 4U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 2U);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.location_key, "9f4a2b3c8d1e5f06") == 0);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_account_limit_survives_session(void)
{
    _start();
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 429, 75U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_RATE_LIMITED, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    _advance_and_wake(2400);
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_RATE_LIMITED, 4000U));

    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 200, 0U);
    _advance_and_wake(15000);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_CURRENT, 2U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    _stop();
}

static void _test_auth_freeze_survives_session(void)
{
    _start();
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 401, 0U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    _advance_and_wake(2400);
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));

    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_CURRENT, 2U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
    _stop();
}

static void _test_fallback_blocks_weather(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }
    weather_host_set_weather_location("maxmind", "Shenzhen");

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_fail_location_transport(2U);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_location_requests(3U, 8000U));
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_DEGRADED, 4U, 4000U));
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.location_key, "9f4a2b3c8d1e5f06") == 0);
    assert(snapshot->location.reused);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_any_kind_auth_freezes_all(void)
{
    _start();
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_ALERTS, 401, 0U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 1U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 0U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 0U);
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 0U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 0U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_ALERTS, 2U, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 0U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 0U);
    _stop();
}

static void _test_pending_frozen_expiration(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 401, 0U);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    _advance_and_wake(2400);
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 2U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));

    weather_host_set_wall_seconds(1000 + 7 * 60 * 60);
    assert(weather_service_notify_time_changed() == ESP_OK);
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 2U);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(snapshot->current.meta.expired);
    assert(snapshot->alerts.meta.expired);
    weather_service_event_t event;
    assert(weather_host_last_event(&event));
    assert(event.changed_mask != 0U);
    assert(event.generation == snapshot->generation);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_consecutive_drift_backoff(void)
{
    _start();
    weather_host_set_weather_location_alternate("maxmind", "Shenzhen");
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) >= 2U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_DEGRADED, 4000U));
    unsigned settled = weather_host_weather_requests(
                           WEATHER_SERVICE_KIND_CURRENT);
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) ==
           settled);
    _advance_and_wake(15000);
    (void)nanosleep(&tick, NULL);
    unsigned after_backoff = weather_host_weather_requests(
                                 WEATHER_SERVICE_KIND_CURRENT);
    assert(after_backoff >= settled + 1U);
    assert(after_backoff <= settled + 2U);
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) <=
           after_backoff + 1U);
    _stop();
}

static void _test_auth_freeze_overrides_location_fallback(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 401, 0U);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 2U);

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_fail_location_transport(2U);
    weather_host_set_now(1122);
    assert(weather_service_set_network_ready(true, UINT32_C(0x090a0b0c)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_location_requests(4U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
    weather_service_status_snapshot_t status;
    assert(weather_service_get_status(&status) == ESP_OK);
    assert(status.failure == WEATHER_SERVICE_FAILURE_AUTHENTICATION);
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 2U);
    _stop();
}

static void _test_auth_recovery_after_force(void)
{
    _start();
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_ALERTS, 401, 0U);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_AUTH_ERROR, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 1U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 0U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 0U);

    weather_host_set_weather_status(WEATHER_SERVICE_KIND_ALERTS, 200, 0U);
    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_ALERTS) == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_HOURLY) == 1U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 1U);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert((snapshot->available_mask & WEATHER_SERVICE_DATA_ALERTS) != 0U);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_district_not_identity(void)
{
    _start();
    weather_host_set_location_district("Futian");
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }
    const weather_service_snapshot_t *first = NULL;
    assert(weather_service_snapshot_acquire(&first) == ESP_OK);
    assert(strcmp(first->location.district, "Futian") == 0);
    weather_service_snapshot_release(first);

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_weather_location_district("Nanshan");
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 2U);
    }
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.location_key, "9f4a2b3c8d1e5f06") == 0);
    assert(strcmp(snapshot->location.district, "Nanshan") == 0);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_district_drift_by_key_only(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }

    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_weather_location_district("Nanshan");
    weather_host_set_weather_location_skip(1U);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    _wait_for_worker_cycle();
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 2U);
    }
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.location_key, "9f4a2b3c8d1e5f06") == 0);
    assert(strcmp(snapshot->location.district, "Nanshan") == 0);
    weather_service_snapshot_release(snapshot);
    _stop();
}

static void _test_new_session_refreshes_all_scopes(void)
{
    _start();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }
    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    weather_host_set_now(1061);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_DAILY, 2U, 4000U));
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) >= 2U);
    }
    const struct timespec tick = {.tv_sec = 1, .tv_nsec = 200000000L};
    (void)nanosleep(&tick, NULL);
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) >= 2U);
    }
    assert(weather_host_location_requests() == 2U);
    _stop();
}

static void _test_config_validation(void)
{
    weather_host_reset();
    weather_service_config_t config = s_config;
    config.allow_private_http = true;
    config.server_base_url = "http://192.168.1.2/base";
    assert(weather_service_init(&config) == ESP_ERR_INVALID_ARG);

    config.server_base_url = "http://192.168.1.2:8080";
    assert(weather_service_init(&config) == ESP_OK);
    _stop();

    static const char *const invalid_private[] =
    {
        "http://192.168.1.2:",
        "http://192.168.1.2:0",
        "http://192.168.1.2:65536",
        "http://192.168.1.2:8080/base",
        "http://192.168.1.2:80x",
    };
    for (size_t index = 0U;
            index < sizeof(invalid_private) / sizeof(invalid_private[0]);
            ++index)
    {
        config = s_config;
        config.allow_private_http = true;
        config.server_base_url = invalid_private[index];
        assert(weather_service_init(&config) == ESP_ERR_INVALID_ARG);
    }

    config = s_config;
    config.server_base_url = "https://weather.example.com/api";
    assert(weather_service_init(&config) == ESP_ERR_INVALID_ARG);
}

static void _test_refresh_admission_and_cache_no_mem(void)
{
    weather_host_reset();
    weather_host_set_cache_load(ESP_ERR_NO_MEM, NULL);
    assert(weather_service_init(&s_config) == ESP_OK);
    _stop();
    weather_host_reset();
    weather_host_set_cache_load(ESP_FAIL, NULL);
    assert(weather_service_init(&s_config) == ESP_OK);
    _connect_with_manual_refresh(1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    _stop();
    assert(host_caps_task_count() == 0U);

    weather_service_config_t unconfigured = s_config;
    unconfigured.server_base_url = "";
    unconfigured.device_token = "";
    weather_host_reset();
    assert(weather_service_init(&unconfigured) == ESP_OK);
    assert(weather_service_request_refresh() == ESP_ERR_INVALID_STATE);
    _stop();

    _start();
    assert(weather_service_request_refresh() == ESP_ERR_INVALID_STATE);
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_service_suspend(1000U) == ESP_OK);
    assert(weather_service_request_refresh() == ESP_ERR_INVALID_STATE);
    assert(weather_service_resume(1000U) == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    _stop();
}

typedef struct lifecycle_call
{
    bool deinit;
    esp_err_t result;
} lifecycle_call_t;

static void *_run_lifecycle_call(void *arg)
{
    lifecycle_call_t *call = arg;
    call->result = call->deinit ? weather_service_deinit(1000U) :
                   weather_service_suspend(1000U);
    return NULL;
}

static void _start_lifecycle_call(lifecycle_call_t *call, bool deinit,
                                  pthread_t *thread)
{
    memset(call, 0, sizeof(*call));
    call->deinit = deinit;
    assert(pthread_create(thread, NULL, _run_lifecycle_call, call) == 0);
}

static void _test_response_parse_commit_race(void)
{
    _start();
    weather_host_block_next_parse();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(weather_host_wait_parse_entered(4000U));
    lifecycle_call_t call;
    pthread_t lifecycle_thread;
    _start_lifecycle_call(&call, false, &lifecycle_thread);
    const struct timespec lifecycle_settle = {.tv_nsec = 10000000L};
    (void)nanosleep(&lifecycle_settle, NULL);
    weather_host_release_parse();
    assert(pthread_join(lifecycle_thread, NULL) == 0);
    assert(call.result == ESP_OK);
    const struct timespec settle = {.tv_nsec = 20000000L};
    (void)nanosleep(&settle, NULL);
    assert(weather_host_event_count() > 0U);
    weather_service_event_t event;
    assert(weather_host_last_event(&event));
    assert(event.state == WEATHER_SERVICE_STATE_SUSPENDED);
    assert(event.changed_mask == 0U);
    weather_service_status_snapshot_t status;
    assert(weather_service_get_status(&status) == ESP_OK);
    assert(status.state == WEATHER_SERVICE_STATE_SUSPENDED);
    assert(weather_service_resume(1000U) == ESP_OK);
    _stop();

    _start();
    weather_host_block_next_parse();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(weather_host_wait_parse_entered(4000U));
    _start_lifecycle_call(&call, true, &lifecycle_thread);
    (void)nanosleep(&lifecycle_settle, NULL);
    weather_host_release_parse();
    assert(pthread_join(lifecycle_thread, NULL) == 0);
    assert(call.result == ESP_OK);
    _wait_for_task_exit();
}

static void _test_location_completion_suspend_race(void)
{
    _start();
    weather_host_block_next_location_parse();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(weather_host_wait_location_parse_entered(4000U));
    lifecycle_call_t call;
    pthread_t lifecycle_thread;
    _start_lifecycle_call(&call, false, &lifecycle_thread);
    const struct timespec settle = {.tv_nsec = 10000000L};
    (void)nanosleep(&settle, NULL);
    weather_host_release_parse();
    assert(pthread_join(lifecycle_thread, NULL) == 0);
    assert(call.result == ESP_OK);
    assert(weather_host_location_requests() == 1U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 0U);
    assert(weather_service_resume(1000U) == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_location_requests() == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 1U);
    _stop();
}

static void _test_deinit_timeout_retries_cleanup(void)
{
    _start();
    weather_host_block_next_parse();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(weather_host_wait_parse_entered(4000U));
    assert(weather_service_deinit(10U) == ESP_ERR_TIMEOUT);
    assert(host_caps_task_count() == 1U);
    assert(!weather_service_is_available());
    weather_service_status_snapshot_t status;
    assert(weather_service_get_status(&status) == ESP_ERR_INVALID_STATE);
    assert(weather_service_request_refresh() == ESP_ERR_INVALID_STATE);

    weather_host_release_parse();
    _stop();
    assert(!weather_service_is_available());
}

static void _test_deinit_mutex_timeout_still_stops_worker(void)
{
    _start();
    assert(weather_service_test_lock_state());
    host_task_set_tick_count_sequence(true, 1000U, 1050U);
    assert(weather_service_deinit(50U) == ESP_ERR_TIMEOUT);
    host_task_set_tick_count_sequence(false, 0U, 0U);
    weather_service_test_unlock_state();
    assert(host_caps_task_count() == 1U);
    assert(!weather_service_is_available());
    _stop();
    assert(!weather_service_is_available());
}

static void _test_suspend_retry_waits_for_parse(void)
{
    _start();
    weather_host_block_next_parse();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(weather_host_wait_parse_entered(4000U));
    assert(weather_service_suspend(10U) == ESP_ERR_TIMEOUT);
    assert(weather_service_suspend(10U) == ESP_ERR_TIMEOUT);
    weather_host_release_parse();
    assert(weather_service_suspend(1000U) == ESP_OK);
    assert(weather_service_resume(1000U) == ESP_OK);
    _stop();
}

static void _test_deinit_uses_one_timeout_budget(void)
{
    _start();
    /* Hold the worker until the zero-budget poll. An already suspended
     * worker can complete STOP before the owner reaches the event group. */
    weather_host_block_next_parse();
    _connect_with_manual_refresh(1U);
    assert(weather_host_wait_parse_entered(4000U));
    host_task_set_tick_count_sequence(true, 1000U, 1050U);
    const size_t waits_before = host_event_group_wait_count();
    assert(weather_service_deinit(50U) == ESP_ERR_TIMEOUT);
    assert(host_event_group_wait_count() == waits_before + 1U);
    assert(host_event_group_last_timeout() == 0U);
    assert(!weather_service_is_available());
    host_task_set_tick_count_sequence(false, 0U, 0U);
    weather_host_release_parse();
    _stop();
}

static void _test_http_cancellation_races(void)
{
    _start();
    weather_host_block_next_http();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(weather_host_wait_http_entered(1000U));
    assert(weather_service_suspend(1000U) == ESP_OK);
    assert(weather_service_request_refresh() == ESP_ERR_INVALID_STATE);
    assert(weather_service_resume(1000U) == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    _stop();

    _start();
    weather_host_block_next_http();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(weather_host_wait_http_entered(1000U));
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_location_requests() == 1U);
    _stop();

    _start();
    weather_host_block_next_http();
    _connect_with_manual_refresh(UINT32_C(0x01020304));
    assert(weather_host_wait_http_entered(1000U));
    _stop();
}

static void _test_phone_location(void)
{
    assert(weather_service_set_phone_location(true, 9001, 0) == ESP_ERR_INVALID_ARG);
    weather_host_storage_error = true;
    assert(weather_service_set_phone_location(true, -1, 18000) == ESP_FAIL);
    weather_host_storage_error = false;
    assert(weather_service_set_phone_location(true, -1, 18000) == ESP_OK);
    _start();
    _connect_with_manual_refresh(1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_phone_requests() == 5U);
    assert(weather_service_set_phone_location(true, -1, 18000) == ESP_OK);
    assert(weather_host_commits == 1U);
    weather_host_storage_error = true;
    assert(weather_service_set_phone_location(true, -1, 18000) == ESP_FAIL);
    assert(weather_service_set_phone_location(false, 0, 0) == ESP_FAIL);
    weather_host_storage_error = false;
    _stop();
    assert(weather_host_cache_writes() == 0U);
    weather_host_reset();
    const weather_service_snapshot_t cached = {0};
    weather_host_set_cache_load(ESP_OK, &cached);
    assert(weather_service_init(&s_config) == ESP_OK);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_ERR_NOT_FOUND);
    _connect_with_manual_refresh(1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_phone_requests() == 10U);
    assert(weather_service_set_phone_location(false, 0, 0) == ESP_OK);
    assert(weather_service_set_phone_location(false, 0, 0) == ESP_OK);
    assert(weather_host_commits == 2U);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    _advance_and_wake(2400);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_DAILY, 2U, 4000U));
    assert(weather_host_phone_requests() == 10U);
    _stop();
    assert(weather_host_cache_writes() > 0U);
}

static void _test_phone_location_name_hint(void)
{
    assert(weather_service_set_phone_location(true, 0, 0) == ESP_OK);
    _start();
    weather_host_set_location("android", NULL);
    weather_host_set_weather_location("android", "Shenzhen");
    const unsigned before = weather_host_known_location_requests();
    _connect_with_manual_refresh(1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    /* Location and current have no city yet. The remaining three datasets
       share the same key and use the name supplied by current. */
    assert(weather_host_known_location_requests() == before + 3U);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_OK);
    assert(strcmp(snapshot->location.city, "Shenzhen") == 0);
    weather_service_snapshot_release(snapshot);

    weather_host_set_now(1061);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_DAILY, 2U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_location_requests() == 1U);
    assert(weather_host_known_location_requests() == before + 7U);
    assert(weather_service_set_phone_location(false, 0, 0) == ESP_OK);
    _stop();
}

static void _test_phone_manual_refresh(void)
{
    assert(weather_service_set_phone_location(true, -1, 18000) == ESP_OK);
    _start();
    _connect_with_manual_refresh(1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    unsigned waits = _wait_for_sleep(600000U, 0U);
    const unsigned allocations = weather_host_psram_allocations();
    assert(weather_service_notify_time_changed() == ESP_OK);
    waits = _wait_for_sleep(600000U, waits);
    assert(weather_host_psram_allocations() == allocations);

    assert(weather_service_set_phone_location(true, 0, 0) == ESP_OK);
    waits = _wait_for_sleep(300000U, waits);
    assert(weather_service_request_refresh() == ESP_ERR_TIMEOUT);
    weather_host_advance_milliseconds(61000);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 239U, 4000U));
    assert(weather_service_notify_time_changed() == ESP_OK);
    waits = _wait_for_sleep(239000U, waits);
    assert(weather_host_psram_allocations() == allocations);
    assert(weather_host_location_requests() == 1U);
    assert(weather_service_request_refresh() == ESP_OK);
    waits = _wait_for_sleep(600000U, waits);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_READY, 0U, 4000U));
    assert(weather_host_location_requests() == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_DAILY) == 2U);
    assert(weather_service_request_refresh() == ESP_ERR_TIMEOUT);
    _advance_and_wake(239000);
    _wait_for_sleep(361000U, waits);
    assert(weather_host_location_requests() == 2U);
    assert(weather_host_weather_requests(WEATHER_SERVICE_KIND_CURRENT) == 2U);
    weather_host_set_weather_status(WEATHER_SERVICE_KIND_CURRENT, 429, 75U);
    assert(weather_service_request_refresh() == ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_RATE_LIMITED, 75U, 4000U));
    waits = _wait_for_sleep(75000U, waits);
    weather_host_advance_milliseconds(61000);
    assert(weather_service_request_refresh() == ESP_ERR_TIMEOUT);
    _advance_and_wake(14000);
    _wait_for_sleep(286000U, waits);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_READY, 0U, 4000U));
    _stop();
    assert(weather_service_set_phone_location(false, 0, 0) == ESP_OK);
}

static void _test_previous_phone_expiry(void)
{
    assert(weather_service_set_phone_location(true, -1, 18000) == ESP_OK);
    _start();
    _connect_with_manual_refresh(1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_WAITING_NETWORK, 4000U));
    const unsigned allocations = weather_host_psram_allocations();
    weather_host_set_wall_seconds(1061);
    assert(weather_service_set_phone_location(true, 0, 0) == ESP_OK);
    unsigned waits = _wait_for_sleep(21540000U, 0U);
    const unsigned events = weather_host_event_count();
    const unsigned commits = weather_host_commits;
    weather_host_set_wall_seconds(1000 + 6 * 60 * 60);
    assert(weather_service_notify_time_changed() == ESP_OK);
    waits = _wait_for_sleep(1000U, waits);
    const weather_service_snapshot_t *held = NULL;
    bool previous = false;
    assert(weather_service_display_acquire(&held, &previous) == ESP_OK);
    assert(previous && held->current.meta.fetched_at.epoch_seconds == 1000);
    weather_host_set_wall_seconds(1000 + 6 * 60 * 60 + 1);
    _wait_for_sleep(WEATHER_SERVICE_WAIT_FOREVER, waits);
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_display_acquire(&snapshot, &previous) == ESP_ERR_NOT_FOUND);
    assert(!previous);
    assert(weather_host_event_count() == events + 1U);
    weather_service_event_t event;
    assert(weather_host_last_event(&event));
    assert(event.changed_mask == (WEATHER_SERVICE_DATA_LOCATION | WEATHER_SERVICE_DATA_CURRENT));
    assert(event.generation == held->generation + 2U);
    assert(weather_host_psram_allocations() == allocations);
    assert(weather_host_commits == commits);
    _stop();
    assert(held->current.temperature_tenths_c == 312 && !held->current.meta.expired);
    weather_service_snapshot_release(held);

    const unsigned requests = weather_host_phone_requests();
    _start();
    _connect_with_manual_refresh(1U);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_phone_requests() == requests + 5U);
    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    assert(weather_service_set_phone_location(true, -1, 18000) == ESP_OK);
    waits = _wait_for_sleep(21601000U, 0U);
    weather_host_set_wall_seconds(999);
    assert(weather_service_notify_time_changed() == ESP_OK);
    _wait_for_sleep(WEATHER_SERVICE_WAIT_FOREVER, waits);
    assert(weather_service_display_acquire(&snapshot, &previous) == ESP_ERR_NOT_FOUND);
    assert(!previous);
    _stop();
    assert(weather_service_set_phone_location(false, 0, 0) == ESP_OK);
}

static void _test_phone_change_during_refresh(void)
{
    _start();
    weather_host_block_next_location_parse();
    assert(weather_service_set_network_ready(true, 1U) == ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    _advance_and_wake(2400);
    assert(weather_host_wait_location_parse_entered(4000U));
    const unsigned before = weather_host_phone_requests();
    assert(weather_service_set_phone_location(true, -1, 18000) == ESP_OK);
    weather_host_release_parse();
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    _advance_and_wake(2400);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_phone_requests() == before + 5U);
    assert(weather_service_set_phone_location(true, 100, 200) == ESP_OK);
    assert(weather_service_set_phone_location(true, 0, 0) == ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 300U, 4000U));
    const weather_service_snapshot_t *snapshot = NULL;
    assert(weather_service_snapshot_acquire(&snapshot) == ESP_ERR_NOT_FOUND);
    bool previous = false;
    assert(weather_service_display_acquire(&snapshot, &previous) == ESP_OK);
    assert(previous && snapshot->current.meta.available);
    weather_service_snapshot_release(snapshot);
    assert(weather_host_phone_requests() == before + 5U);
    _advance_and_wake(300000);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_DAILY, 2U, 4000U));
    assert(weather_host_phone_requests() == before + 10U);
    assert(weather_service_display_acquire(&snapshot, &previous) == ESP_OK);
    assert(!previous);
    weather_service_snapshot_release(snapshot);
    assert(weather_service_set_phone_location(true, 1, 1) == ESP_OK);
    assert(weather_service_set_phone_location(false, 0, 0) == ESP_OK);
    assert(weather_service_display_acquire(&snapshot, &previous) == ESP_ERR_NOT_FOUND);
    assert(!previous);
    _stop();
    assert(weather_host_cache_writes() == 0U);
}

static bool _park_wifi(void)
{
    return network_service_wifi_idle(true, weather_service_port_now_milliseconds());
}

static void _test_wifi_demand_wake(void)
{
    network_service_reset();
    _start();
    weather_host_set_monotonic_milliseconds(0);
    weather_host_set_wall_seconds(1000);
    assert(weather_service_request_refresh() == ESP_ERR_INVALID_STATE);
    network_service_set_wifi(1U);
    assert(weather_service_set_network_ready(true, UINT32_C(0x01020304)) ==
           ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    _advance_and_wake(2400);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    unsigned waits = _wait_for_sleep(600000U, 0U);

    assert(_park_wifi());
    network_service_set_wifi(0U);
    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_WAITING_NETWORK, 4000U));
    waits = _wait_for_sleep(600000U, waits);
    assert(_park_wifi());
    _advance_and_wake(599000);
    waits = _wait_for_sleep(1000U, waits);
    assert(_park_wifi());
    _advance_and_wake(1000);
    /* Only the cached alerts' expiry remains scheduled while waiting for a route. */
    _wait_for_sleep(3601000U, waits);
    assert(!_park_wifi());
    assert(weather_host_location_requests() == 1U);
    for (weather_service_kind_t kind = WEATHER_SERVICE_KIND_CURRENT;
            kind < WEATHER_SERVICE_KIND_COUNT; ++kind)
    {
        assert(weather_host_weather_requests(kind) == 1U);
    }

    network_service_set_wifi(1U);
    assert(weather_service_set_network_ready(true, UINT32_C(0x05060708)) ==
           ESP_OK);
    assert(_wait_for_retry(WEATHER_SERVICE_STATE_LOCATING, 3U, 4000U));
    _advance_and_wake(2400);
    assert(_wait_for_requests(WEATHER_SERVICE_KIND_ALERTS, 2U, 4000U));
    assert(_wait_for_state(WEATHER_SERVICE_STATE_READY, 4000U));
    assert(weather_host_location_requests() == 2U);

    /* Reassociation gets 30 seconds to finish before the radio can park again. */
    assert(!_park_wifi());
    _advance_and_wake(30000);
    assert(_park_wifi());
    network_service_set_wifi(0U);
    assert(weather_service_set_network_ready(false, 0U) == ESP_OK);
    assert(_wait_for_state(WEATHER_SERVICE_STATE_WAITING_NETWORK, 4000U));
    assert(_park_wifi());
    assert(weather_service_request_refresh() == ESP_OK);
    assert(!_park_wifi());
    _stop();
    network_service_reset();
}

int main(void)
{
    _test_phone_location();
    _test_phone_change_during_refresh();
    _test_phone_location_name_hint();
    _test_phone_manual_refresh();
    _test_previous_phone_expiry();
    _test_session_location_and_manual_refresh();
    _test_location_backoff_and_success_reset();
    _test_location_manual_retry_and_old_fallback();
    _test_location_5xx_immediate_retry();
    _test_location_auth_failure();
    _test_location_maximum_stabilization_and_manual_bypass();
    _test_retry_and_new_location_isolation();
    _test_rate_limit();
    _test_weather_response_failures();
    _test_snapshot_allocation_failures();
    _test_expiry_allocation_failure_backs_off();
    _test_offline_expiration();
    _test_monotonic_scheduling_and_expiration();
    _test_weather_location_drift();
    _test_key_only_identity_change();
    _test_district_not_identity();
    _test_district_drift_by_key_only();
    _test_non_current_drift_aborts_cycle();
    _test_stale_cycle_commits_nothing();
    _test_pending_scope_blocks_until_current();
    _test_account_limit_survives_session();
    _test_auth_freeze_survives_session();
    _test_fallback_blocks_weather();
    _test_any_kind_auth_freezes_all();
    _test_pending_frozen_expiration();
    _test_consecutive_drift_backoff();
    _test_auth_freeze_overrides_location_fallback();
    _test_auth_recovery_after_force();
    _test_new_session_refreshes_all_scopes();
    _test_config_validation();
    _test_refresh_admission_and_cache_no_mem();
    _test_response_parse_commit_race();
    _test_location_completion_suspend_race();
    _test_deinit_timeout_retries_cleanup();
    _test_deinit_mutex_timeout_still_stops_worker();
    _test_suspend_retry_waits_for_parse();
    _test_deinit_uses_one_timeout_budget();
    _test_http_cancellation_races();
    _test_wifi_demand_wake();
    puts("weather worker host tests passed");
    return 0;
}
