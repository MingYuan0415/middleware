#ifndef __HOST_BLUEDROID_BTC_TASK_H__
#define __HOST_BLUEDROID_BTC_TASK_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OSI_THREAD_MAX_TIMEOUT UINT32_MAX

typedef struct osi_thread osi_thread_t;
typedef void (*osi_thread_func_t)(void *context);

osi_thread_t *btc_get_current_thread(void);
bool osi_thread_post(osi_thread_t *thread, osi_thread_func_t func, void *context, int queue, uint32_t timeout);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_BTC_TASK_H__ */
