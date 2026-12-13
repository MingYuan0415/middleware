#define DBG_TAG "default"
#include "mt_log.h"
#include "mt_log_test.h"

void mt_log_default_emit(void)
{
    LOG_E("error");
    LOG_W("warn");
    LOG_I("info");
    LOG_D("debug");
    LOG_V("verbose");
}
