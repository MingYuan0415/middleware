#define DBG_TAG "pm_idle"
#include "mt_log.h"

#include "system_pm.h"
#include "driver/gpio.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#define SYSTEM_PM_MEASURE_IDLE (CONFIG_PM_LIGHT_SLEEP_CALLBACKS && CONFIG_ESP_SLEEP_DEBUG)

#if SYSTEM_PM_MEASURE_IDLE
    #include "esp_private/esp_sleep_internal.h"
#endif

static esp_pm_lock_handle_t s_awake;
static uint64_t s_inputs;
static bool s_idle;
static bool s_automatic;
static int64_t s_started_us;

#if SYSTEM_PM_MEASURE_IDLE
static portMUX_TYPE s_stats_lock = portMUX_INITIALIZER_UNLOCKED;
static system_pm_idle_stats_t s_stats;
static esp_sleep_context_t s_entry;

/* IDF reports positive elapsed time even on rejection. Its wake cause may
 * still describe the last deep boot, so use the current request result. */
static esp_err_t IRAM_ATTR _idle_exit(int64_t elapsed_us, void *context)
{
    (void)context;
    if (elapsed_us > 0 && s_entry.sleep_request_result == ESP_OK)
    {
        portENTER_CRITICAL(&s_stats_lock);
        ++s_stats.cycles;
        s_stats.sleep_us += elapsed_us;
        portEXIT_CRITICAL(&s_stats_lock);
    }
    return ESP_OK;
}

static esp_pm_sleep_cbs_register_config_t s_callbacks = {.exit_cb = _idle_exit};
#endif

static void _idle_disarm(void)
{
#if SYSTEM_PM_MEASURE_IDLE
    esp_sleep_set_sleep_context(NULL);
#endif
    while (s_inputs)
    {
        const int pin = __builtin_ctzll(s_inputs);
        gpio_wakeup_disable(pin);
        s_inputs &= ~(UINT64_C(1) << pin);
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    /* IDF programs the next tickless deadline on each entry. Manual sleep
     * must never inherit that timer when its own deadline is zero. */
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
}

esp_err_t system_pm_idle_init(void)
{
    /* Keep the QSPI/PSRAM display path at its boot frequency through the
     * last DMA completion. Only a suspended panel can release this lock. */
    esp_err_t result = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "interactive", &s_awake);
    if (result != ESP_OK)
    {
        return result;
    }
    result = esp_pm_lock_acquire(s_awake);
    if (result != ESP_OK)
    {
        esp_pm_lock_delete(s_awake);
        s_awake = NULL;
        return result;
    }
    esp_pm_config_t pm =
    {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = CONFIG_XTAL_FREQ,
#if CONFIG_BT_CTRL_SLEEP_ENABLE && CONFIG_FREERTOS_USE_TICKLESS_IDLE
        .light_sleep_enable = true,
#endif
    };
#if SYSTEM_PM_MEASURE_IDLE
    if (pm.light_sleep_enable && esp_pm_light_sleep_register_cbs(&s_callbacks) != ESP_OK)
    {
        pm.light_sleep_enable = false;
    }
#endif
    result = esp_pm_configure(&pm);
    if (result != ESP_OK && pm.light_sleep_enable)
    {
#if SYSTEM_PM_MEASURE_IDLE
        esp_pm_light_sleep_unregister_cbs(&s_callbacks);
#endif
        LOG_W("automatic sleep unavailable (%d), using DFS", (int)result);
        pm.light_sleep_enable = false;
        result = esp_pm_configure(&pm);
    }
    s_automatic = result == ESP_OK && pm.light_sleep_enable;
    if (s_automatic)
    {
        /* esp_pm_configure seeds a zero-length tickless timer. The first
         * standby may be manual, before any automatic window has ended. */
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
    }
    if (result != ESP_OK)
    {
        esp_pm_lock_release(s_awake);
        esp_pm_lock_delete(s_awake);
        s_awake = NULL;
    }
    return result;
}

bool system_pm_idle_available(void)
{
    return s_automatic;
}

esp_err_t system_pm_idle_begin(uint64_t active_low_inputs)
{
    if (!s_awake || !active_low_inputs)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_automatic)
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (s_idle)
    {
        return ESP_OK;
    }
    esp_err_t result = ESP_OK;
    while (active_low_inputs && result == ESP_OK)
    {
        const int pin = __builtin_ctzll(active_low_inputs);
        const uint64_t bit = UINT64_C(1) << pin;
        result = gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL);
        if (result == ESP_OK)
        {
            s_inputs |= bit;
        }
        active_low_inputs &= ~bit;
    }
    if (result == ESP_OK)
    {
        result = esp_sleep_enable_gpio_wakeup();
    }
    if (result == ESP_OK)
    {
        s_started_us = esp_timer_get_time();
#if SYSTEM_PM_MEASURE_IDLE
        esp_sleep_set_sleep_context(&s_entry);
#endif
        result = esp_pm_lock_release(s_awake);
    }
    if (result != ESP_OK)
    {
        _idle_disarm();
        return result;
    }
    s_idle = true;
    return ESP_OK;
}

esp_err_t system_pm_idle_end(system_pm_idle_stats_t *stats)
{
    if (!s_idle)
    {
        return ESP_OK;
    }
    const esp_err_t result = esp_pm_lock_acquire(s_awake);
    if (result != ESP_OK)
    {
        return result;
    }
    s_idle = false;
    _idle_disarm();
    system_pm_idle_stats_t window = {0};
#if SYSTEM_PM_MEASURE_IDLE
    portENTER_CRITICAL(&s_stats_lock);
    window = s_stats;
    s_stats = (system_pm_idle_stats_t)
    {
        0
    };
    portEXIT_CRITICAL(&s_stats_lock);
#endif
    window.elapsed_us = esp_timer_get_time() - s_started_us;
    if (stats)
    {
        *stats = window;
    }
#if SYSTEM_PM_MEASURE_IDLE
    if (!window.cycles && window.elapsed_us > 1000000)
    {
        esp_pm_lock_stats_t locks[ESP_PM_LOCK_MAX];
        if (esp_pm_get_lock_stats_all(locks) == ESP_OK)
        {
            LOG_W("no sleep, locks cpu=%u (incl. interactive) apb=%u awake=%u",
                  (unsigned)locks[ESP_PM_CPU_FREQ_MAX].acquired,
                  (unsigned)locks[ESP_PM_APB_FREQ_MAX].acquired,
                  (unsigned)locks[ESP_PM_NO_LIGHT_SLEEP].acquired);
        }
    }
#endif
    return ESP_OK;
}

esp_err_t system_pm_idle_deinit(void)
{
    if (!s_awake)
    {
        return ESP_OK;
    }
    esp_err_t result = system_pm_idle_end(NULL);
    if (result != ESP_OK)
    {
        return result;
    }
    const esp_pm_config_t pm =
    {
        .min_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
    };
    result = esp_pm_configure(&pm);
    if (result != ESP_OK)
    {
        return result;
    }
#if SYSTEM_PM_MEASURE_IDLE
    if (s_automatic)
    {
        esp_pm_light_sleep_unregister_cbs(&s_callbacks);
    }
#endif
    s_automatic = false;
    esp_pm_lock_release(s_awake);
    result = esp_pm_lock_delete(s_awake);
    if (result == ESP_OK)
    {
        s_awake = NULL;
    }
    return result;
}
