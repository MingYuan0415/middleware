#include "music_service_internal.h"

#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"
#include "nv_storage.h"
#include "nvs.h"

#include <string.h>

#define MUSIC_STORAGE_STACK_BYTES 4096U

typedef struct music_credential_write
{
    const music_credential_blob_t *credential;
    uint32_t login_session;
    SemaphoreHandle_t done;
    esp_err_t result;
} music_credential_write_t;

static bool _credential_string_ok(const char *value, size_t capacity)
{
    return memchr(value, '\0', capacity) != NULL;
}

static bool _credential_token_ok(const char *value, size_t capacity,
                                 bool numeric_only)
{
    if (!_credential_string_ok(value, capacity) || value[0] == '\0')
    {
        return false;
    }
    for (const unsigned char *cursor = (const unsigned char *)value;
            *cursor != '\0'; ++cursor)
    {
        if (*cursor <= 0x20U || *cursor >= 0x7FU ||
                *cursor == ';' || *cursor == '&' || *cursor == '=' ||
                *cursor == '\'' || *cursor == '"')
        {
            return false;
        }
        if (numeric_only && (*cursor < '0' || *cursor > '9'))
        {
            return false;
        }
    }
    return true;
}

esp_err_t music_net_load_credential(music_credential_blob_t *credential)
{
    if (credential == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    size_t size = sizeof(*credential);
    const esp_err_t result = nv_storage_get_blob(MUSIC_CREDENTIAL_KEY,
        credential, &size);
    if (result != ESP_OK)
    {
        memset(credential, 0, sizeof(*credential));
        return result;
    }
    if (size != sizeof(*credential) ||
            credential->magic != MUSIC_CREDENTIAL_MAGIC ||
            credential->version != MUSIC_CREDENTIAL_VERSION ||
            !_credential_token_ok(credential->musicid,
                                  sizeof(credential->musicid), true) ||
            !_credential_token_ok(credential->musickey,
                                  sizeof(credential->musickey), false) ||
            !_credential_string_ok(credential->refresh_key,
                                   sizeof(credential->refresh_key)) ||
            !_credential_string_ok(credential->refresh_token,
                                   sizeof(credential->refresh_token)))
    {
        memset(credential, 0, sizeof(*credential));
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

static esp_err_t _erase_credential(void)
{
    const esp_err_t result = nv_storage_erase_key(MUSIC_CREDENTIAL_KEY);
    return result == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : result;
}

static bool _login_current(uint32_t session)
{
    if (music_service_lock() != ESP_OK)
    {
        return false;
    }
    const bool current = s_music.login_active && s_music.login_session == session &&
                         music_service_login_session_current(session);
    music_service_unlock();
    return current;
}

static esp_err_t _commit_credential(const music_credential_write_t *write)
{
    if (write->credential == NULL)
    {
        return _erase_credential();
    }
    if (!_login_current(write->login_session))
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = nv_storage_set_blob(MUSIC_CREDENTIAL_KEY, write->credential,
        sizeof(*write->credential));
    if (result == ESP_OK && !_login_current(write->login_session))
    {
        /* Cancellation won during the write. Remove the orphan before
         * releasing the credential lock or the internal stack. */
        const esp_err_t erased = _erase_credential();
        return erased == ESP_OK ? ESP_ERR_INVALID_STATE : erased;
    }
    return result;
}

static void _credential_task(void *arg)
{
    music_credential_write_t *write = arg;
    write->result = _commit_credential(write);
    xSemaphoreGive(write->done);
    _music_service_task_park();
}

/* Flash writes need an internal stack. The submitting worker owns the
 * credential lock and keeps the input alive until the NVS job completes. */
static esp_err_t _write_credential(const music_credential_blob_t *credential,
                                   uint32_t login_session)
{
    if (!s_music.initialized ||
            xSemaphoreTake(s_music.credential_lock, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_ERR_NO_MEM;
    music_credential_write_t write =
    {
        .credential = credential,
        .login_session = login_session,
        .done = xSemaphoreCreateBinary(),
    };
    TaskHandle_t task = NULL;
    if (write.done != NULL)
    {
        if (xTaskCreatePinnedToCoreWithCaps(_credential_task, "music_nvs",
                                            MUSIC_STORAGE_STACK_BYTES, &write,
                                            s_music.config.api_task_priority, &task, 0,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) == pdPASS)
        {
            (void)xSemaphoreTake(write.done, portMAX_DELAY);
            err = write.result;
            vTaskDeleteWithCaps(task);
        }
        vSemaphoreDelete(write.done);
    }
    (void)xSemaphoreGive(s_music.credential_lock);
    return err;
}

esp_err_t music_net_save_credential_if_current(
    const music_credential_blob_t *credential, uint32_t login_session)
{
    if (credential == NULL ||
            !_credential_token_ok(credential->musicid,
                                  sizeof(credential->musicid), true) ||
            !_credential_token_ok(credential->musickey,
                                  sizeof(credential->musickey), false))
    {
        return ESP_ERR_INVALID_ARG;
    }
    return _write_credential(credential, login_session);
}

esp_err_t music_net_erase_credential(void)
{
    const esp_err_t result = _write_credential(NULL, 0U);
    if (result == ESP_OK)
    {
        music_net_clear_session();
    }
    return result;
}

esp_err_t music_service_reset_persisted_state(void)
{
    return s_music.initialized ? music_net_erase_credential() : _erase_credential();
}
