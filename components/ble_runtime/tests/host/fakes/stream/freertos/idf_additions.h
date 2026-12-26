#ifndef __STREAM_HOST_IDF_ADDITIONS_H__
#define __STREAM_HOST_IDF_ADDITIONS_H__

#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*entry)(void *), const char *name,
        uint32_t depth, void *arg, UBaseType_t priority, TaskHandle_t *task,
        BaseType_t core, UBaseType_t caps);
void vTaskDeleteWithCaps(TaskHandle_t task);

#ifdef __cplusplus
}
#endif

#endif /* __STREAM_HOST_IDF_ADDITIONS_H__ */
