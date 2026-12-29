#ifndef __SYSTEM_PM_HOST_DRIVER_RTC_IO_H__
#define __SYSTEM_PM_HOST_DRIVER_RTC_IO_H__

#include <stdbool.h>

#include "esp_err.h"
#include "hal/gpio_types.h"

/** @brief Bind a GPIO to the RTC domain. */
esp_err_t rtc_gpio_init(gpio_num_t gpio_num);
/** @brief Return a GPIO to the digital domain. */
esp_err_t rtc_gpio_deinit(gpio_num_t gpio_num);
esp_err_t rtc_gpio_pullup_en(gpio_num_t gpio_num);
esp_err_t rtc_gpio_pullup_dis(gpio_num_t gpio_num);
esp_err_t rtc_gpio_pulldown_en(gpio_num_t gpio_num);
esp_err_t rtc_gpio_pulldown_dis(gpio_num_t gpio_num);
esp_err_t rtc_gpio_hold_dis(gpio_num_t gpio_num);

/** @brief True when the host fixture models @p gpio_num as RTC capable. */
bool system_pm_fakes_rtc_gpio_is_valid(int gpio_num);

#define RTC_GPIO_IS_VALID_GPIO(gpio_num) \
    system_pm_fakes_rtc_gpio_is_valid(gpio_num)

#endif /* __SYSTEM_PM_HOST_DRIVER_RTC_IO_H__ */
