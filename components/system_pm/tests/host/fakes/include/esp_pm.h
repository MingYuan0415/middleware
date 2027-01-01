#ifndef __SYSTEM_PM_HOST_ESP_PM_H__
#define __SYSTEM_PM_HOST_ESP_PM_H__

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum
{
    ESP_PM_CPU_FREQ_MAX = 0,
    ESP_PM_APB_FREQ_MAX,
    ESP_PM_NO_LIGHT_SLEEP,
    ESP_PM_LOCK_MAX,
} esp_pm_lock_type_t;

typedef struct esp_pm_lock *esp_pm_lock_handle_t;

typedef struct
{
    int max_freq_mhz;
    int min_freq_mhz;
    bool light_sleep_enable;
} esp_pm_config_t;

typedef esp_err_t (*esp_pm_sleep_exit_cb_t)(int64_t elapsed_us, void *context);

typedef struct
{
    esp_pm_sleep_exit_cb_t exit_cb;
} esp_pm_sleep_cbs_register_config_t;

typedef struct
{
    uint32_t acquired;
} esp_pm_lock_stats_t;

esp_err_t esp_pm_lock_create(esp_pm_lock_type_t lock_type, int arg,
                             const char *name,
                             esp_pm_lock_handle_t *out_handle);
esp_err_t esp_pm_lock_acquire(esp_pm_lock_handle_t handle);
esp_err_t esp_pm_lock_release(esp_pm_lock_handle_t handle);
esp_err_t esp_pm_lock_delete(esp_pm_lock_handle_t handle);
esp_err_t esp_pm_configure(const esp_pm_config_t *config);
esp_err_t esp_pm_light_sleep_register_cbs(
    esp_pm_sleep_cbs_register_config_t *config);
esp_err_t esp_pm_light_sleep_unregister_cbs(
    esp_pm_sleep_cbs_register_config_t *config);
esp_err_t esp_pm_get_lock_stats_all(esp_pm_lock_stats_t *stats);

#endif /* __SYSTEM_PM_HOST_ESP_PM_H__ */
