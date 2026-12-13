#include "mt_log.h"
#include "mt_log_test.h"

#include <assert.h>
#include <string.h>

typedef struct mt_log_host_capture
{
    int level;
    const char *tag;
    const char *format;
} mt_log_host_capture_t;

static mt_log_host_capture_t s_captures[5];
static size_t s_count;

void mt_log_host_capture(int level, const char *tag, const char *format, ...)
{
    assert(s_count < sizeof(s_captures) / sizeof(s_captures[0]));
    s_captures[s_count++] = (mt_log_host_capture_t)
    {
        level, tag, format
    };
}

static void _expect(size_t index, int level, const char *tag,
                    const char *format)
{
    assert(index < s_count);
    const mt_log_host_capture_t *capture = &s_captures[index];
    assert(capture->level == level);
    assert(strcmp(capture->tag, tag) == 0);
    assert(strcmp(capture->format, format) == 0);
}

static void _test_api_contract(void)
{
    assert(DBG_ERROR == 1);
    assert(DBG_WARN == 2);
    assert(DBG_INFO == 3);
    assert(DBG_DEBUG == 4);
    assert(DBG_VERBOSE == 5);
    assert(mt_log_init() == ESP_OK);
}

static void _test_verbose_file_emits_all_levels(void)
{
    s_count = 0U;
    mt_log_verbose_emit();

    assert(s_count == 5U);
    _expect(0U, DBG_ERROR, "verbose", "error");
    _expect(1U, DBG_WARN, "verbose", "warn");
    _expect(2U, DBG_INFO, "verbose", "info");
    _expect(3U, DBG_DEBUG, "verbose", "debug");
    _expect(4U, DBG_VERBOSE, "verbose", "verbose");
}

static void _test_warn_file_filters_lower_levels(void)
{
    s_count = 0U;
    const int side_effects = mt_log_warn_emit();

    assert(side_effects == 2);
    assert(s_count == 2U);
    _expect(0U, DBG_ERROR, "warn", "error %d");
    _expect(1U, DBG_WARN, "warn", "warn %d");
}

static void _test_undefined_dbg_level_uses_sdkconfig_default(void)
{
    s_count = 0U;
    mt_log_default_emit();

    assert(s_count == 3U);
    _expect(0U, DBG_ERROR, "default", "error");
    _expect(1U, DBG_WARN, "default", "warn");
    _expect(2U, DBG_INFO, "default", "info");
}

int main(void)
{
    _test_api_contract();
    _test_verbose_file_emits_all_levels();
    _test_warn_file_filters_lower_levels();
    _test_undefined_dbg_level_uses_sdkconfig_default();
    return 0;
}
