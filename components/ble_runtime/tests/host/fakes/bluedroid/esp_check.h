#ifndef __HOST_BLUEDROID_ESP_CHECK_H__
#define __HOST_BLUEDROID_ESP_CHECK_H__

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ESP_RETURN_ON_ERROR(expr, ...)       \
    do                                      \
    {                                       \
        const esp_err_t error = (expr);     \
        if (error != ESP_OK)                \
        {                                   \
            return error;                   \
        }                                   \
    } while (0)

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_ESP_CHECK_H__ */
