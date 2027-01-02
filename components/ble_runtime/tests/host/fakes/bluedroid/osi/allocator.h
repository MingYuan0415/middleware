#ifndef __HOST_BLUEDROID_ALLOCATOR_H__
#define __HOST_BLUEDROID_ALLOCATOR_H__

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void *osi_malloc(size_t size);
void osi_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif /* __HOST_BLUEDROID_ALLOCATOR_H__ */
