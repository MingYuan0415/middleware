/** @file Host test logging macros that forward LOG_I to stderr. */
#ifndef __DEVICE_LINK_FILE_HOST_MT_LOG_H__
#define __DEVICE_LINK_FILE_HOST_MT_LOG_H__

#include <stdio.h>

#define LOG_E(...) fprintf(stderr, __VA_ARGS__)
#define LOG_W(...) fprintf(stderr, __VA_ARGS__)
#define LOG_I(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#define LOG_D(...) ((void)0)
#define LOG_V(...) ((void)0)

#endif /* __DEVICE_LINK_FILE_HOST_MT_LOG_H__ */
