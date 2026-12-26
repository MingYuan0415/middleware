#ifndef __STREAM_HOST_MT_LOG_H__
#define __STREAM_HOST_MT_LOG_H__

void stream_test_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#define LOG_I(...) stream_test_log(__VA_ARGS__)
#define LOG_W(...) LOG_I(__VA_ARGS__)
#define LOG_E(...) LOG_I(__VA_ARGS__)

#endif /* __STREAM_HOST_MT_LOG_H__ */
