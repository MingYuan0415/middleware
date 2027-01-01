#include "esp_sleep.h"
#include "host_freertos.h"
#include "system_pm.h"
#include "system_pm_fakes.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TEST_TIMEOUT_MS 2000U
#define TEST_WAKE_GPIO 2
#define TEST_WAKE_GPIO_SECOND 4

static atomic_bool s_hold_prepare;
static atomic_bool s_hold_complete;
static atomic_uint s_prepare_calls;
static atomic_uint s_complete_calls;
static atomic_uint s_commit_calls;
static atomic_uint s_guard_calls;
static atomic_uint s_wake_calls;
static atomic_uint s_plan_calls;
static atomic_uint s_guard_generation;
static atomic_uint s_commit_generation;
static atomic_uint s_wake_generation;
static atomic_int s_wake_reason;
static atomic_int s_wake_source_index;
static atomic_int s_wake_gpio;
static atomic_ullong s_wake_mask;
static atomic_uint s_wake_prepare_result;
static atomic_uint s_wake_complete_result;
static atomic_uint s_wake_sleep_result;
static atomic_llong s_wake_sleep_us;
static esp_err_t s_prepare_result;
static esp_err_t s_complete_result;
static bool s_guard_result;
static uint64_t s_plan_mask;
static int64_t s_plan_deadline;
static bool s_plan_deep_sleep;

static void _reset_counters(void)
{
    atomic_store(&s_prepare_calls, 0U);
    atomic_store(&s_complete_calls, 0U);
    atomic_store(&s_commit_calls, 0U);
    atomic_store(&s_guard_calls, 0U);
    atomic_store(&s_wake_calls, 0U);
    atomic_store(&s_plan_calls, 0U);
    atomic_store(&s_guard_generation, 0U);
    atomic_store(&s_commit_generation, 0U);
    atomic_store(&s_wake_generation, 0U);
    atomic_store(&s_wake_reason, -1);
    atomic_store(&s_wake_source_index, -1);
    atomic_store(&s_wake_gpio, -1);
    atomic_store(&s_wake_prepare_result, 0xFFFFFFFFU);
    atomic_store(&s_wake_complete_result, 0xFFFFFFFFU);
    atomic_store(&s_wake_sleep_result, 0xFFFFFFFFU);
    atomic_store(&s_wake_sleep_us, -1LL);
    s_prepare_result = ESP_OK;
    s_complete_result = ESP_OK;
    s_guard_result = true;
    s_plan_mask = (UINT64_C(1) << TEST_WAKE_GPIO) |
                  (UINT64_C(1) << TEST_WAKE_GPIO_SECOND);
    s_plan_deadline = 0;
    s_plan_deep_sleep = false;
    system_pm_fakes_reset();
}

static esp_err_t _prepare(uint32_t timeout_ms, void *context)
{
    assert(timeout_ms > 0U);
    assert(context == (void *)&s_prepare_calls);
    atomic_fetch_add(&s_prepare_calls, 1U);
    while (atomic_load(&s_hold_prepare))
    {
        vTaskDelay(1U);
    }
    return s_prepare_result;
}

static esp_err_t _complete(uint32_t timeout_ms, void *context)
{
    assert(timeout_ms > 0U);
    assert(context == (void *)&s_prepare_calls);
    assert(system_pm_fakes_rtc_init_mask() == 0U);
    atomic_fetch_add(&s_complete_calls, 1U);
    while (atomic_load(&s_hold_complete))
    {
        vTaskDelay(1U);
    }
    return s_complete_result;
}

static void _plan_wake(system_pm_wake_plan_t *plan, void *context)
{
    assert(plan != NULL);
    assert(context == (void *)&s_prepare_calls);
    assert(atomic_load(&s_prepare_calls) > 0U);
    atomic_fetch_add(&s_plan_calls, 1U);
    assert(plan->gpio_mask == ((UINT64_C(1) << TEST_WAKE_GPIO) |
                               (UINT64_C(1) << TEST_WAKE_GPIO_SECOND) |
                               (s_plan_deep_sleep ? UINT64_C(1) << 61 : 0)));
    plan->gpio_mask = s_plan_mask;
    plan->deadline_us = s_plan_deadline;
    plan->deep_sleep = s_plan_deep_sleep;
}

static bool _guard(uint32_t generation, void *context)
{
    assert(context == (void *)&s_prepare_calls);
    atomic_fetch_add(&s_guard_calls, 1U);
    atomic_store(&s_guard_generation, generation);
    return s_guard_result;
}

static void _commit(uint32_t generation, void *context)
{
    assert(context == (void *)&s_prepare_calls);
    atomic_fetch_add(&s_commit_calls, 1U);
    atomic_store(&s_commit_generation, generation);
}

static void _wake(const system_pm_wake_event_t *event, void *context)
{
    assert(event != NULL);
    assert(context == (void *)&s_prepare_calls);
    atomic_store(&s_wake_reason, (int)event->reason);
    atomic_store(&s_wake_source_index, event->source_index);
    atomic_store(&s_wake_gpio, event->gpio_num);
    atomic_store(&s_wake_mask, event->gpio_wakeup_mask);
    atomic_store(&s_wake_prepare_result, (unsigned)event->prepare_result);
    atomic_store(&s_wake_complete_result, (unsigned)event->complete_result);
    atomic_store(&s_wake_sleep_result, (unsigned)event->sleep_result);
    atomic_store(&s_wake_sleep_us, (long long)event->sleep_us);
    atomic_store(&s_wake_generation, s_commit_generation);
    /* Publish the complete event and the worker's sleep/EXT1 observations. */
    atomic_fetch_add_explicit(&s_wake_calls, 1U, memory_order_release);
}

static system_pm_config_t _config(void)
{
    const system_pm_config_t config =
    {
        .wake_sources =
        {
            {.gpio_num = TEST_WAKE_GPIO, .active_level = SYSTEM_PM_WAKE_LEVEL_LOW},
            {
                .gpio_num = TEST_WAKE_GPIO_SECOND,
                .active_level = SYSTEM_PM_WAKE_LEVEL_LOW
            },
        },
        .wake_source_count = 2U,
        .prepare_sleep = _prepare,
        .complete_sleep = _complete,
        .sleep_hook_context = (void *) &s_prepare_calls,
        .prepare_timeout_ms = TEST_TIMEOUT_MS,
        .wake_callback = _wake,
        .wake_callback_context = (void *) &s_prepare_calls,
        .commit_guard = _guard,
        .commit_callback = _commit,
        .commit_context = (void *) &s_prepare_calls,
        .task_priority = 5U,
    };

    return config;
}

static bool _wait_for_count(atomic_uint *counter, unsigned expected)
{
    for (unsigned waited = 0U; waited < TEST_TIMEOUT_MS; ++waited)
    {
        if (atomic_load(counter) >= expected)
        {
            return true;
        }
        vTaskDelay(1U);
    }
    return atomic_load(counter) >= expected;
}

static void _deinit_and_wait(void)
{
    assert(system_pm_deinit() == ESP_OK);
    /* STOPPED precedes vTaskDelete(NULL) and the host task count update. */
    for (unsigned waited = 0U; waited < TEST_TIMEOUT_MS &&
            host_dynamic_task_count() != 0U; ++waited)
    {
        vTaskDelay(1U);
    }
    assert(host_dynamic_task_count() == 0U);
}

static void _test_config_validation(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    assert(system_pm_init(NULL) == ESP_ERR_INVALID_ARG);

    system_pm_config_t config = _config();

    config.prepare_sleep = NULL;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.complete_sleep = NULL;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.prepare_timeout_ms = 0U;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.task_priority = 0U;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.task_priority = configMAX_PRIORITIES;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.wake_source_count = 0U;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.wake_source_count = SYSTEM_PM_MAX_WAKE_SOURCES + 1U;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);

    /* Every source must be a unique RTC GPIO sharing one active level. */
    config = _config();
    config.wake_sources[1].gpio_num = TEST_WAKE_GPIO;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.wake_sources[1].active_level = SYSTEM_PM_WAKE_LEVEL_HIGH;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.wake_sources[0].gpio_num = TEST_WAKE_GPIO_SECOND + 10;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);
    config = _config();
    config.wake_sources[1].gpio_num = TEST_WAKE_GPIO_SECOND;
    const int one_rtc_gpio[] = {TEST_WAKE_GPIO};

    system_pm_fakes_set_rtc_gpios(one_rtc_gpio, 1U);
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);

    /* The GPIO cause cannot distinguish two digital inputs. */
    config.wake_sources[0].gpio_num = 60;
    config.wake_sources[0].digital = true;
    config.wake_sources[1].gpio_num = 61;
    config.wake_sources[1].digital = true;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_ARG);

    /* Nothing above may leak a PM lock or worker. */
    assert(system_pm_fakes_live_locks() == 0U);
    assert(host_dynamic_task_count() == 0U);
}

static void _test_init_idempotence_and_deinit(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    system_pm_config_t config = _config();

    assert(system_pm_init(&config) == ESP_OK);
    assert(system_pm_fakes_live_locks() == 1U);
    assert(host_dynamic_task_count() == 1U);
    assert(system_pm_init(&config) == ESP_OK);
    config.task_priority = 6U;
    assert(system_pm_init(&config) == ESP_ERR_INVALID_STATE);
    _deinit_and_wait();
    assert(system_pm_fakes_delete_count() == 1U);

    /* Deinit is idempotent once the resources are gone. */
    _deinit_and_wait();

    /* A different config is admitted after a clean deinit. */
    config = _config();
    assert(system_pm_init(&config) == ESP_OK);
    _deinit_and_wait();
    assert(system_pm_fakes_live_locks() == 0U);
}

static void _test_init_failures_roll_back(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);

    system_pm_fakes_fail_lock_create(ESP_ERR_NO_MEM);
    const system_pm_config_t config = _config();

    assert(system_pm_init(&config) == ESP_ERR_NO_MEM);
    assert(system_pm_fakes_live_locks() == 0U);
    assert(host_dynamic_task_count() == 0U);

    /* A recovered lock-create failure admits the next init. */
    assert(system_pm_init(&config) == ESP_OK);
    assert(host_dynamic_task_count() == 1U);
    _deinit_and_wait();

    /* A failed lock delete keeps the lifecycle closed until deinit retries. */
    system_pm_fakes_fail_lock_delete(ESP_FAIL);
    assert(system_pm_init(&config) == ESP_OK);
    assert(system_pm_deinit() == ESP_FAIL);
    assert(system_pm_init(&config) == ESP_ERR_INVALID_STATE);
    _deinit_and_wait();
    assert(system_pm_fakes_live_locks() == 0U);
}

static void _test_standby_cycle(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_EXT1),
                               UINT64_C(1) << TEST_WAKE_GPIO_SECOND);
    const system_pm_config_t config = _config();

    assert(system_pm_init(&config) == ESP_OK);
    /* Hold the worker in prepare so rejection does not depend on scheduling. */
    atomic_store(&s_hold_prepare, true);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_prepare_calls, 1U));
    assert(system_pm_request_standby() == ESP_ERR_INVALID_STATE);
    atomic_store(&s_hold_prepare, false);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(system_pm_fakes_sleep_count() == 1U);

    assert(atomic_load(&s_prepare_calls) == 1U);
    assert(atomic_load(&s_complete_calls) == 1U);
    assert(atomic_load(&s_guard_calls) == 1U);
    assert(atomic_load(&s_commit_calls) == 1U);
    assert(system_pm_fakes_ext1_enable_count() == 1U);
    assert(system_pm_fakes_ext1_disable_count() == 1U);
    assert(system_pm_fakes_last_ext1_mask() ==
           ((UINT64_C(1) << TEST_WAKE_GPIO) |
            (UINT64_C(1) << TEST_WAKE_GPIO_SECOND)));
    assert(system_pm_fakes_last_ext1_mode() == ESP_EXT1_WAKEUP_ANY_LOW);
    assert(atomic_load(&s_guard_generation) ==
           atomic_load(&s_commit_generation));
    assert(atomic_load(&s_wake_generation) ==
           atomic_load(&s_commit_generation));
    /* The reported source is the GPIO that actually woke the system. */
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_GPIO);
    assert(atomic_load(&s_wake_source_index) == 1);
    assert(atomic_load(&s_wake_gpio) == TEST_WAKE_GPIO_SECOND);

    /* The worker returns to idle and accepts the next transaction. */
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 2U));
    assert(system_pm_fakes_sleep_count() == 2U);
    assert(atomic_load(&s_complete_calls) == 2U);
    _deinit_and_wait();
}

static void _test_digital_key_wake(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};
    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    system_pm_config_t config = _config();
    config.wake_sources[2] = (system_pm_wake_source_t)
    {
        .gpio_num = 61, .active_level = SYSTEM_PM_WAKE_LEVEL_LOW, .digital = true,
    };
    config.wake_source_count = 3;
    assert(system_pm_init(&config) == ESP_OK);
    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_GPIO), 0);

    /* An aborted EXT1 setup must disarm the already configured digital key. */
    system_pm_fakes_set_enable_ext1_result(ESP_FAIL);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);
    assert(system_pm_fakes_last_disable_source() == ESP_SLEEP_WAKEUP_GPIO);

    system_pm_fakes_set_enable_ext1_result(ESP_OK);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 2U));
    assert(system_pm_fakes_last_ext1_mask() ==
           ((UINT64_C(1) << TEST_WAKE_GPIO) | (UINT64_C(1) << TEST_WAKE_GPIO_SECOND)));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_GPIO);
    assert(atomic_load(&s_wake_gpio) == 61 && atomic_load(&s_wake_source_index) == 2);
    assert(atomic_load(&s_wake_mask) == (UINT64_C(1) << 61));

    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_EXT1), UINT64_C(1) << TEST_WAKE_GPIO);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 3U));
    assert(atomic_load(&s_wake_mask) == (UINT64_C(1) << TEST_WAKE_GPIO));

    /* A key can assert after the sampler pauses and reject sleep before entry. */
    system_pm_fakes_set_wakeup(0, 0);
    system_pm_fakes_set_low_inputs(UINT64_C(1) << 61);
    system_pm_fakes_set_light_sleep_result(ESP_ERR_SLEEP_REJECT);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 4U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_GPIO);
    assert(atomic_load(&s_wake_mask) == (UINT64_C(1) << 61));
    assert(atomic_load(&s_wake_gpio) == 61 && atomic_load(&s_wake_sleep_us) == 0);
    assert(atomic_load(&s_wake_sleep_result) == (unsigned)ESP_ERR_SLEEP_REJECT);

    /* A guard veto uses the same IDF status but never attempts sleep. */
    s_guard_result = false;
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 5U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);
    assert(atomic_load(&s_wake_mask) == 0U);
    s_guard_result = true;
    system_pm_fakes_set_low_inputs(0);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 6U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);
    assert(atomic_load(&s_wake_gpio) == SYSTEM_PM_WAKE_SOURCE_NONE);
    _deinit_and_wait();
}

static void _test_high_level_wake_sources(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    system_pm_config_t config = _config();

    config.wake_sources[0].active_level = SYSTEM_PM_WAKE_LEVEL_HIGH;
    config.wake_sources[1].active_level = SYSTEM_PM_WAKE_LEVEL_HIGH;
    assert(system_pm_init(&config) == ESP_OK);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(system_pm_fakes_sleep_count() == 1U);
    assert(system_pm_fakes_last_ext1_mode() == ESP_EXT1_WAKEUP_ANY_HIGH);
    assert(system_pm_fakes_last_ext1_mask() ==
           ((UINT64_C(1) << TEST_WAKE_GPIO) |
            (UINT64_C(1) << TEST_WAKE_GPIO_SECOND)));
    _deinit_and_wait();
}

static bool _unrelated_interrupt(void)
{
    assert(system_pm_fakes_rtc_init_mask() == 0U);
    assert(atomic_load(&s_prepare_calls) == atomic_load(&s_complete_calls) + 1U);
    return false;
}

static void _test_wake_reason_classification(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    system_pm_config_t config = _config();
    config.wake_sources[0].confirm = _unrelated_interrupt;

    assert(system_pm_init(&config) == ESP_OK);

    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_TIMER), 0U);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_TIMER);
    assert(atomic_load(&s_wake_source_index) == SYSTEM_PM_WAKE_SOURCE_NONE);

    system_pm_fakes_set_wakeup(0U, 0U);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 2U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_UNKNOWN);

    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_TOUCHPAD), 0U);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 3U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_OTHER);

    /* An EXT1 cause without a reported GPIO stays GPIO with no source. */
    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_EXT1), 0U);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 4U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_GPIO);
    assert(atomic_load(&s_wake_source_index) == SYSTEM_PM_WAKE_SOURCE_NONE);

    const uint64_t shared = UINT64_C(1) << TEST_WAKE_GPIO;
    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_EXT1), shared);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 5U));
    assert(atomic_load(&s_wake_source_index) == SYSTEM_PM_WAKE_SOURCE_NONE);

    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_EXT1),
                               shared | (UINT64_C(1) << TEST_WAKE_GPIO_SECOND));
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 6U));
    assert(atomic_load(&s_wake_gpio) == TEST_WAKE_GPIO_SECOND);

    /* A shared interrupt level alone cannot identify a key at sleep entry. */
    system_pm_fakes_set_low_inputs(shared);
    system_pm_fakes_set_light_sleep_result(ESP_ERR_SLEEP_REJECT);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 7U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);
    assert(atomic_load(&s_wake_mask) == 0U);
    _deinit_and_wait();
}

static void _test_sleep_hook_failures(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    const system_pm_config_t config = _config();

    assert(system_pm_init(&config) == ESP_OK);

    /* A failing prepare hook skips sleep and still runs the restore hook. */
    s_prepare_result = ESP_FAIL;
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);
    assert(atomic_load(&s_wake_prepare_result) == (unsigned)ESP_FAIL);
    assert(system_pm_fakes_sleep_count() == 0U);
    assert(system_pm_fakes_ext1_enable_count() == 0U);
    assert(atomic_load(&s_guard_calls) == 0U);
    assert(atomic_load(&s_complete_calls) == 1U);

    /* EXT1 arming failure also aborts before commit. */
    s_prepare_result = ESP_OK;
    system_pm_fakes_set_enable_ext1_result(ESP_ERR_INVALID_STATE);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 2U));
    assert(system_pm_fakes_sleep_count() == 0U);
    assert(system_pm_fakes_ext1_disable_count() == 1U);
    assert(atomic_load(&s_commit_calls) == 0U);

    /* A rejected commit guard aborts without entering sleep. */
    system_pm_fakes_set_enable_ext1_result(ESP_OK);
    s_guard_result = false;
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 3U));
    assert(atomic_load(&s_guard_calls) == 1U);
    assert(atomic_load(&s_commit_calls) == 0U);
    assert(system_pm_fakes_sleep_count() == 0U);
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);

    /* A failed light-sleep entry is reported and still completes. */
    s_guard_result = true;
    system_pm_fakes_set_light_sleep_result(ESP_FAIL);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 4U));
    assert(system_pm_fakes_sleep_count() == 1U);
    assert(atomic_load(&s_wake_sleep_result) == (unsigned)ESP_FAIL);
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);

    /* A failing restore hook is reported as a sleep error. */
    system_pm_fakes_set_light_sleep_result(ESP_OK);
    s_complete_result = ESP_FAIL;
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 5U));
    assert(atomic_load(&s_wake_complete_result) == (unsigned)ESP_FAIL);
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);

    /* A failed restore leaves the service in recovery: deinit refuses until
       the retry succeeds, and cancel is that retry. */
    s_complete_result = ESP_OK;
    assert(system_pm_deinit() == ESP_ERR_INVALID_STATE);
    assert(system_pm_cancel_standby() == ESP_OK);
    _deinit_and_wait();
}

static void _test_cancel_queued_and_recovery(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    const system_pm_config_t config = _config();

    assert(system_pm_init(&config) == ESP_OK);

    /* Cancelling with nothing in flight is a no-op. */
    assert(system_pm_cancel_standby() == ESP_OK);
    assert(system_pm_fakes_sleep_count() == 0U);

    /* A failed restore leaves the service in recovery. Cancel retries the
       restore and reports its result, which is still failing here. */
    s_complete_result = ESP_FAIL;
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(system_pm_cancel_standby() == ESP_FAIL);
    assert(atomic_load(&s_complete_calls) == 2U);

    /* Once the restore succeeds, cancel converges and standby is admitted
       again. */
    s_complete_result = ESP_OK;
    assert(system_pm_cancel_standby() == ESP_OK);
    assert(atomic_load(&s_complete_calls) == 3U);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 2U));
    assert(system_pm_fakes_sleep_count() == 2U);
    _deinit_and_wait();
}

static void _test_cpu_lock_refcount(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    const system_pm_config_t config = _config();

    assert(system_pm_acquire_cpu_max_freq() == ESP_ERR_INVALID_STATE);
    assert(system_pm_release_cpu_max_freq() == ESP_ERR_INVALID_STATE);

    assert(system_pm_init(&config) == ESP_OK);
    assert(system_pm_release_cpu_max_freq() == ESP_ERR_INVALID_STATE);
    assert(system_pm_acquire_cpu_max_freq() == ESP_OK);
    assert(system_pm_fakes_acquire_count() == 1U);
    assert(system_pm_acquire_cpu_max_freq() == ESP_OK);
    /* The second reference is counted, not re-acquired. */
    assert(system_pm_fakes_acquire_count() == 1U);
    assert(system_pm_release_cpu_max_freq() == ESP_OK);
    assert(system_pm_fakes_release_count() == 0U);
    assert(system_pm_release_cpu_max_freq() == ESP_OK);
    assert(system_pm_fakes_release_count() == 1U);

    /* A held reference is released during deinit, and a failed release is
       retried by the next deinit instead of leaking the lock. */
    assert(system_pm_acquire_cpu_max_freq() == ESP_OK);
    system_pm_fakes_fail_lock_release(ESP_FAIL);
    assert(system_pm_deinit() == ESP_FAIL);
    assert(system_pm_fakes_live_locks() == 1U);
    _deinit_and_wait();
    assert(system_pm_fakes_live_locks() == 0U);
    assert(system_pm_fakes_delete_count() == 1U);
    assert(system_pm_acquire_cpu_max_freq() == ESP_ERR_INVALID_STATE);
}

static void _test_deinit_rejects_committed_sleep(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    const system_pm_config_t config = _config();

    assert(system_pm_init(&config) == ESP_OK);
    /* The committed transaction remains in SLEEPING until restore returns. */
    atomic_store(&s_hold_complete, true);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_complete_calls, 1U));
    assert(system_pm_fakes_sleep_count() == 1U);
    assert(system_pm_deinit() == ESP_ERR_INVALID_STATE);
    atomic_store(&s_hold_complete, false);
    assert(_wait_for_count(&s_wake_calls, 1U));
    _deinit_and_wait();
}

static void _test_worker_stop_tail(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    const system_pm_config_t config = _config();

    for (unsigned cycle = 0U; cycle < 3U; ++cycle)
    {
        assert(system_pm_init(&config) == ESP_OK);
        assert(system_pm_request_standby() == ESP_OK);
        assert(_wait_for_count(&s_wake_calls, cycle + 1U));
        assert(system_pm_fakes_sleep_count() == cycle + 1U);
        _deinit_and_wait();
        assert(system_pm_fakes_live_locks() == 0U);
    }
}

static void _test_wake_plan_timer_and_reduced_mask(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_TIMER), 0U);
    s_plan_mask = UINT64_C(1) << TEST_WAKE_GPIO;
    s_plan_deadline = INT64_C(1750000);
    system_pm_config_t config = _config();

    config.plan_wake = _plan_wake;
    assert(system_pm_init(&config) == ESP_OK);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(atomic_load(&s_plan_calls) == 1U);
    assert(system_pm_fakes_last_ext1_mask() ==
           (UINT64_C(1) << TEST_WAKE_GPIO));
    assert(system_pm_fakes_ext1_disable_count() == 1U);
    assert(system_pm_fakes_timer_enable_count() == 1U);
    assert(system_pm_fakes_last_timer_us() == 750000U);
    assert(system_pm_fakes_timer_disable_count() == 1U);
    assert(system_pm_fakes_last_disable_source() ==
           (int)ESP_SLEEP_WAKEUP_TIMER);
    assert(!system_pm_fakes_timer_active());
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_TIMER);
    assert(atomic_load(&s_wake_source_index) == SYSTEM_PM_WAKE_SOURCE_NONE);
    assert(atomic_load(&s_wake_sleep_us) == 300000LL);
    _deinit_and_wait();
}

static void _test_wake_plan_deep_sleep(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};
    const uint64_t digital_bit = UINT64_C(1) << 61;

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    system_pm_fakes_set_wakeup(0U, 0U);
    s_plan_mask = (UINT64_C(1) << TEST_WAKE_GPIO) | digital_bit;
    s_plan_deadline = INT64_C(1750000);
    s_plan_deep_sleep = true;
    system_pm_config_t config = _config();

    config.wake_sources[2] = (system_pm_wake_source_t)
    {
        .gpio_num = 61, .active_level = SYSTEM_PM_WAKE_LEVEL_LOW, .digital = true,
    };
    config.wake_source_count = 3U;
    config.plan_wake = _plan_wake;
    assert(system_pm_init(&config) == ESP_OK);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(atomic_load(&s_plan_calls) == 1U);
    assert(system_pm_fakes_deep_sleep_count() == 1U);
    assert(system_pm_fakes_sleep_count() == 0U);
    assert(system_pm_fakes_last_ext1_mask() ==
           (UINT64_C(1) << TEST_WAKE_GPIO));
    assert(system_pm_fakes_ext1_disable_count() == 1U);
    assert(system_pm_fakes_timer_enable_count() == 0U);
    assert(system_pm_fakes_timer_disable_count() == 0U);
    assert(!system_pm_fakes_timer_active());
    assert(atomic_load(&s_prepare_calls) == 1U);
    assert(atomic_load(&s_complete_calls) == 1U);
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);
    assert(atomic_load(&s_wake_sleep_result) ==
           (unsigned)ESP_ERR_SLEEP_REJECT);
    assert(atomic_load(&s_wake_sleep_us) == 0LL);

    /* A deep-sleep plan with only a digital key is rejected before sleep. */
    s_plan_mask = digital_bit;
    s_plan_deadline = 0;
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 2U));
    assert(atomic_load(&s_plan_calls) == 2U);
    assert(system_pm_fakes_deep_sleep_count() == 1U);
    assert(system_pm_fakes_sleep_count() == 0U);
    assert(system_pm_fakes_timer_enable_count() == 0U);
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_SLEEP_ERROR);
    assert(atomic_load(&s_complete_calls) == 2U);
    _deinit_and_wait();
}

static void _test_wake_plan_aborted_commit_cleanup(void)
{
    const int rtc_gpios[] = {TEST_WAKE_GPIO, TEST_WAKE_GPIO_SECOND};

    _reset_counters();
    system_pm_fakes_set_rtc_gpios(rtc_gpios, 2U);
    system_pm_fakes_set_wakeup(BIT(ESP_SLEEP_WAKEUP_EXT1),
                               UINT64_C(1) << TEST_WAKE_GPIO_SECOND);
    s_plan_mask = UINT64_C(1) << TEST_WAKE_GPIO;
    s_plan_deadline = INT64_C(1750000);
    s_guard_result = false;
    system_pm_config_t config = _config();

    config.plan_wake = _plan_wake;
    assert(system_pm_init(&config) == ESP_OK);
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 1U));
    assert(atomic_load(&s_guard_calls) == 1U);
    assert(atomic_load(&s_commit_calls) == 0U);
    assert(system_pm_fakes_sleep_count() == 0U);
    assert(system_pm_fakes_ext1_enable_count() == 1U);
    assert(system_pm_fakes_ext1_disable_count() == 1U);
    assert(system_pm_fakes_timer_enable_count() == 1U);
    assert(system_pm_fakes_last_timer_us() == 750000U);
    assert(system_pm_fakes_timer_disable_count() == 1U);
    assert(!system_pm_fakes_timer_active());

    /* An ordinary standby keeps the full mask and arms no timer. */
    s_guard_result = true;
    s_plan_mask = (UINT64_C(1) << TEST_WAKE_GPIO) |
                  (UINT64_C(1) << TEST_WAKE_GPIO_SECOND);
    s_plan_deadline = 0;
    assert(system_pm_request_standby() == ESP_OK);
    assert(_wait_for_count(&s_wake_calls, 2U));
    assert(atomic_load(&s_plan_calls) == 2U);
    assert(system_pm_fakes_sleep_count() == 1U);
    assert(system_pm_fakes_timer_enable_count() == 1U);
    assert(system_pm_fakes_timer_disable_count() == 1U);
    assert(!system_pm_fakes_timer_active());
    assert(system_pm_fakes_last_ext1_mask() ==
           ((UINT64_C(1) << TEST_WAKE_GPIO) |
            (UINT64_C(1) << TEST_WAKE_GPIO_SECOND)));
    assert(atomic_load(&s_wake_reason) == SYSTEM_PM_WAKE_REASON_GPIO);
    assert(atomic_load(&s_wake_source_index) == 1);
    assert(atomic_load(&s_wake_sleep_us) == 300000LL);
    _deinit_and_wait();
}

int main(void)
{
    _deinit_and_wait();
    _test_config_validation();
    _test_init_idempotence_and_deinit();
    _test_init_failures_roll_back();
    _test_standby_cycle();
    _test_digital_key_wake();
    _test_high_level_wake_sources();
    _test_wake_reason_classification();
    _test_sleep_hook_failures();
    _test_cancel_queued_and_recovery();
    _test_cpu_lock_refcount();
    _test_deinit_rejects_committed_sleep();
    _test_worker_stop_tail();
    _test_wake_plan_timer_and_reduced_mask();
    _test_wake_plan_deep_sleep();
    _test_wake_plan_aborted_commit_cleanup();
    _deinit_and_wait();
    printf("system_pm host tests passed\n");
    return 0;
}
