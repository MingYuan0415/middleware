#ifndef __HEADSET_HOST_ESP_CHECK_H__
#define __HEADSET_HOST_ESP_CHECK_H__

#include "esp_err.h"

#define ESP_RETURN_ON_ERROR(expression, ...) do { \
    const esp_err_t check_result = (expression); \
    if (check_result != ESP_OK) return check_result; \
} while (0)

#endif /* __HEADSET_HOST_ESP_CHECK_H__ */
