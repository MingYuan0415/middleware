#ifndef __SYSTEM_PM_HOST_ESP_SLEEP_INTERNAL_H__
#define __SYSTEM_PM_HOST_ESP_SLEEP_INTERNAL_H__

#include "esp_err.h"

typedef struct
{
    esp_err_t sleep_request_result;
} esp_sleep_context_t;

void esp_sleep_set_sleep_context(esp_sleep_context_t *sleep_context);

#endif /* __SYSTEM_PM_HOST_ESP_SLEEP_INTERNAL_H__ */
