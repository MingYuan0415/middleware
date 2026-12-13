#include "music_service_internal.h"

#include "nv_storage.h"
#include "nvs.h"

#include <assert.h>
#include <string.h>

music_service_runtime_t s_music;

static bool s_credential_present;
static esp_err_t s_storage_result;
static esp_err_t s_runtime_result;
static unsigned s_storage_calls;
static unsigned s_runtime_calls;

esp_err_t nv_storage_erase_key(const char *key)
{
    assert(!s_music.initialized);
    assert(strcmp(key, "music_cred") == 0);
    ++s_storage_calls;
    if (s_storage_result != ESP_OK)
    {
        return s_storage_result;
    }
    if (!s_credential_present)
    {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    s_credential_present = false;
    return ESP_OK;
}

esp_err_t music_net_erase_credential(void)
{
    assert(s_music.initialized);
    ++s_runtime_calls;
    return s_runtime_result;
}

int main(void)
{
    s_credential_present = true;
    assert(music_service_reset_persisted_state() == ESP_OK);
    assert(!s_credential_present);
    assert(music_service_reset_persisted_state() == ESP_OK);
    assert(s_storage_calls == 2U);
    assert(s_runtime_calls == 0U);

    s_storage_result = ESP_ERR_INVALID_STATE;
    assert(music_service_reset_persisted_state() == ESP_ERR_INVALID_STATE);
    s_storage_result = ESP_FAIL;
    assert(music_service_reset_persisted_state() == ESP_FAIL);
    assert(s_storage_calls == 4U);
    assert(s_runtime_calls == 0U);

    s_storage_result = ESP_OK;
    s_music.initialized = true;
    assert(music_service_reset_persisted_state() == ESP_OK);
    s_runtime_result = ESP_ERR_INVALID_STATE;
    assert(music_service_reset_persisted_state() == ESP_ERR_INVALID_STATE);
    assert(s_runtime_calls == 2U);
    assert(s_storage_calls == 4U);

    s_music.initialized = false;
    assert(music_service_reset_persisted_state() == ESP_OK);
    assert(s_storage_calls == 5U);
    return 0;
}
