#include "music_api.h"
#include "music_snapshot.h"
#include "esp_heap_caps.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static const char *s_input;
static unsigned s_allocations;
static unsigned s_fail_at;
static unsigned s_releases;

void *heap_caps_calloc(size_t count, size_t size, uint32_t caps)
{
    assert((caps & MALLOC_CAP_SPIRAM) != 0U);
    assert(count * size < 1024U);
    return ++s_allocations == s_fail_at ? NULL : calloc(count, size);
}

void heap_caps_free(void *memory)
{
    free(memory);
}

uint64_t music_service_next_generation(void)
{
    return 1U;
}

esp_err_t music_api_post(music_api_scope_t scope, uint32_t generation,
                         const char *module, const char *method,
                         cJSON *param, music_api_result_t *result)
{
    assert(scope == MUSIC_API_SCOPE_AUTHENTICATED && generation == 1U);
    assert(module != NULL && strcmp(method, "GetPlayLyricInfo") == 0);
    cJSON_Delete(param);
    result->data = cJSON_CreateObject();
    if (s_input != NULL)
    {
        assert(cJSON_AddStringToObject(result->data, "lyric", s_input) != NULL);
    }
    return ESP_OK;
}

void music_api_result_release(music_api_result_t *result)
{
    ++s_releases;
    cJSON_Delete(result->data);
}

static void _check(const char *input, unsigned fail_at, esp_err_t expected)
{
    s_input = input;
    s_fail_at = fail_at;
    s_allocations = 0U;
    s_releases = 0U;
    music_lyric_snapshot_t *lyric = NULL;
    assert(music_net_fetch_lyric(1U, "song", &lyric) == expected);
    assert(s_releases == 1U);
    if (expected != ESP_OK)
    {
        assert(lyric == NULL);
        return;
    }
    assert(s_allocations == 2U && lyric != NULL && lyric->line_count == 3U);
    assert(lyric->lines[0].offset_ms == 1050U && strcmp(lyric->lines[0].text, "中文") == 0);
    assert(lyric->lines[1].offset_ms == 1200U && strcmp(lyric->lines[1].text, "abc") == 0);
    assert(lyric->lines[2].offset_ms == 2100U && strcmp(lyric->lines[2].text, "abc") == 0);
    music_snapshot_release(lyric);
}

int main(void)
{
    const char *encoded = "WzAwOjAyLjEwXVswMDowMS4yMF1hYmMKW2FyOmFydGlzdF0KWzAwOjAxLjA1"
                          "XeS4reaWhwpbMDA6MzAuMDBdICAgCg==";
    _check(encoded, 0U, ESP_OK);
    _check(encoded, 1U, ESP_ERR_NO_MEM);
    _check(encoded, 2U, ESP_ERR_NO_MEM);
    _check(NULL, 0U, ESP_ERR_NOT_FOUND);
    _check("", 0U, ESP_ERR_NOT_FOUND);
    _check("QUJD", 0U, ESP_ERR_NOT_FOUND);
    _check("!", 0U, ESP_ERR_INVALID_RESPONSE);
    return 0;
}
