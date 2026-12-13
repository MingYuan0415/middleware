#define DBG_TAG "warn"
#define DBG_LVL DBG_WARN
#include "mt_log.h"
#include "mt_log_test.h"

static int s_side_effects;

static int _side_effect(void)
{
    return ++s_side_effects;
}

int mt_log_warn_emit(void)
{
    LOG_E("error %d", _side_effect());
    LOG_W("warn %d", _side_effect());
    LOG_I("info %d", _side_effect());
    LOG_D("debug %d", _side_effect());
    LOG_V("verbose %d", _side_effect());
    return s_side_effects;
}
