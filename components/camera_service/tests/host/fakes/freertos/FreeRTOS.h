#ifndef FREERTOS_H
#define FREERTOS_H

#include <stdint.h>

typedef int BaseType_t;
typedef unsigned int UBaseType_t;
typedef uint32_t TickType_t;
typedef int portMUX_TYPE;
typedef void *TaskHandle_t;

#define portMUX_INITIALIZER_UNLOCKED 0
#define pdPASS 1
#define pdFAIL 0
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTICKS_TO_MS(ticks) ((uint32_t)(ticks))

void fake_task_critical_enter(portMUX_TYPE *mux);
void fake_task_critical_exit(portMUX_TYPE *mux);

#define taskENTER_CRITICAL(mux) fake_task_critical_enter(mux)
#define taskEXIT_CRITICAL(mux) fake_task_critical_exit(mux)

#endif
