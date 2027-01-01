#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_pm.h"
#include "esp_private/esp_sleep_internal.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "system_pm.h"

#define PIN(n) (UINT64_C(1) << (n))

enum
{
    FAIL_NONE,
    FAIL_GPIO,
    FAIL_REGISTER,
    FAIL_CONFIGURE,
    FAIL_ACQUIRE,
    FAIL_RELEASE,
};

struct esp_pm_lock
{
    int unused;
};

static struct esp_pm_lock s_lock;
static int s_refs;
static bool s_auto;
static uint64_t s_pins;
static int s_timer;
static int s_fail;
static esp_pm_sleep_exit_cb_t s_exit_cb;
static esp_sleep_context_t *s_ctx;
static int64_t s_time_us;

static void _reset_fakes(void)
{
    s_refs = 0;
    s_auto = false;
    s_pins = 0;
    s_timer = 0;
    s_fail = FAIL_NONE;
    s_exit_cb = NULL;
    s_ctx = NULL;
    s_time_us = 0;
}

esp_err_t esp_pm_lock_create(esp_pm_lock_type_t lock_type, int arg,
                             const char *name, esp_pm_lock_handle_t *out_handle)
{
    (void)arg;
    (void)name;
    assert(lock_type == ESP_PM_CPU_FREQ_MAX);
    *out_handle = &s_lock;
    return ESP_OK;
}

esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t handle)
{
    assert(handle == &s_lock);
    if (s_fail == FAIL_ACQUIRE)
    {
        return ESP_FAIL;
    }
    ++s_refs;
    return ESP_OK;
}

esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t handle)
{
    assert(handle == &s_lock && s_refs > 0);
    assert(!s_auto || s_pins != 0);
    if (s_fail == FAIL_RELEASE)
    {
        return ESP_FAIL;
    }
    --s_refs;
    return ESP_OK;
}

esp_err_t esp_pm_lock_delete(esp_pm_lock_handle_t handle)
{
    assert(handle == &s_lock && s_refs == 0);
    return ESP_OK;
}

esp_err_t esp_pm_configure(const esp_pm_config_t *config)
{
    assert(s_refs == 1 && config->max_freq_mhz == 320);
    assert(!config->light_sleep_enable || config->min_freq_mhz == 40);
    s_auto = config->light_sleep_enable;
    if (s_fail == FAIL_CONFIGURE && config->light_sleep_enable)
    {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t esp_pm_light_sleep_register_cbs(
    esp_pm_sleep_cbs_register_config_t *config)
{
    if (s_fail == FAIL_REGISTER)
    {
        return ESP_FAIL;
    }
    s_exit_cb = config->exit_cb;
    return ESP_OK;
}

esp_err_t esp_pm_light_sleep_unregister_cbs(
    esp_pm_sleep_cbs_register_config_t *config)
{
    (void)config;
    s_exit_cb = NULL;
    return ESP_OK;
}

esp_err_t esp_pm_get_lock_stats_all(esp_pm_lock_stats_t *stats)
{
    memset(stats, 0, sizeof(*stats) * ESP_PM_LOCK_MAX);
    return ESP_OK;
}

esp_err_t gpio_wakeup_enable(gpio_num_t gpio, gpio_int_type_t level)
{
    const int pin = (int)gpio;
    assert(s_refs > 0 && level == GPIO_INTR_LOW_LEVEL);
    assert(pin >= 0 && pin < 64 && (s_pins & PIN(pin)) == 0);
    if (s_fail == FAIL_GPIO && pin == 61)
    {
        return ESP_FAIL;
    }
    s_pins |= PIN(pin);
    return ESP_OK;
}

esp_err_t gpio_wakeup_disable(gpio_num_t gpio)
{
    const int pin = (int)gpio;
    assert(s_refs > 0 && pin >= 0 && pin < 64);
    s_pins &= ~PIN(pin);
    return ESP_OK;
}

esp_err_t esp_sleep_enable_gpio_wakeup(void)
{
    assert(s_auto && s_pins != 0);
    return ESP_OK;
}

esp_err_t esp_sleep_disable_wakeup_source(esp_sleep_wakeup_cause_t source)
{
    s_timer += source == ESP_SLEEP_WAKEUP_TIMER;
    return ESP_OK;
}

void esp_sleep_set_sleep_context(esp_sleep_context_t *sleep_context)
{
    s_ctx = sleep_context;
}

int64_t esp_timer_get_time(void)
{
    return s_time_us;
}

static void _test_begin_failure(void)
{
    _reset_fakes();
    assert(system_pm_idle_init() == ESP_OK);
    assert(system_pm_idle_available());
    assert(s_refs == 1 && s_auto && s_timer == 1);
    assert(s_exit_cb != NULL && s_ctx == NULL);
    s_fail = FAIL_GPIO;
    assert(system_pm_idle_begin(PIN(2) | PIN(7) | PIN(61)) == ESP_FAIL);
    assert(s_pins == 0 && s_refs == 1 && s_timer == 2);
    assert(system_pm_idle_deinit() == ESP_OK);
    assert(s_refs == 0 && !s_auto && s_exit_cb == NULL);
    assert(s_ctx == NULL && s_pins == 0);
}

static void _test_idle_stats(void)
{
    _reset_fakes();
    assert(system_pm_idle_init() == ESP_OK);
    assert(system_pm_idle_begin(0) == ESP_ERR_INVALID_STATE);
    s_time_us = 500000;
    const uint64_t mask = PIN(2) | PIN(7) | PIN(61);
    assert(system_pm_idle_begin(mask) == ESP_OK);
    assert(s_pins == mask && s_refs == 0 && s_exit_cb != NULL);
    assert(system_pm_idle_begin(mask) == ESP_OK);
    assert(s_pins == mask && s_refs == 0 && s_timer == 1);
    assert(s_ctx != NULL);
    s_ctx->sleep_request_result = ESP_OK;
    assert(s_exit_cb(53000, NULL) == ESP_OK);
    s_ctx->sleep_request_result = ESP_ERR_SLEEP_REJECT;
    assert(s_exit_cb(2500, NULL) == ESP_OK);
    s_ctx->sleep_request_result = ESP_OK;
    assert(s_exit_cb(42000, NULL) == ESP_OK);
    assert(s_exit_cb(0, NULL) == ESP_OK);
    s_time_us = 600000;
    system_pm_idle_stats_t stats = {0};
    assert(system_pm_idle_end(&stats) == ESP_OK);
    assert(stats.elapsed_us == 100000 && stats.sleep_us == 95000);
    assert(stats.cycles == 2 && s_pins == 0 && s_refs == 1 && s_timer == 2);
    assert(system_pm_idle_end(NULL) == ESP_OK);
    assert(s_pins == 0 && s_refs == 1 && s_timer == 2);
    assert(system_pm_idle_deinit() == ESP_OK);
    assert(!system_pm_idle_available());
    assert(s_refs == 0 && !s_auto && s_exit_cb == NULL);
    assert(s_ctx == NULL && s_pins == 0);
    assert(system_pm_idle_deinit() == ESP_OK);
}

static void _test_pm_lock_failures(void)
{
    _reset_fakes();
    assert(system_pm_idle_init() == ESP_OK);
    const uint64_t mask = PIN(2) | PIN(7) | PIN(61);
    s_time_us = 200000;
    s_fail = FAIL_RELEASE;
    assert(system_pm_idle_begin(mask) == ESP_FAIL);
    assert(s_pins == 0 && s_ctx == NULL && s_refs == 1);
    assert(system_pm_idle_available());
    s_fail = FAIL_NONE;
    assert(system_pm_idle_begin(mask) == ESP_OK);
    assert(s_pins == mask && s_refs == 0 && s_ctx != NULL);
    s_ctx->sleep_request_result = ESP_OK;
    assert(s_exit_cb(5000, NULL) == ESP_OK);
    s_time_us = 300000;
    system_pm_idle_stats_t stats = {0};
    s_fail = FAIL_ACQUIRE;
    assert(system_pm_idle_end(&stats) == ESP_FAIL);
    assert(s_pins == mask && s_ctx != NULL && s_refs == 0);
    s_fail = FAIL_NONE;
    assert(system_pm_idle_end(&stats) == ESP_OK);
    assert(stats.elapsed_us == 100000 && stats.sleep_us == 5000);
    assert(stats.cycles == 1 && s_pins == 0 && s_refs == 1 && s_ctx == NULL);
    assert(system_pm_idle_deinit() == ESP_OK);
    assert(!system_pm_idle_available());
    assert(s_refs == 0 && !s_auto && s_exit_cb == NULL && s_ctx == NULL && s_pins == 0);
}

static void _test_fallbacks(void)
{
    for (int mode = 0; mode < 2; ++mode)
    {
        _reset_fakes();
        s_fail = mode == 0 ? FAIL_REGISTER : FAIL_CONFIGURE;
        assert(system_pm_idle_init() == ESP_OK);
        assert(!s_auto && s_refs == 1 && s_timer == 0);
        assert(s_exit_cb == NULL && s_ctx == NULL);
        assert(!system_pm_idle_available());
        assert(system_pm_idle_begin(PIN(2)) == ESP_ERR_NOT_SUPPORTED);
        assert(s_pins == 0 && s_refs == 1 && s_timer == 0);
        assert(system_pm_idle_deinit() == ESP_OK);
        assert(s_refs == 0 && !s_auto && s_exit_cb == NULL && s_ctx == NULL && s_pins == 0);
    }
}

int main(void)
{
    _test_begin_failure();
    _test_idle_stats();
    _test_pm_lock_failures();
    _test_fallbacks();
    return 0;
}
