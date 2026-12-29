#include "timer_service.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>

static int64_t s_now_us;
static unsigned s_completion_count;
static timer_service_completion_type_t s_last_completion;

static void _completion(const timer_service_completion_event_t *event,
                        void *user_data)
{
    (void)user_data;
    assert(event != NULL);
    s_last_completion = event->type;
    ++s_completion_count;
}

static int64_t _test_now(void)
{
    return s_now_us;
}

static void _test_timer_snapshot_precision(void)
{
    timer_service_snapshot_t snapshot;
    const unsigned before = s_completion_count;

    assert(timer_service_countdown_start(3U) == ESP_OK);
    for (unsigned sample = 0U; sample < 5U; ++sample)
    {
        s_now_us += 600;
        assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    }
    assert(snapshot.countdown_state == TIMER_SERVICE_COMPLETED);
    assert(s_completion_count == before + 1U);
    assert(timer_service_countdown_reset() == ESP_OK);

    assert(timer_service_focus_start(3U, 2U) == ESP_OK);
    for (unsigned sample = 0U; sample < 4U; ++sample)
    {
        s_now_us += 1250;
        assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    }
    assert(snapshot.focus_phase == TIMER_SERVICE_FOCUS_WORK);
    assert(snapshot.focus_remaining_ms == 3U);
    assert(snapshot.focus_completed_cycles == 1U);
    assert(s_completion_count == before + 2U);
    assert(timer_service_focus_reset() == ESP_OK);

    assert(timer_service_stopwatch_start() == ESP_OK);
    const uint64_t elapsed_ms = UINT32_MAX + UINT64_C(1);
    s_now_us += (int64_t)elapsed_ms * 1000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.stopwatch_elapsed_ms == elapsed_ms);
    assert(timer_service_stopwatch_reset() == ESP_OK);

    assert(timer_service_focus_start(1U, 1U) == ESP_OK);
    s_now_us += (int64_t)elapsed_ms * 2000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.focus_completed_cycles == UINT32_MAX);
    s_now_us += 1000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.focus_completed_cycles == UINT32_MAX);
    assert(snapshot.focus_phase == TIMER_SERVICE_FOCUS_BREAK);
    assert(timer_service_focus_reset() == ESP_OK);
}

static void _test_timer_stopwatch_laps(void)
{
    timer_service_snapshot_t snapshot;

    assert(timer_service_stopwatch_lap() == ESP_ERR_INVALID_STATE);
    assert(timer_service_stopwatch_start() == ESP_OK);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    const uint32_t generation = snapshot.generation;
    assert(snapshot.stopwatch_lap_count == 0U);
    assert(snapshot.stopwatch_last_lap_ms == 0U);
    assert(snapshot.stopwatch_fastest_lap_ms == 0U);

    s_now_us += 10000000;
    assert(timer_service_stopwatch_lap() == ESP_OK);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.generation == generation + 1U);
    assert(snapshot.stopwatch_elapsed_ms == 10000U);
    assert(snapshot.stopwatch_lap_count == 1U);
    assert(snapshot.stopwatch_last_lap_ms == 10000U);
    assert(snapshot.stopwatch_fastest_lap_ms == 10000U);

    s_now_us += 5000000;
    assert(timer_service_stopwatch_lap() == ESP_OK);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.stopwatch_lap_count == 2U);
    assert(snapshot.stopwatch_last_lap_ms == 5000U);
    assert(snapshot.stopwatch_fastest_lap_ms == 5000U);

    s_now_us += 2000000;
    assert(timer_service_stopwatch_pause() == ESP_OK);
    assert(timer_service_stopwatch_lap() == ESP_ERR_INVALID_STATE);
    s_now_us += 8000000;
    assert(timer_service_stopwatch_start() == ESP_OK);
    s_now_us += 4000000;
    assert(timer_service_stopwatch_lap() == ESP_OK);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.stopwatch_elapsed_ms == 21000U);
    assert(snapshot.stopwatch_lap_count == 3U);
    assert(snapshot.stopwatch_last_lap_ms == 6000U);
    assert(snapshot.stopwatch_fastest_lap_ms == 5000U);

    assert(timer_service_stopwatch_reset() == ESP_OK);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.stopwatch_elapsed_ms == 0U);
    assert(snapshot.stopwatch_lap_count == 0U);
    assert(snapshot.stopwatch_last_lap_ms == 0U);
    assert(snapshot.stopwatch_fastest_lap_ms == 0U);
    assert(timer_service_stopwatch_start() == ESP_OK);
    s_now_us += 1000000;
    assert(timer_service_stopwatch_lap() == ESP_OK);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.stopwatch_lap_count == 1U && snapshot.stopwatch_last_lap_ms == 1000U);
    assert(timer_service_stopwatch_reset() == ESP_OK);
}

int main(void)
{
    const timer_service_config_t config =
    {
        .monotonic_time_us = _test_now,
        .completion_cb = _completion,
    };
    timer_service_snapshot_t snapshot;

    assert(timer_service_init(&config) == ESP_OK);
    assert(timer_service_countdown_start(10000U) == ESP_OK);
    assert(timer_service_next_deadline_us() == 10000000);
    assert(timer_service_countdown_start(5000U) == ESP_ERR_INVALID_STATE);
    s_now_us = 4000000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.countdown_remaining_ms == 6000U);
    assert(timer_service_countdown_pause() == ESP_OK);
    assert(timer_service_next_deadline_us() == 0);
    s_now_us = 9000000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.countdown_remaining_ms == 6000U);
    assert(timer_service_countdown_resume() == ESP_OK);
    s_now_us = 15000000;
    assert(timer_service_next_deadline_us() == s_now_us);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.countdown_state == TIMER_SERVICE_COMPLETED);
    assert(s_last_completion == TIMER_SERVICE_COMPLETION_COUNTDOWN);

    assert(timer_service_countdown_reset() == ESP_OK);
    assert(timer_service_stopwatch_start() == ESP_OK);
    s_now_us = 17500000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.stopwatch_elapsed_ms == 2500U);
    assert(timer_service_stopwatch_pause() == ESP_OK);
    s_now_us = 20000000;
    assert(timer_service_stopwatch_start() == ESP_OK);
    s_now_us = 21500000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.stopwatch_elapsed_ms == 4000U);

    assert(timer_service_stopwatch_reset() == ESP_OK);
    assert(timer_service_focus_start(5000U, 2000U) == ESP_OK);
    assert(timer_service_focus_start(5000U, 2000U) == ESP_ERR_INVALID_STATE);
    assert(timer_service_countdown_start(1000U) == ESP_ERR_INVALID_STATE);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.focus_work_ms == 5000U);
    assert(snapshot.focus_break_ms == 2000U);
    s_now_us = 50000000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.focus_phase == TIMER_SERVICE_FOCUS_WORK);
    assert(snapshot.focus_completed_cycles == 4U);
    assert(timer_service_next_deadline_us() == 54500000);
    assert(snapshot.focus_remaining_ms == 4500U);

    assert(timer_service_focus_reset() == ESP_OK);
    assert(timer_service_focus_start(5000U, 2000U) == ESP_OK);
    s_now_us = 56000000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(timer_service_next_deadline_us() == 62000000);
    assert(snapshot.focus_phase == TIMER_SERVICE_FOCUS_BREAK);
    assert(snapshot.focus_remaining_ms == 1000U);
    assert(timer_service_focus_pause() == ESP_OK);
    s_now_us = 90000000;
    assert(timer_service_focus_resume() == ESP_OK);
    s_now_us = 91000000;
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.focus_phase == TIMER_SERVICE_FOCUS_WORK);
    assert(snapshot.focus_remaining_ms == 5000U);
    assert(s_completion_count >= 2U);
    assert(s_last_completion == TIMER_SERVICE_COMPLETION_FOCUS_CYCLE);

    assert(timer_service_focus_reset() == ESP_OK);
    assert(timer_service_deinit() == ESP_OK);
    assert(timer_service_get_snapshot(&snapshot) == ESP_ERR_INVALID_STATE);
    assert(timer_service_stopwatch_lap() == ESP_ERR_INVALID_STATE);

    /* Zero-length inputs are rejected instead of arming an instantly complete
     * or endlessly looping interval. */
    assert(timer_service_init(&config) == ESP_OK);
    assert(timer_service_countdown_start(0U) == ESP_ERR_INVALID_ARG);
    assert(timer_service_focus_start(0U, 2000U) == ESP_ERR_INVALID_ARG);
    assert(timer_service_focus_start(5000U, 0U) == ESP_ERR_INVALID_ARG);
    assert(timer_service_focus_start(5000U, 2000U) == ESP_OK);
    assert(timer_service_focus_reset() == ESP_OK);

    /* A paused countdown still owns the timer: starting another one must not
     * silently replace the remaining time. */
    assert(timer_service_countdown_start(8000U) == ESP_OK);
    s_now_us = 91000000 + 2000000;
    assert(timer_service_countdown_pause() == ESP_OK);
    assert(timer_service_countdown_start(3000U) == ESP_ERR_INVALID_STATE);
    assert(timer_service_get_snapshot(&snapshot) == ESP_OK);
    assert(snapshot.countdown_remaining_ms == 6000U);
    assert(snapshot.countdown_state == TIMER_SERVICE_PAUSED);
    assert(timer_service_countdown_reset() == ESP_OK);
    _test_timer_snapshot_precision();
    _test_timer_stopwatch_laps();
    assert(timer_service_deinit() == ESP_OK);
    return 0;
}
