#include "freertos/semphr.h"

#include <stdbool.h>

static SemaphoreHandle_t _semaphore_create_static(
    StaticSemaphore_t *storage, bool recursive)
{
    if (storage == NULL)
    {
        return NULL;
    }
    pthread_mutexattr_t attributes;
    if (pthread_mutexattr_init(&attributes) != 0)
    {
        return NULL;
    }
    int result = recursive ?
                 pthread_mutexattr_settype(&attributes,
                                           PTHREAD_MUTEX_RECURSIVE) : 0;
    if (result == 0)
    {
        result = pthread_mutex_init(&storage->mutex, &attributes);
    }
    (void)pthread_mutexattr_destroy(&attributes);
    if (result != 0)
    {
        return NULL;
    }
    storage->initialized = 1;
    return storage;
}

SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *storage)
{
    return _semaphore_create_static(storage, false);
}

SemaphoreHandle_t xSemaphoreCreateRecursiveMutexStatic(
    StaticSemaphore_t *storage)
{
    return _semaphore_create_static(storage, true);
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore,
                          TickType_t timeout_ticks)
{
    (void)timeout_ticks;
    if (semaphore == NULL || !semaphore->initialized)
    {
        return pdFALSE;
    }
    return pthread_mutex_lock(&semaphore->mutex) == 0 ? pdTRUE : pdFALSE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    if (semaphore == NULL || !semaphore->initialized)
    {
        return pdFALSE;
    }
    return pthread_mutex_unlock(&semaphore->mutex) == 0 ? pdTRUE : pdFALSE;
}

BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t semaphore,
                                   TickType_t timeout_ticks)
{
    return xSemaphoreTake(semaphore, timeout_ticks);
}

BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t semaphore)
{
    return xSemaphoreGive(semaphore);
}

void vSemaphoreDelete(SemaphoreHandle_t semaphore)
{
    if (semaphore != NULL && semaphore->initialized)
    {
        (void)pthread_mutex_destroy(&semaphore->mutex);
        semaphore->initialized = 0;
    }
}
