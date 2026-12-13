#ifndef __MT_LOG_HOST_TEST_H__
#define __MT_LOG_HOST_TEST_H__

#ifdef __cplusplus
extern "C" {
#endif

void mt_log_host_capture(int level, const char *tag, const char *format, ...);

void mt_log_verbose_emit(void);
int mt_log_warn_emit(void);
void mt_log_default_emit(void);

#ifdef __cplusplus
}
#endif

#endif /* __MT_LOG_HOST_TEST_H__ */
