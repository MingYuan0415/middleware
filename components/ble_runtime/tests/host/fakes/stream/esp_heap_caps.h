#ifndef __STREAM_HOST_HEAP_CAPS_H__
#define __STREAM_HOST_HEAP_CAPS_H__

#include <stdint.h>
#include <stdlib.h>

#include "esp_err.h"

#define MALLOC_CAP_INTERNAL 1U
#define MALLOC_CAP_SPIRAM 2U
#define MALLOC_CAP_8BIT 4U
#define heap_caps_malloc(size, caps) malloc(size)
#define heap_caps_get_free_size(caps) ((caps) == MALLOC_CAP_INTERNAL ? 0x12345678U : 123456U)

esp_err_t heap_caps_monitor_local_minimum_free_size_start(void);
esp_err_t heap_caps_monitor_local_minimum_free_size_stop(void);
size_t heap_caps_get_minimum_free_size(uint32_t caps);

#endif /* __STREAM_HOST_HEAP_CAPS_H__ */
