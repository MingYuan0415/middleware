#ifndef __SYSTEM_PM_HOST_DRIVER_GPIO_H__
#define __SYSTEM_PM_HOST_DRIVER_GPIO_H__

#include "esp_err.h"
#include "hal/gpio_types.h"

typedef enum
{
    GPIO_INTR_LOW_LEVEL,
    GPIO_INTR_HIGH_LEVEL,
} gpio_int_type_t;

int gpio_get_level(gpio_num_t gpio);
esp_err_t gpio_wakeup_enable(gpio_num_t gpio, gpio_int_type_t level);
esp_err_t gpio_wakeup_disable(gpio_num_t gpio);

#endif /* __SYSTEM_PM_HOST_DRIVER_GPIO_H__ */
