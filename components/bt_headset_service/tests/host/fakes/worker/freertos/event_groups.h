#ifndef __BT_HEADSET_HOST_EVENT_GROUPS_H__
#define __BT_HEADSET_HOST_EVENT_GROUPS_H__

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

typedef unsigned EventBits_t;
typedef atomic_uint StaticEventGroup_t;
typedef StaticEventGroup_t *EventGroupHandle_t;

#define BIT0 (1U << 0)
#define BIT1 (1U << 1)
#define BIT2 (1U << 2)
#define BIT3 (1U << 3)
#define BIT4 (1U << 4)
#define BIT5 (1U << 5)
#define BIT6 (1U << 6)

static inline EventGroupHandle_t xEventGroupCreateStatic(StaticEventGroup_t *storage)
{
    atomic_init(storage, 0U);
    return storage;
}

static inline EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits)
{
    return atomic_fetch_and(group, ~(EventBits_t)bits);
}

static inline EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits)
{
    return atomic_fetch_or(group, bits) | bits;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits,
                                BaseType_t clear_on_exit, BaseType_t wait_for_all,
                                TickType_t ticks_to_wait);

BaseType_t xTaskCreatePinnedToCore(void (*entry)(void *), const char *name,
                                   uint32_t size, void *ctx, UBaseType_t prio,
                                   TaskHandle_t *out, BaseType_t core);

static inline BaseType_t xQueueReset(QueueHandle_t queue)
{
    pthread_mutex_lock(&queue->lock);
    queue->head = 0U;
    queue->tail = 0U;
    queue->count = 0U;
    pthread_mutex_unlock(&queue->lock);
    return pdPASS;
}

static inline UBaseType_t uxQueueSpacesAvailable(QueueHandle_t queue)
{
    UBaseType_t spaces;
    pthread_mutex_lock(&queue->lock);
    spaces = (UBaseType_t)(queue->capacity - queue->count);
    pthread_mutex_unlock(&queue->lock);
    return spaces;
}

static inline BaseType_t xQueueSendToFront(QueueHandle_t queue, const void *item,
        TickType_t timeout_ticks)
{
    (void)timeout_ticks;
    pthread_mutex_lock(&queue->lock);
    if (queue->count == queue->capacity)
    {
        pthread_mutex_unlock(&queue->lock);
        return pdFALSE;
    }
    queue->tail = (queue->tail + queue->capacity - 1U) % queue->capacity;
    memcpy(queue->items + queue->tail * queue->item_size, item, queue->item_size);
    queue->count++;
    pthread_cond_broadcast(&queue->changed);
    pthread_mutex_unlock(&queue->lock);
    return pdTRUE;
}

#endif /* __BT_HEADSET_HOST_EVENT_GROUPS_H__ */
