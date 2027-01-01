#include "system_pm_fakes.h"

#include <assert.h>
#include <string.h>

#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"

#define SYSTEM_PM_FAKES_MAX_GPIO SOC_GPIO_PIN_COUNT

struct esp_pm_lock
{
    int marker;
};

typedef struct fake_lock_state
{
    bool live;
    unsigned refs;
} fake_lock_state_t;

static struct esp_pm_lock s_lock_marker;
static fake_lock_state_t s_lock;
static esp_err_t s_fail_lock_create;
static esp_err_t s_fail_lock_acquire;
static esp_err_t s_fail_lock_release;
static esp_err_t s_fail_lock_delete;
static esp_err_t s_enable_ext1_result;
static esp_err_t s_light_sleep_result;
static uint32_t s_wakeup_causes;
static uint64_t s_ext1_status;
static uint64_t s_low_inputs;
static uint64_t s_last_ext1_mask;
static int s_last_ext1_mode = -1;
static unsigned s_acquire_count;
static unsigned s_release_count;
static unsigned s_delete_count;
static unsigned s_sleep_count;
static unsigned s_deep_sleep_count;
static unsigned s_ext1_enable_count;
static unsigned s_ext1_disable_count;
static int64_t s_time_us;
static bool s_timer_enabled;
static unsigned s_timer_enable_count;
static unsigned s_timer_disable_count;
static uint64_t s_last_timer_us;
static int s_last_disable_source;
static bool s_rtc_gpios[SYSTEM_PM_FAKES_MAX_GPIO];
static unsigned s_rtc_gpio_count;
static uint64_t s_rtc_init_mask;
static int s_digital_gpio = -1;
static bool s_gpio_enabled;
static uint64_t s_rtc_pullup_mask;
static uint64_t s_rtc_pulldown_mask;
static uint64_t s_rtc_hold_released_mask;

void system_pm_fakes_reset(void)
{
    memset(&s_lock, 0, sizeof(s_lock));
    s_fail_lock_create = ESP_OK;
    s_fail_lock_acquire = ESP_OK;
    s_fail_lock_release = ESP_OK;
    s_fail_lock_delete = ESP_OK;
    s_enable_ext1_result = ESP_OK;
    s_light_sleep_result = ESP_OK;
    s_wakeup_causes = 0U;
    s_ext1_status = 0U;
    s_low_inputs = 0U;
    s_last_ext1_mask = 0U;
    s_last_ext1_mode = -1;
    s_acquire_count = 0U;
    s_release_count = 0U;
    s_delete_count = 0U;
    s_sleep_count = 0U;
    s_deep_sleep_count = 0U;
    s_ext1_enable_count = 0U;
    s_ext1_disable_count = 0U;
    s_time_us = INT64_C(1000000);
    s_timer_enabled = false;
    s_timer_enable_count = 0U;
    s_timer_disable_count = 0U;
    s_last_timer_us = 0U;
    s_last_disable_source = -1;
    s_rtc_gpio_count = 0U;
    s_rtc_init_mask = 0U;
    s_digital_gpio = -1;
    s_gpio_enabled = false;
    s_rtc_pullup_mask = 0U;
    s_rtc_pulldown_mask = 0U;
    s_rtc_hold_released_mask = 0U;
    memset(s_rtc_gpios, 0, sizeof(s_rtc_gpios));
}

void system_pm_fakes_fail_lock_create(esp_err_t result)
{
    s_fail_lock_create = result;
}

void system_pm_fakes_fail_lock_acquire(esp_err_t result)
{
    s_fail_lock_acquire = result;
}

void system_pm_fakes_fail_lock_release(esp_err_t result)
{
    s_fail_lock_release = result;
}

void system_pm_fakes_fail_lock_delete(esp_err_t result)
{
    s_fail_lock_delete = result;
}

void system_pm_fakes_set_enable_ext1_result(esp_err_t result)
{
    s_enable_ext1_result = result;
}

void system_pm_fakes_set_light_sleep_result(esp_err_t result)
{
    s_light_sleep_result = result;
}

void system_pm_fakes_set_wakeup(uint32_t causes, uint64_t ext1_status)
{
    s_wakeup_causes = causes;
    s_ext1_status = ext1_status;
}

unsigned system_pm_fakes_live_locks(void)
{
    return s_lock.live ? 1U : 0U;
}

unsigned system_pm_fakes_acquire_count(void)
{
    return s_acquire_count;
}

unsigned system_pm_fakes_release_count(void)
{
    return s_release_count;
}

unsigned system_pm_fakes_delete_count(void)
{
    return s_delete_count;
}

unsigned system_pm_fakes_sleep_count(void)
{
    return s_sleep_count;
}

unsigned system_pm_fakes_deep_sleep_count(void)
{
    return s_deep_sleep_count;
}

uint64_t system_pm_fakes_last_ext1_mask(void)
{
    return s_last_ext1_mask;
}

int system_pm_fakes_last_ext1_mode(void)
{
    return s_last_ext1_mode;
}

unsigned system_pm_fakes_ext1_enable_count(void)
{
    return s_ext1_enable_count;
}

unsigned system_pm_fakes_ext1_disable_count(void)
{
    return s_ext1_disable_count;
}

unsigned system_pm_fakes_timer_enable_count(void)
{
    return s_timer_enable_count;
}

unsigned system_pm_fakes_timer_disable_count(void)
{
    return s_timer_disable_count;
}

uint64_t system_pm_fakes_last_timer_us(void)
{
    return s_last_timer_us;
}

int system_pm_fakes_last_disable_source(void)
{
    return s_last_disable_source;
}

bool system_pm_fakes_timer_active(void)
{
    return s_timer_enabled;
}

unsigned system_pm_fakes_rtc_gpio_count(void)
{
    return s_rtc_gpio_count;
}

void system_pm_fakes_set_rtc_gpios(const int *gpios, size_t count)
{
    s_rtc_gpio_count = 0U;
    memset(s_rtc_gpios, 0, sizeof(s_rtc_gpios));
    for (size_t index = 0U; index < count; ++index)
    {
        const int gpio = gpios[index];
        if (gpio >= 0 && (size_t)gpio < SYSTEM_PM_FAKES_MAX_GPIO)
        {
            s_rtc_gpios[gpio] = true;
            ++s_rtc_gpio_count;
        }
    }
}

bool system_pm_fakes_rtc_gpio_is_valid(int gpio_num)
{
    return gpio_num >= 0 && (size_t)gpio_num < SYSTEM_PM_FAKES_MAX_GPIO &&
           s_rtc_gpios[gpio_num];
}

uint64_t system_pm_fakes_rtc_init_mask(void)
{
    return s_rtc_init_mask;
}

static uint64_t _rtc_gpio_bit(gpio_num_t gpio_num)
{
    assert(system_pm_fakes_rtc_gpio_is_valid(gpio_num));
    return UINT64_C(1) << (unsigned)gpio_num;
}

esp_err_t rtc_gpio_init(gpio_num_t gpio_num)
{
    const uint64_t bit = _rtc_gpio_bit(gpio_num);

    assert(s_last_ext1_mask & bit);
    s_rtc_init_mask |= bit;
    s_rtc_pullup_mask &= ~bit;
    s_rtc_pulldown_mask &= ~bit;
    s_rtc_hold_released_mask &= ~bit;
    return ESP_OK;
}

esp_err_t rtc_gpio_deinit(gpio_num_t gpio_num)
{
    const uint64_t bit = _rtc_gpio_bit(gpio_num);

    assert((s_rtc_init_mask & bit) != 0U);
    assert((s_rtc_hold_released_mask & bit) != 0U);
    s_rtc_init_mask &= ~bit;
    s_rtc_hold_released_mask &= ~bit;
    return ESP_OK;
}

esp_err_t rtc_gpio_pullup_en(gpio_num_t gpio_num)
{
    s_rtc_pullup_mask |= _rtc_gpio_bit(gpio_num);
    return ESP_OK;
}

esp_err_t rtc_gpio_pullup_dis(gpio_num_t gpio_num)
{
    s_rtc_pullup_mask &= ~_rtc_gpio_bit(gpio_num);
    return ESP_OK;
}

esp_err_t rtc_gpio_pulldown_en(gpio_num_t gpio_num)
{
    s_rtc_pulldown_mask |= _rtc_gpio_bit(gpio_num);
    return ESP_OK;
}

esp_err_t rtc_gpio_pulldown_dis(gpio_num_t gpio_num)
{
    s_rtc_pulldown_mask &= ~_rtc_gpio_bit(gpio_num);
    return ESP_OK;
}

esp_err_t rtc_gpio_hold_dis(gpio_num_t gpio_num)
{
    s_rtc_hold_released_mask |= _rtc_gpio_bit(gpio_num);
    return ESP_OK;
}

esp_err_t esp_pm_lock_create(esp_pm_lock_type_t lock_type, int arg,
                             const char *name,
                             esp_pm_lock_handle_t *out_handle)
{
    (void)arg;
    (void)name;
    (void)lock_type;
    if (out_handle == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_fail_lock_create != ESP_OK)
    {
        const esp_err_t result = s_fail_lock_create;

        s_fail_lock_create = ESP_OK;
        return result;
    }
    s_lock.live = true;
    s_lock.refs = 0U;
    *out_handle = &s_lock_marker;
    return ESP_OK;
}

esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t handle)
{
    if (handle != &s_lock_marker || !s_lock.live)
    {
        return ESP_ERR_INVALID_ARG;
    }
    ++s_acquire_count;
    if (s_fail_lock_acquire != ESP_OK)
    {
        const esp_err_t result = s_fail_lock_acquire;

        s_fail_lock_acquire = ESP_OK;
        return result;
    }
    ++s_lock.refs;
    return ESP_OK;
}

esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t handle)
{
    if (handle != &s_lock_marker || !s_lock.live)
    {
        return ESP_ERR_INVALID_ARG;
    }
    ++s_release_count;
    if (s_fail_lock_release != ESP_OK)
    {
        const esp_err_t result = s_fail_lock_release;

        s_fail_lock_release = ESP_OK;
        return result;
    }
    if (s_lock.refs == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }
    --s_lock.refs;
    return ESP_OK;
}

esp_err_t esp_pm_lock_delete(esp_pm_lock_handle_t handle)
{
    if (handle != &s_lock_marker || !s_lock.live)
    {
        return ESP_ERR_INVALID_ARG;
    }
    ++s_delete_count;
    if (s_fail_lock_delete != ESP_OK)
    {
        const esp_err_t result = s_fail_lock_delete;

        s_fail_lock_delete = ESP_OK;
        return result;
    }
    s_lock.live = false;
    return ESP_OK;
}

void system_pm_fakes_set_low_inputs(uint64_t mask)
{
    s_low_inputs = mask;
}

int gpio_get_level(gpio_num_t gpio)
{
    assert(s_rtc_init_mask == 0U);
    return (s_low_inputs & (UINT64_C(1) << gpio)) == 0;
}

esp_err_t gpio_wakeup_enable(gpio_num_t gpio, gpio_int_type_t level)
{
    assert(s_digital_gpio == -1 && !s_gpio_enabled);
    assert(gpio == 61 && level == GPIO_INTR_LOW_LEVEL);
    s_digital_gpio = gpio;
    return ESP_OK;
}

esp_err_t gpio_wakeup_disable(gpio_num_t gpio)
{
    assert(gpio == s_digital_gpio);
    s_digital_gpio = -1;
    return ESP_OK;
}

esp_err_t esp_sleep_enable_gpio_wakeup(void)
{
    assert(s_digital_gpio >= 0);
    s_gpio_enabled = true;
    return ESP_OK;
}

esp_err_t esp_sleep_enable_ext1_wakeup_io(uint64_t io_mask,
        esp_sleep_ext1_wakeup_mode_t level_mode)
{
    ++s_ext1_enable_count;
    s_last_ext1_mask = io_mask;
    s_last_ext1_mode = (int)level_mode;
    return s_enable_ext1_result;
}

esp_err_t esp_sleep_disable_ext1_wakeup_io(uint64_t io_mask)
{
    (void)io_mask;
    ++s_ext1_disable_count;
    return ESP_OK;
}

esp_err_t esp_sleep_enable_timer_wakeup(uint64_t time_in_us)
{
    ++s_timer_enable_count;
    s_last_timer_us = time_in_us;
    s_timer_enabled = true;
    return ESP_OK;
}

esp_err_t esp_sleep_disable_wakeup_source(esp_sleep_wakeup_cause_t source)
{
    s_last_disable_source = (int)source;
    if (source == ESP_SLEEP_WAKEUP_GPIO)
    {
        s_gpio_enabled = false;
    }
    if (source == ESP_SLEEP_WAKEUP_TIMER || source == ESP_SLEEP_WAKEUP_ALL)
    {
        ++s_timer_disable_count;
        s_timer_enabled = false;
    }
    return ESP_OK;
}

int64_t esp_timer_get_time(void)
{
    return s_time_us;
}

esp_err_t esp_light_sleep_start(void)
{
    const uint64_t mask = s_last_ext1_mask;

    if (s_wakeup_causes & BIT(ESP_SLEEP_WAKEUP_GPIO))
    {
        assert(s_gpio_enabled && s_digital_gpio == 61);
    }
    assert(s_rtc_init_mask == mask);
    assert((s_rtc_hold_released_mask & mask) == 0U);
    if (s_last_ext1_mode == (int)ESP_EXT1_WAKEUP_ANY_LOW)
    {
        assert((s_rtc_pullup_mask & mask) == mask);
        assert((s_rtc_pulldown_mask & mask) == 0U);
    }
    else
    {
        assert(s_last_ext1_mode == (int)ESP_EXT1_WAKEUP_ANY_HIGH);
        assert((s_rtc_pulldown_mask & mask) == mask);
        assert((s_rtc_pullup_mask & mask) == 0U);
    }
    ++s_sleep_count;
    if (s_light_sleep_result == ESP_OK)
    {
        s_time_us += INT64_C(300000);
    }
    return s_light_sleep_result;
}

esp_err_t esp_deep_sleep_try_to_start(void)
{
    ++s_deep_sleep_count;
    return ESP_ERR_SLEEP_REJECT;
}

uint32_t esp_sleep_get_wakeup_causes(void)
{
    return s_wakeup_causes;
}

uint64_t esp_sleep_get_ext1_wakeup_status(void)
{
    return s_ext1_status;
}
