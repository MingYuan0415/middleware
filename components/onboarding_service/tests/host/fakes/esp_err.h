#ifndef __ONBOARDING_SERVICE_HOST_ESP_ERR_H__
#define __ONBOARDING_SERVICE_HOST_ESP_ERR_H__

typedef int esp_err_t;

#define ESP_OK                         0
#define ESP_FAIL                      -1
#define ESP_ERR_INVALID_ARG            0x102
#define ESP_ERR_INVALID_STATE          0x103

#define ESP_ERR_NVS_BASE               0x1100
#define ESP_ERR_NVS_NOT_FOUND          (ESP_ERR_NVS_BASE + 0x02)

#endif /* __ONBOARDING_SERVICE_HOST_ESP_ERR_H__ */
