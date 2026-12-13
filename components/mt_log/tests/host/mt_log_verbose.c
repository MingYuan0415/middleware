#define DBG_TAG "verbose"
#define DBG_LVL DBG_VERBOSE
#include "mt_log.h"
#include "mt_log_test.h"

void mt_log_verbose_emit(void)
{
    LOG_E("error");
    LOG_W("warn");
    LOG_I("info");
    LOG_D("debug");
    LOG_V("verbose");
}
