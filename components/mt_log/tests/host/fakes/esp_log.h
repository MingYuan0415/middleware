#ifndef __MT_LOG_HOST_ESP_LOG_H__
#define __MT_LOG_HOST_ESP_LOG_H__

#include "mt_log_test.h"

#define ESP_LOGE(tag, ...) mt_log_host_capture(1, (tag), __VA_ARGS__)
#define ESP_LOGW(tag, ...) mt_log_host_capture(2, (tag), __VA_ARGS__)
#define ESP_LOGI(tag, ...) mt_log_host_capture(3, (tag), __VA_ARGS__)
#define ESP_LOGD(tag, ...) mt_log_host_capture(4, (tag), __VA_ARGS__)
#define ESP_LOGV(tag, ...) mt_log_host_capture(5, (tag), __VA_ARGS__)

#endif /* __MT_LOG_HOST_ESP_LOG_H__ */
